// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#include "FuegoRpcClient.h"
#include "crypto/crypto.h"
#include "Wallet/WalletRpcServerErrorCodes.h"
#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "Common/WinCompat.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <thread>
#include <chrono>
#include <stdexcept>

namespace XfgSwap {

FuegoRpcClient::FuegoRpcClient(const std::string& host, uint16_t port)
  : m_host(host)
  , m_port(port) {
}

void FuegoRpcClient::setWalletRpc(const std::string& host, uint16_t port) {
  m_walletHost = host;
  m_walletPort = port;
}

// ── Low-level HTTP ───────────────────────────────────────────────────

std::string FuegoRpcClient::httpPost(const std::string& host, uint16_t port,
                                     const std::string& path, const std::string& body,
                                     const std::string& authorization) {
  int sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0) {
    throw std::runtime_error("Failed to create socket");
  }

  // Set socket timeout (10 seconds)
#ifdef _WIN32
  DWORD tvMs = 10000;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
#else
  struct timeval tv;
  tv.tv_sec = 10;
  tv.tv_usec = 0;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

  // Resolve host
  struct addrinfo hints, *result;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  std::string portStr = std::to_string(port);
  int gai = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &result);
  if (gai != 0) {
    close(sock);
    throw std::runtime_error("Failed to resolve host: " + host);
  }

  // Connect
  int ret = connect(sock, result->ai_addr, result->ai_addrlen);
  freeaddrinfo(result);
  if (ret < 0) {
    close(sock);
    throw std::runtime_error("Failed to connect to " + host + ":" + portStr);
  }

  // Build HTTP request
  std::ostringstream req;
  req << "POST " << path << " HTTP/1.1\r\n";
  req << "Host: " << host << ":" << port << "\r\n";
  req << "Content-Type: application/json\r\n";
  if (!authorization.empty()) {
    req << "Authorization: " << authorization << "\r\n";
  } else if (!m_swapToken.empty()) {
    req << "X-Swap-Token: " << m_swapToken << "\r\n";
  }
  req << "Content-Length: " << body.size() << "\r\n";
  req << "Connection: close\r\n";
  req << "\r\n";
  req << body;

  std::string request = req.str();
  ssize_t sent = send(sock, request.c_str(), request.size(),
#ifndef _WIN32
                      MSG_NOSIGNAL
#else
                      0
#endif
                      );
  if (sent < 0 || static_cast<size_t>(sent) != request.size()) {
    close(sock);
    throw std::runtime_error("Failed to send HTTP request");
  }

  // Read response.
  //
  // The peer (fuegod, fuegod-testnet) does NOT honor `Connection: close` and
  // keeps the socket open after the response body. Without Content-Length
  // termination, recv() would block for the full SO_RCVTIMEO (10s) on every
  // RPC — a 20s+ wedge on daemon startup (start() + checkTimeouts()).
  //
  // Read strategy:
  //   1. Read until we see end-of-headers (`\r\n\r\n`).
  //   2. Parse `Content-Length` (case-insensitive).
  //   3. Read exactly Content-Length more bytes of body, then stop.
  //   4. If no Content-Length is present (legacy / chunked), fall back to
  //      read-until-close — still bounded by SO_RCVTIMEO.
  std::string response;
  char buf[4096];

  // Phase 1: read until end of headers
  size_t headerEnd = std::string::npos;
  while (headerEnd == std::string::npos) {
    ssize_t n = recv(sock, buf, sizeof(buf), 0);
    if (n <= 0) break;  // closed or timeout before headers complete
    response.append(buf, static_cast<size_t>(n));
    headerEnd = response.find("\r\n\r\n");
  }

  if (headerEnd == std::string::npos) {
    close(sock);
    throw std::runtime_error("Malformed HTTP response (no header terminator)");
  }

  // Phase 2: parse Content-Length from headers (case-insensitive)
  auto parseContentLength = [](const std::string& hdrs) -> long long {
    static const char* needles[] = {
      "\r\nContent-Length:", "\r\ncontent-length:", "\r\nContent-length:"
    };
    size_t pos = std::string::npos;
    for (auto* n : needles) {
      pos = hdrs.find(n);
      if (pos != std::string::npos) { pos += std::strlen(n); break; }
    }
    if (pos == std::string::npos) return -1;
    while (pos < hdrs.size() && (hdrs[pos] == ' ' || hdrs[pos] == '\t')) ++pos;
    long long val = 0; bool any = false;
    while (pos < hdrs.size() && std::isdigit(static_cast<unsigned char>(hdrs[pos]))) {
      val = val * 10 + (hdrs[pos] - '0'); ++pos; any = true;
    }
    return any ? val : -1;
  };

  long long contentLength = parseContentLength(response.substr(0, headerEnd + 2));
  size_t bodyStart = headerEnd + 4;

  if (contentLength >= 0) {
    // Phase 3: read exactly Content-Length more bytes of body
    while (response.size() - bodyStart < static_cast<size_t>(contentLength)) {
      size_t want = static_cast<size_t>(contentLength) - (response.size() - bodyStart);
      ssize_t n = recv(sock, buf, std::min(sizeof(buf), want), 0);
      if (n <= 0) break;
      response.append(buf, static_cast<size_t>(n));
    }
  } else {
    // Phase 4: no Content-Length — fall back to read-until-close/timeout
    while (true) {
      ssize_t n = recv(sock, buf, sizeof(buf), 0);
      if (n <= 0) break;
      response.append(buf, static_cast<size_t>(n));
    }
  }
  close(sock);

  return response.substr(bodyStart);
}

std::string FuegoRpcClient::daemonPost(const std::string& path, const std::string& body) {
  return httpPost(m_host, m_port, path, body);
}

std::string FuegoRpcClient::walletJsonRpc(const std::string& method, const std::string& params) {
  if (m_walletPort == 0) {
    throw std::runtime_error("Wallet RPC not configured (call setWalletRpc first)");
  }

  std::ostringstream body;
  body << "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"" << method << "\"";
  if (!params.empty()) {
    body << ",\"params\":" << params;
  }
  body << "}";

  // If auth is configured, add Authorization header
  if (!m_walletUser.empty()) {
    std::string auth = m_walletUser + ":" + m_walletPass;
    // Simple base64
    static const char kEnc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string enc;
    size_t i = 0;
    for (; i + 2 < auth.size(); i += 3) {
      enc += kEnc[(auth[i] >> 2) & 0x3F];
      enc += kEnc[((auth[i] & 0x3) << 4) | ((auth[i+1] >> 4) & 0xF)];
      enc += kEnc[((auth[i+1] & 0xF) << 2) | ((auth[i+2] >> 6) & 0x3)];
      enc += kEnc[auth[i+2] & 0x3F];
    }
    if (i < auth.size()) {
      enc += kEnc[(auth[i] >> 2) & 0x3F];
      if (i + 1 < auth.size()) {
        enc += kEnc[((auth[i] & 0x3) << 4) | ((auth[i+1] >> 4) & 0xF)];
        enc += kEnc[((auth[i+1] & 0xF) << 2)];
        enc += '=';
      } else {
        enc += kEnc[(auth[i] & 0x3) << 4];
        enc += "==";
      }
    }
    return httpPost(m_walletHost, m_walletPort, "/json_rpc", body.str(), "Basic " + enc);
  }

  return httpPost(m_walletHost, m_walletPort, "/json_rpc", body.str());
}

// ── Daemon RPC methods ───────────────────────────────────────────────

// `available` is the unlocked spendable balance. `locked` and `pending` are excluded on
// purpose: an amount that is already escrowed or still maturing cannot fund a new swap,
// and treating it as spendable would let the node over-advertise.

bool FuegoRpcClient::getHeight(uint32_t& height) {
  try {
    std::string responseBody = daemonPost("/getheight", "{}");
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("height")) {
      return false;
    }

    height = static_cast<uint32_t>(json("height").getInteger());
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::nodeHasCaughtUpPast(uint32_t height) {
  try {
    const Common::JsonValue json = Common::JsonValue::fromString(daemonPost("/getinfo", "{}"));
    if (!json.isObject() || !json.contains("height") || !json.contains("last_known_block_index") ||
        !json.contains("outgoing_connections_count") || !json.contains("incoming_connections_count"))
      return false;
    // Without a peer it has nobody to be behind of.
    if (json("outgoing_connections_count").getInteger() + json("incoming_connections_count").getInteger() <= 0)
      return false;
    const int64_t blocks = json("height").getInteger();
    return blocks > json("last_known_block_index").getInteger() && blocks > static_cast<int64_t>(height);
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getUpgradeHeights(std::vector<uint32_t>& heights) {
  try {
    const Common::JsonValue json = Common::JsonValue::fromString(daemonPost("/getinfo", "{}"));
    if (!json.isObject() || !json.contains("upgrade_heights")) return false;
    const Common::JsonValue& list = json("upgrade_heights");
    heights.clear();
    for (size_t i = 0; i < list.size(); ++i) heights.push_back(static_cast<uint32_t>(list[i].getInteger()));
    return !heights.empty();
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::sendRawTransaction(const std::string& txHex) {
  try {
    Common::JsonValue reqJson(Common::JsonValue::OBJECT);
    reqJson.insert("tx_as_hex", txHex);

    std::string responseBody = daemonPost("/sendrawtransaction", reqJson.toString());
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("status")) {
      return false;
    }

    return json("status").getString() == "OK";
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getCurrencyId(std::string& genesisHashHex) {
  try {
    std::string responseBody = daemonPost("/getcurrencyid", "{}");
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("currency_id_blob")) {
      return false;
    }

    genesisHashHex = json("currency_id_blob").getString();
    return !genesisHashHex.empty();
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getInfo(NodeInfo& info) {
  try {
    std::string responseBody = daemonPost("/getinfo", "{}");
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("height")) {
      return false;
    }

    info.height = static_cast<uint32_t>(json("height").getInteger());
    info.difficulty = json.contains("difficulty")
      ? static_cast<uint64_t>(json("difficulty").getInteger()) : 0;
    info.txCount = json.contains("tx_count")
      ? static_cast<uint64_t>(json("tx_count").getInteger()) : 0;
    info.blockMajorVersion = json.contains("block_major_version")
      ? static_cast<uint8_t>(json("block_major_version").getInteger()) : 0;
    info.status = json.contains("status")
      ? json("status").getString() : "UNKNOWN";

    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getFuegoPrice(FuegoPrice& price) {
  try {
    std::string responseBody = daemonPost("/get_fuego_price", "{}");
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("spot_price")) {
      return false;
    }

    price.reserveXfg = json.contains("reserve_xfg")
      ? static_cast<uint64_t>(json("reserve_xfg").getInteger()) : 0;
    price.reserveHeat = json.contains("reserve_heat")
      ? static_cast<uint64_t>(json("reserve_heat").getInteger()) : 0;
    price.spotPrice = static_cast<uint64_t>(json("spot_price").getInteger());
    price.redemptionPriceNum = json.contains("redemption_price_num")
      ? static_cast<uint64_t>(json("redemption_price_num").getInteger()) : 0;
    price.redemptionPriceDenom = json.contains("redemption_price_denom")
      ? static_cast<uint64_t>(json("redemption_price_denom").getInteger()) : 1;

    price.xfgHeatRatio = json.contains("xfg_heat_ratio")
      ? std::stod(json("xfg_heat_ratio").getString()) : 0.0;
    price.hearthstoneUsd = json.contains("hearthstone")
      ? std::stod(json("hearthstone").getString()) : 0.0;
    price.xfgSpotUsd = json.contains("xfg_spot_usd")
      ? std::stod(json("xfg_spot_usd").getString()) : 0.0;

    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::setXfgMarketValue(uint64_t val) {
  try {
    std::ostringstream body;
    body << "{\"val\":" << val << "}";
    std::string res = daemonPost("/setxfgmarketvalue", body.str());
    Common::JsonValue json = Common::JsonValue::fromString(res);
    return json.isObject() && json.contains("status") && json("status").getString() == "OK";
  } catch (const std::exception&) {
    return false;
  }
}

// ── Wallet RPC methods ───────────────────────────────────────────────

bool FuegoRpcClient::sendTransfer(const std::string& address, uint64_t amount,
                                  uint64_t mixin, TransferResult& result) {
  try {
    // Build JSON-RPC params for the "transfer" method:
    //   { "destinations": [{"amount": N, "address": "fire..."}],
    //     "fee": 10000, "mixin": M, "unlock_time": 0 }
    //
    // fee: 10000 atomic = 0.001 XFG (minimum fee)
    std::ostringstream params;
    params << "{\"destinations\":[{\"amount\":" << amount
           << ",\"address\":\"" << address << "\"}]"
           << ",\"fee\":10000"
           << ",\"mixin\":" << mixin
           << ",\"unlock_time\":0}";

    std::string responseBody = walletJsonRpc("transfer", params.str());
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject()) {
      return false;
    }

    // Check for JSON-RPC error
    if (json.contains("error")) {
      return false;
    }

    if (!json.contains("result")) {
      return false;
    }

    const auto& res = json("result");
    if (!res.isObject() || !res.contains("tx_hash")) {
      return false;
    }

    result.txHash = res("tx_hash").getString();
    result.txSecretKey = res.contains("tx_secret_key")
      ? res("tx_secret_key").getString() : "";

    return true;
  } catch (const std::exception&) {
    return false;
  }
}

namespace {

bool walletSentNothing(const std::string& responseBody) {
  Common::JsonValue json = Common::JsonValue::fromString(responseBody);
  return json.isObject() && json.contains("error") && json("error").isObject() && json("error").contains("code") &&
         json("error")("code").getInteger() == WALLET_RPC_ERROR_CODE_NOTHING_SENT;
}

bool walletResultObject(const std::string& responseBody, Common::JsonValue& result) {
  Common::JsonValue json = Common::JsonValue::fromString(responseBody);
  if (!json.isObject() || json.contains("error") || !json.contains("result") || !json("result").isObject()) {
    return false;
  }
  result = json("result");
  return true;
}

}

bool FuegoRpcClient::getSpendableBalance(uint64_t& atomic) {
  try {
    Common::JsonValue result;
    if (!walletResultObject(walletJsonRpc("getbalance", ""), result) || !result.contains("available_balance")) {
      return false;
    }
    const int64_t value = result("available_balance").getInteger();
    atomic = value > 0 ? static_cast<uint64_t>(value) : 0;
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::swapFundingCheck(uint64_t escrowTotal, uint64_t feeTotal, CryptoNote::SwapFundingReport& report) {
  try {
    const std::string params = "{\"escrow_total\":" + std::to_string(escrowTotal) +
                               ",\"fee_total\":" + std::to_string(feeTotal) + "}";
    Common::JsonValue res;
    if (!walletResultObject(walletJsonRpc("swap_funding_check", params), res) || !res.contains("status")) return false;
    const std::string status = res("status").getString();
    bool known = false;
    for (const auto candidate : {CryptoNote::SwapFundingStatus::Ready, CryptoNote::SwapFundingStatus::NeedsSplit,
                                 CryptoNote::SwapFundingStatus::Locked, CryptoNote::SwapFundingStatus::Insufficient,
                                 CryptoNote::SwapFundingStatus::Fragmented}) {
      if (status == CryptoNote::swapFundingStatusName(candidate)) {
        report.status = candidate;
        known = true;
      }
    }
    const auto number = [&res](const char* name) { return static_cast<uint64_t>(res(name).getInteger()); };
    report.spendable = number("spendable");
    report.spendableOutputs = number("spendable_outputs");
    report.lockedAmount = number("locked_amount");
    report.splitFee = number("split_fee");
    report.missingAmount = number("missing_amount");
    report.waitBlocks = static_cast<uint32_t>(number("wait_blocks"));
    return known;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::walletSendsPaying(const std::vector<std::string>& keys, std::vector<std::string>& txHashes) {
  try {
    Common::JsonValue list(Common::JsonValue::ARRAY);
    for (const std::string& key : keys) list.pushBack(Common::JsonValue(key));
    Common::JsonValue params(Common::JsonValue::OBJECT);
    params.insert("keys", list);
    Common::JsonValue res;
    if (!walletResultObject(walletJsonRpc("swap_note_sends", params.toString()), res) || !res.contains("status") ||
        res("status").getString() != "OK")
      return false;
    txHashes.clear();
    if (res.contains("tx_hashes")) {
      const Common::JsonValue& hashes = res("tx_hashes");
      for (size_t i = 0; i < hashes.size(); ++i) txHashes.push_back(hashes[i].getString());
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::splitForSwap(uint64_t escrowTotal, uint64_t feeTotal, uint64_t maxFee, std::string& txHash,
                                  uint64_t& fee, std::string& error, bool& mayHaveBeenSent, uint64_t* neededFee) {
  mayHaveBeenSent = true;
  if (neededFee) *neededFee = 0;
  try {
    const std::string params = "{\"escrow_total\":" + std::to_string(escrowTotal) +
                               ",\"fee_total\":" + std::to_string(feeTotal) +
                               ",\"max_fee\":" + std::to_string(maxFee) + "}";
    const std::string response = walletJsonRpc("split_for_swap", params);
    Common::JsonValue res;
    if (!walletResultObject(response, res) || !res.contains("tx_hash")) {
      const Common::JsonValue json = Common::JsonValue::fromString(response);
      const bool failed = json.isObject() && json.contains("error") && json("error").isObject();
      const bool noMethod = failed && json("error").contains("code") && json("error")("code").getInteger() == -32601;
      mayHaveBeenSent = !noMethod && !walletSentNothing(response);
      if (neededFee && !mayHaveBeenSent && failed && json("error").contains("data") && json("error")("data").isObject() &&
          json("error")("data").contains("needed_fee") && json("error")("data")("needed_fee").isInteger())
        *neededFee = static_cast<uint64_t>(json("error")("data")("needed_fee").getInteger());
      if (noMethod) {
        error = "the wallet RPC has no split_for_swap; update the wallet. Nothing was sent";
      } else {
        error = failed && json("error").contains("message")
                    ? json("error")("message").getString()
                    : "the wallet did not confirm the split";
      }
      return false;
    }
    txHash = res("tx_hash").getString();
    fee = static_cast<uint64_t>(res("fee").getInteger());
    return true;
  } catch (const std::exception& e) {
    error = std::string("the wallet did not answer: ") + e.what();
    return false;
  }
}

PaymentResult FuegoRpcClient::fundSwapNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t mixin,
                                   TransferResult& result, uint64_t reserve) {
  try {
    std::ostringstream params;
    params << "{\"notes\":[";
    for (size_t i = 0; i < notes.size(); ++i) {
      params << (i ? "," : "") << "{\"key\":\"" << notes[i].first << "\",\"amount\":" << notes[i].second << "}";
    }
    params << "],\"mixin\":" << mixin << ",\"reserve\":" << reserve << "}";
    Common::JsonValue res;
    const std::string response = walletJsonRpc("fund_swap_notes", params.str());
    if (walletSentNothing(response)) return PaymentResult::NOTHING_SENT;
    if (!walletResultObject(response, res) || !res.contains("tx_hash")) return PaymentResult::UNKNOWN;
    result.txHash = res("tx_hash").getString();
    result.txSecretKey = res.contains("tx_secret_key") ? res("tx_secret_key").getString() : "";
    return PaymentResult::SENT;
  } catch (const std::exception&) {
    return PaymentResult::UNKNOWN;
  }
}

// ── Daemon RPC: transaction inspection ───────────────────────────────

namespace {
const char* const SCAN_REFUSED_FOR_NOW = "Rate limit exceeded";
const std::chrono::milliseconds SCAN_FIRST_WAIT{20};
const std::chrono::milliseconds SCAN_LONGEST_WAIT{160};
const std::chrono::milliseconds SCAN_PATIENCE{5000};
const size_t SCAN_MAX_KEPT = 64;

std::chrono::milliseconds jittered(std::chrono::milliseconds wait) {
  return wait / 2 + std::chrono::milliseconds(Crypto::rand<uint32_t>() % (wait.count() / 2 + 1));
}
}

bool FuegoRpcClient::findSwapPayments(const std::string& txHashHex, const std::vector<std::string>& outputKeys,
                                      uint32_t fromHeight,
                                      std::vector<SwapPayment>& payments) {
  std::string query = std::to_string(fromHeight) + "/" + txHashHex;
  for (const std::string& key : outputKeys) query += "/" + key;
  ScanProgress progress;
  {
    std::lock_guard<std::mutex> lock(m_scanMutex);
    const auto kept = m_scans.find(query);
    if (kept != m_scans.end()) progress = kept->second;
  }
  const auto keep = [&](bool finished) {
    std::lock_guard<std::mutex> lock(m_scanMutex);
    if (finished || progress.lastHash.empty()) {
      m_scans.erase(query);
      return;
    }
    if (m_scans.size() >= SCAN_MAX_KEPT) m_scans.clear();
    m_scans[query] = progress;
  };
  try {
    payments.clear();
    const std::string searcher = Common::podToHex(Crypto::rand<Crypto::Hash>());
    std::chrono::milliseconds wait = SCAN_FIRST_WAIT;
    auto patience = std::chrono::steady_clock::now() + SCAN_PATIENCE;
    for (;;) {
      const uint32_t from = progress.lastHash.empty() ? fromHeight : progress.next;
      Common::JsonValue request(Common::JsonValue::OBJECT);
      request.insert("from_height", static_cast<int64_t>(from));
      request.insert("tx_hash", txHashHex);
      Common::JsonValue keys(Common::JsonValue::ARRAY);
      for (const std::string& key : outputKeys) keys.pushBack(key);
      request.insert("output_keys", keys);
      request.insert("searcher", searcher);
      const Common::JsonValue response = Common::JsonValue::fromString(daemonPost("/find_swap_payment", request.toString()));
      if (!response.isObject() || !response.contains("status")) break;
      if (response("status").getString() == SCAN_REFUSED_FOR_NOW && std::chrono::steady_clock::now() < patience) {
        std::this_thread::sleep_for(jittered(wait));
        wait = std::min(wait * 2, SCAN_LONGEST_WAIT);
        continue;
      }
      if (response("status").getString() != "OK") break;
      wait = SCAN_FIRST_WAIT;
      patience = std::chrono::steady_clock::now() + SCAN_PATIENCE;
      if (!progress.lastHash.empty() && response("previous_hash").getString() != progress.lastHash) {
        progress = ScanProgress();
        continue;
      }

      std::vector<SwapPayment> found = progress.payments;
      const size_t count = response.contains("payments") ? response("payments").size() : 0;
      for (size_t p = 0; p < count; ++p) {
        const Common::JsonValue& entry = response("payments")[p];
        const auto number = [&](const char* name) {
          return static_cast<uint64_t>(entry.contains(name) ? entry(name).getInteger() : 0);
        };
        const auto flag = [&](const char* name) { return entry.contains(name) && entry(name).getBool(); };
        SwapPayment payment;
        payment.inPool = flag("in_pool");
        if (!Common::podFromHex(entry("tx_hash").getString(), payment.txHash)) throw std::runtime_error("bad tx hash");
        payment.blockHeight = static_cast<uint32_t>(number("block_height"));
        payment.blockHash = entry.contains("block_hash") ? entry("block_hash").getString() : "";
        payment.confirmations = payment.inPool ? 0 : static_cast<uint32_t>(number("confirmations"));
        payment.blockMajorVersion = static_cast<uint8_t>(number("block_major_version"));
        payment.hasUnlockTime = entry.contains("unlock_time");
        payment.unlockTime = number("unlock_time");
        if (entry.contains("outputs")) {
          const Common::JsonValue& outputs = entry("outputs");
          for (size_t i = 0; i < outputs.size(); ++i) {
            SwapPayment::Output output;
            if (!Common::podFromHex(outputs[i]("key").getString(), output.key)) throw std::runtime_error("bad output key");
            output.amount = static_cast<uint64_t>(outputs[i]("amount").getInteger());
            output.outputIndex = static_cast<uint32_t>(outputs[i]("output_index").getInteger());
            output.globalIndex = static_cast<uint32_t>(outputs[i]("global_index").getInteger());
            payment.outputs.push_back(output);
          }
        }
        found.push_back(payment);
      }
      const uint32_t next = static_cast<uint32_t>(response("next_height").getInteger());
      const uint32_t top = static_cast<uint32_t>(response("top_height").getInteger());
      progress.payments = found;
      if (!txHashHex.empty() || next > top) {
        for (SwapPayment& payment : found) {
          if (txHashHex.empty() && !payment.inPool) payment.confirmations = top - payment.blockHeight + 1;
        }
        payments = found;
        keep(true);
        return true;
      }
      if (next <= from) break;
      progress.next = next;
      progress.lastHash = response("last_hash").getString();
    }
  } catch (const std::exception&) {
  }
  keep(false);
  return false;
}

bool FuegoRpcClient::getTransactionConfirmations(const std::string& txHashHex,
                                                  uint32_t& confirmations) {
  confirmations = 0;
  Crypto::Hash parsed{};
  if (!Common::podFromHex(txHashHex, parsed)) return false;
  try {
    Common::JsonValue request(Common::JsonValue::OBJECT);
    request.insert("jsonrpc", "2.0");
    request.insert("id", static_cast<int64_t>(0));
    request.insert("method", "f_transaction_json");
    Common::JsonValue params(Common::JsonValue::OBJECT);
    params.insert("hash", txHashHex);
    request.insert("params", params);
    const auto response = Common::JsonValue::fromString(
        daemonPost("/json_rpc", request.toString()));
    if (!response.isObject() || response.contains("error") ||
        !response.contains("result")) return false;
    const auto& result = response("result");
    if (!result.isObject() || !result.contains("txDetails") ||
        !result("txDetails").isObject() ||
        !result("txDetails").contains("hash") ||
        result("txDetails")("hash").getString() != txHashHex ||
        !result.contains("block") || !result("block").isObject() ||
        !result("block").contains("height") ||
        !result("block").contains("hash")) return false;
    const auto& block = result("block");
    const int64_t blockHeight = block("height").getInteger();
    if (blockHeight <= 0 || block("hash").getString().size() != 64) return true;
    uint32_t chainHeight = 0;
    if (!getHeight(chainHeight) || chainHeight <= static_cast<uint64_t>(blockHeight))
      return false;
    confirmations = chainHeight - static_cast<uint32_t>(blockHeight);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getTransactionOutputs(const std::string& txHashHex,
                                           std::vector<TxOutputInfo>& outputs) {
  return lookupTransactionOutputs(txHashHex, outputs) == NodeLookup::Found;
}

NodeLookup FuegoRpcClient::lookupTransactionOutputs(const std::string& txHashHex,
                                                    std::vector<TxOutputInfo>& outputs) {
  try {
    // POST /gettransactions with {"txs_hashes": ["<hash>"]}
    std::ostringstream body;
    body << "{\"txs_hashes\":[\"" << txHashHex << "\"]}";

    std::string responseBody = daemonPost("/gettransactions", body.str());
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject()) {
      return NodeLookup::Error;
    }

    // The node answered and does not know the tx (not on chain, not in pool)
    if (json.contains("missed_tx")) {
      const auto& missed = json("missed_tx");
      if (missed.isArray() && missed.size() > 0) {
        return NodeLookup::Missing;
      }
    }

    if (!json.contains("txs_as_hex")) {
      return NodeLookup::Error;
    }

    const auto& txsHex = json("txs_as_hex");
    if (!txsHex.isArray() || txsHex.size() == 0) {
      return NodeLookup::Error;
    }

    // Parse the raw transaction binary to extract outputs.
    // The tx blob is hex-encoded CryptoNote::Transaction.
    std::string txHex = txsHex[0].getString();
    std::vector<uint8_t> txBlob;
    if (!Common::fromHex(txHex, txBlob) || txBlob.empty()) {
      return NodeLookup::Error;
    }

    CryptoNote::Transaction tx;
    if (!CryptoNote::fromBinaryArray(tx, txBlob)) {
      return NodeLookup::Error;
    }

    outputs.clear();
    outputs.reserve(tx.outputs.size());
    for (const auto& out : tx.outputs) {
      if (out.target.type() == typeid(CryptoNote::KeyOutput)) {
        TxOutputInfo info;
        info.amount = out.amount;
        info.targetKey = boost::get<CryptoNote::KeyOutput>(out.target).key;
        outputs.push_back(info);
      }
    }
    return NodeLookup::Found;
  } catch (const std::exception&) {
    return NodeLookup::Error;
  }
}


SpentState FuegoRpcClient::keyImageSpentState(const Crypto::KeyImage& keyImage) {
  try {
    Common::JsonValue request(Common::JsonValue::OBJECT);
    request.insert("key_image", Common::podToHex(keyImage));
    const auto json = Common::JsonValue::fromString(daemonPost("/is_key_image_spent", request.toString()));
    if (!json.isObject() || !json.contains("status") || json("status").getString() != "OK" ||
        !json.contains("spent") || !json("spent").isBool()) {
      return SpentState::Unknown;
    }
    return json("spent").getBool() ? SpentState::Spent : SpentState::Unspent;
  } catch (const std::exception&) {
    return SpentState::Unknown;
  }
}

bool FuegoRpcClient::getRandomOutputs(uint64_t amount, uint64_t count,
                                      std::vector<RandomOutputEntry>& entries) {
  try {
    std::ostringstream body;
    body << "{\"amount\":" << amount << ",\"count\":" << count << "}";

    std::string responseBody = daemonPost("/getrandom_outs_json", body.str());
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("status")) return false;
    if (json("status").getString() != "OK") return false;
    if (!json.contains("outs")) return false;

    const auto& outs = json("outs");
    if (!outs.isArray()) return false;

    entries.clear();
    entries.reserve(outs.size());
    for (size_t i = 0; i < outs.size(); ++i) {
      const auto& e = outs[i];
      RandomOutputEntry re;
      re.globalIndex = static_cast<uint64_t>(e("global_index").getInteger());
      Common::podFromHex(e("out_key").getString(), re.outKey);
      entries.push_back(re);
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::reportsUnlockState() {
  std::vector<RandomOutputEntry> entries;
  return getOutputsAt(1, {0}, entries) && entries.size() == 1 && entries.front().unlockKnown;
}

bool FuegoRpcClient::getOutputsAt(uint64_t amount, const std::vector<uint64_t>& indexes,
                                  std::vector<RandomOutputEntry>& entries) {
  try {
    std::ostringstream body;
    body << "{\"amount\":" << amount << ",\"indexes\":[";
    for (size_t i = 0; i < indexes.size(); ++i) {
      if (i > 0) body << ",";
      body << indexes[i];
    }
    body << "]}";

    std::string responseBody = daemonPost("/get_outs_json", body.str());
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("status")) return false;
    if (json("status").getString() != "OK") return false;
    if (!json.contains("outs")) return false;

    const auto& outs = json("outs");
    if (!outs.isArray()) return false;

    entries.clear();
    entries.reserve(outs.size());
    for (size_t i = 0; i < outs.size(); ++i) {
      const auto& e = outs[i];
      RandomOutputEntry re;
      re.globalIndex = static_cast<uint64_t>(e("global_index").getInteger());
      Common::podFromHex(e("out_key").getString(), re.outKey);
      re.unlockKnown = e.contains("unlocked");
      re.unlocked = re.unlockKnown && e("unlocked").getBool();
      entries.push_back(re);
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::resolveAlias(const std::string& alias, std::string& addressOut) {
  try {
    std::string body = "{\"alias\":\"" + alias + "\"}";
    std::string responseBody = daemonPost("/get_alias", body);
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);
    if (!json.isObject() || !json.contains("found")) return false;
    if (!json("found").getBool()) return false;
    addressOut = json("address").getString();
    return true;
  } catch (const std::exception&) { return false; }
}

bool FuegoRpcClient::optimizeWallet(uint64_t threshold, TransferResult& result) {
  try {
    std::string params = "{\"threshold\":" + std::to_string(threshold) + "}";
    std::string respBody = walletJsonRpc("optimize", params);
    if (respBody.empty()) return false;
    auto extract = [&](const std::string& key) -> std::string {
      std::string needle = "\"" + key + "\":\"";
      auto pos = respBody.find(needle);
      if (pos == std::string::npos) return "";
      pos += needle.size();
      auto end = respBody.find("\"", pos);
      if (end == std::string::npos) return "";
      return respBody.substr(pos, end - pos);
    };
    result.txHash = extract("tx_hash");
    result.txSecretKey = extract("tx_secret_key");
    return !result.txHash.empty();
  } catch (const std::exception&) { return false; }
}

bool FuegoRpcClient::createAfkLock(uint64_t amount, uint32_t timeout_hours, uint8_t pair, std::string& lockId, std::string& adaptorPoint, std::string& preSig, std::string& hashLock) {
  if (m_walletHost.empty() || m_walletPort == 0) {
    throw std::runtime_error("Wallet RPC not configured (call setWalletRpc first)");
  }

  std::stringstream params;
  params << "{"
         << "\"amount\": " << amount << ","
         << "\"timeout_hours\": " << timeout_hours << ","
         << "\"pair\": " << static_cast<int>(pair)
         << "}";

  std::string respBody = walletJsonRpc("create_afk_lock", params.str());
  if (respBody.empty()) {
    return false;
  }

  size_t lockIdPos = respBody.find("\"lockId\":\"");
  if (lockIdPos != std::string::npos) {
    lockIdPos += 11;
    size_t lockIdEnd = respBody.find("\"", lockIdPos);
    lockId = respBody.substr(lockIdPos, lockIdEnd - lockIdPos);
  } else {
      return false;
  }

  size_t apPos = respBody.find("\"adaptorPoint\":\"");
  if (apPos != std::string::npos) {
    apPos += 17;
    size_t apEnd = respBody.find("\"", apPos);
    adaptorPoint = respBody.substr(apPos, apEnd - apPos);
  } else {
      return false;
  }

  size_t psPos = respBody.find("\"preSig\":\"");
  if (psPos != std::string::npos) {
    psPos += 11;
    size_t psEnd = respBody.find("\"", psPos);
    preSig = respBody.substr(psPos, psEnd - psPos);
  } else {
      return false;
  }

  size_t hlPos = respBody.find("\"hashLock\":\"");
  if (hlPos != std::string::npos) {
    hlPos += 13;
    size_t hlEnd = respBody.find("\"", hlPos);
    hashLock = respBody.substr(hlPos, hlEnd - hlPos);
  } else {
      return false;
  }

  return true;
}

bool FuegoRpcClient::claimAfkSwap(const std::string& lockId,
                                  const std::string& finalSigHex,
                                  const std::string& targetChain,
                                  const std::string& feeAddress,
                                  const std::string& payoutAddress,
                                  std::string& txHash) {
  if (m_walletHost.empty() || m_walletPort == 0) {
    throw std::runtime_error("Wallet RPC not configured (call setWalletRpc first)");
  }

  std::stringstream params;
  params << "{"
         << "\"swapId\": \"" << lockId << "\","
         << "\"secret_s\": \"" << finalSigHex << "\","
         << "\"target_chain\": \"" << targetChain << "\","
         << "\"fee_address\": \"" << feeAddress << "\","
         << "\"payout_address\": \"" << payoutAddress << "\""
         << "}";

  std::string respBody = walletJsonRpc("claim_afk_swap", params.str());
  if (respBody.empty()) {
    return false;
  }

  size_t txHashPos = respBody.find("\"txHash\":\"");
  if (txHashPos == std::string::npos) {
    txHashPos = respBody.find("\"tx_hash\":\"");
    if (txHashPos == std::string::npos) return false;
    txHashPos += 11;
  } else {
    txHashPos += 10;
  }
  size_t txHashEnd = respBody.find("\"", txHashPos);
  if (txHashEnd == std::string::npos) return false;
  txHash = respBody.substr(txHashPos, txHashEnd - txHashPos);
  return !txHash.empty();
}

bool FuegoRpcClient::getWalletAddress(std::string& address) {
  if (m_walletHost.empty() || m_walletPort == 0) {
    return false;
  }
  std::string respBody = walletJsonRpc("get_address", "{}");
  if (respBody.empty()) {
    return false;
  }
  size_t pos = respBody.find("\"address\":\"");
  if (pos == std::string::npos) {
    return false;
  }
  pos += 11;
  size_t end = respBody.find("\"", pos);
  if (end == std::string::npos) {
    return false;
  }
  address = respBody.substr(pos, end - pos);
  return !address.empty();
}

bool FuegoRpcClient::checkReserveProof(const std::string& address, const std::string& message,
                                        const std::string& signature, bool& good, uint64_t& total) {
  try {
    std::string body = "{\"address\":\"" + address + "\","
                       "\"message\":\"" + message + "\","
                       "\"signature\":\"" + signature + "\"}";
    std::string respBody = daemonPost("/check_reserve_proof", body);
    if (respBody.empty()) return false;

    Common::JsonValue json = Common::JsonValue::fromString(respBody);
    if (!json.isObject()) return false;
    if (json.contains("status") && json("status").getString() != "OK") return false;

    good = json.contains("good") && json("good").getBool();
    total = json.contains("total") ? static_cast<uint64_t>(json("total").getInteger()) : 0;
    return true;
  } catch (const std::exception&) { return false; }
}

} // namespace XfgSwap
