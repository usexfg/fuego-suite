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
#include "FuegoRpcWire.h"
#include "Common/Base64.h"
#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "Rpc/CoreRpcServerCommandsDefinitions.h"
#include "Serialization/SerializationTools.h"
#include "Common/WinCompat.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <sstream>
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#endif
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

namespace {

constexpr size_t MAX_RESPONSE_HEADER_BYTES = 64 * 1024;

uint64_t millisecondsSince(const std::chrono::steady_clock::time_point& start) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

void limitNextRecv(int sock, uint64_t remainingMs) {
  const uint64_t waitMs = std::max<uint64_t>(remainingMs, 1);
#ifdef _WIN32
  DWORD tvMs = static_cast<DWORD>(waitMs);
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tvMs), sizeof(tvMs));
#else
  struct timeval tv;
  tv.tv_sec = static_cast<time_t>(waitMs / 1000);
  tv.tv_usec = static_cast<suseconds_t>((waitMs % 1000) * 1000);
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

std::string systemResolveIpv4(const std::string& host) {
  struct addrinfo hints, *result = nullptr;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || !result) return "";
  char text[INET_ADDRSTRLEN] = {0};
  const sockaddr_in* resolved = reinterpret_cast<const sockaddr_in*>(result->ai_addr);
  const bool ok = inet_ntop(AF_INET, &resolved->sin_addr, text, sizeof(text)) != nullptr;
  freeaddrinfo(result);
  return ok ? std::string(text) : std::string();
}

// A connect that must finish inside `budgetMs`; the socket is blocking again afterwards.
void connectWithin(int sock, const std::string& address, uint16_t port, uint64_t budgetMs) {
  sockaddr_in target;
  std::memset(&target, 0, sizeof(target));
  target.sin_family = AF_INET;
  target.sin_port = htons(port);
  if (inet_pton(AF_INET, address.c_str(), &target.sin_addr) != 1) throw std::runtime_error("Bad address " + address);
  if (budgetMs == 0) throw std::runtime_error("HTTP deadline exhausted before connect");
#ifdef _WIN32
  u_long nonBlocking = 1;
  ioctlsocket(sock, FIONBIO, &nonBlocking);
  const int ret = connect(sock, reinterpret_cast<sockaddr*>(&target), sizeof(target));
  const bool pending = ret < 0 && WSAGetLastError() == WSAEWOULDBLOCK;
#else
  const int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);
  const int ret = connect(sock, reinterpret_cast<sockaddr*>(&target), sizeof(target));
  const bool pending = ret < 0 && errno == EINPROGRESS;
#endif
  if (ret < 0 && !pending) throw std::runtime_error("Failed to connect to " + address + ":" + std::to_string(port));
  if (pending) {
#ifdef _WIN32
    WSAPOLLFD waitFor{static_cast<SOCKET>(sock), POLLWRNORM, 0};
    const int ready = WSAPoll(&waitFor, 1, static_cast<int>(budgetMs));
#else
    pollfd waitFor{sock, POLLOUT, 0};
    const int ready = poll(&waitFor, 1, static_cast<int>(budgetMs));
#endif
    if (ready <= 0) throw std::runtime_error("Connect to " + address + ":" + std::to_string(port) + " exceeded the deadline");
    int connectError = 0;
    socklen_t errorLength = sizeof(connectError);
    getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&connectError), &errorLength);
    if (connectError != 0) throw std::runtime_error("Failed to connect to " + address + ":" + std::to_string(port));
  }
#ifdef _WIN32
  u_long blocking = 0;
  ioctlsocket(sock, FIONBIO, &blocking);
#else
  fcntl(sock, F_SETFL, flags);
#endif
}

struct SocketCloser {
  int sock;
  ~SocketCloser() { close(sock); }
};

}  // namespace

std::string FuegoRpcClient::httpPost(const std::string& host, uint16_t port,
                                     const std::string& path, const std::string& body,
                                     const std::string& basicCredentials, bool sendSwapToken) {
  const auto started = std::chrono::steady_clock::now();
  int sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0) {
    throw std::runtime_error("Failed to create socket");
  }
  SocketCloser closer{sock};

#ifdef _WIN32
  DWORD sendTimeoutMs = 10000;
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeoutMs), sizeof(sendTimeoutMs));
#else
  struct timeval sendTimeout;
  sendTimeout.tv_sec = 10;
  sendTimeout.tv_usec = 0;
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
#endif
  limitNextRecv(sock, m_totalTimeoutMs);

  const uint64_t resolveBudgetMs = m_totalTimeoutMs > millisecondsSince(started) ? m_totalTimeoutMs - millisecondsSince(started) : 0;
  const std::string address = FuegoRpcWire::resolveIpv4Within(host, resolveBudgetMs, systemResolveIpv4);
  if (address.empty()) {
    throw std::runtime_error("Failed to resolve host within the deadline: " + host);
  }
  connectWithin(sock, address, port, m_totalTimeoutMs > millisecondsSince(started) ? m_totalTimeoutMs - millisecondsSince(started) : 0);
  limitNextRecv(sock, m_totalTimeoutMs > millisecondsSince(started) ? m_totalTimeoutMs - millisecondsSince(started) : 1);

  std::ostringstream req;
  req << "POST " << path << " HTTP/1.1\r\n";
  req << "Host: " << host << ":" << port << "\r\n";
  req << "Content-Type: application/json\r\n";
  if (sendSwapToken && !m_swapToken.empty()) {
    req << "X-Swap-Token: " << m_swapToken << "\r\n";
  }
  if (!basicCredentials.empty()) {
    req << "Authorization: Basic " << Tools::Base64::encode(basicCredentials) << "\r\n";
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
    throw std::runtime_error("Failed to send HTTP request");
  }

  // fuegod keeps the socket open after the reply, so a reply with a Content-Length is read
  // for exactly that many bytes. Every recv shares one wall-clock deadline.
  auto receiveMore = [&](std::string& into, size_t most) -> size_t {
    const uint64_t elapsed = millisecondsSince(started);
    if (elapsed >= m_totalTimeoutMs) throw std::runtime_error("HTTP reply exceeded the total timeout");
    limitNextRecv(sock, m_totalTimeoutMs - elapsed);
    char buf[4096];
    const ssize_t n = recv(sock, buf, std::min(sizeof(buf), most), 0);
    if (n < 0) throw std::runtime_error("HTTP reply timed out or failed");
    into.append(buf, static_cast<size_t>(n));
    return static_cast<size_t>(n);
  };

  std::string response;
  size_t headerEnd = std::string::npos;
  while (headerEnd == std::string::npos) {
    if (response.size() > MAX_RESPONSE_HEADER_BYTES) throw std::runtime_error("HTTP response headers too large");
    if (receiveMore(response, 4096) == 0) break;
    headerEnd = response.find("\r\n\r\n");
  }
  if (headerEnd == std::string::npos) {
    throw std::runtime_error("Malformed HTTP response (no header terminator)");
  }

  const std::string headerBlock = response.substr(0, headerEnd);
  const int status = FuegoRpcWire::parseHttpStatus(headerBlock);
  if (!FuegoRpcWire::isSuccessStatus(status)) {
    throw std::runtime_error("HTTP status " + std::to_string(status) + " from " + host + ":" + std::to_string(port) + path);
  }
  if (FuegoRpcWire::usesChunkedTransferEncoding(headerBlock)) {
    throw std::runtime_error("HTTP chunked transfer encoding is not supported");
  }

  uint64_t contentLength = 0;
  const FuegoRpcWire::ContentLength lengthKind =
      FuegoRpcWire::parseContentLength(response.substr(0, headerEnd), m_maxResponseBodyBytes, contentLength);
  if (lengthKind == FuegoRpcWire::ContentLength::INVALID) {
    throw std::runtime_error("HTTP response has an invalid or oversize Content-Length");
  }

  const size_t bodyStart = headerEnd + 4;
  if (lengthKind == FuegoRpcWire::ContentLength::VALID) {
    while (response.size() - bodyStart < contentLength) {
      const size_t missing = static_cast<size_t>(contentLength) - (response.size() - bodyStart);
      if (receiveMore(response, missing) == 0) throw std::runtime_error("HTTP response body truncated");
    }
    return response.substr(bodyStart, static_cast<size_t>(contentLength));
  }

  while (true) {
    if (response.size() - bodyStart > m_maxResponseBodyBytes) throw std::runtime_error("HTTP response body exceeds the cap");
    if (receiveMore(response, 4096) == 0) break;
  }
  return response.substr(bodyStart);
}

std::string FuegoRpcClient::daemonPost(const std::string& path, const std::string& body) {
  return httpPost(m_host, m_port, path, body, "", true);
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

  const std::string credentials = m_walletUser.empty() ? std::string() : m_walletUser + ":" + m_walletPass;
  return httpPost(m_walletHost, m_walletPort, FuegoRpcWire::DaemonHttp::kJsonRpc, body.str(), credentials);
}

// ── Daemon RPC methods ───────────────────────────────────────────────

// available_balance is the unlocked spendable balance. The locked amount is excluded on
// purpose: an amount that is already escrowed or still maturing cannot fund a new swap,
// and treating it as spendable would let the node over-advertise.
bool FuegoRpcClient::getSpendableBalance(uint64_t& atomic) {
  try {
    return FuegoRpcWire::parseWalletSpendableBalance(
        walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kGetBalance, "{}"), atomic);
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getHeight(uint32_t& height) {
  try {
    std::string responseBody = daemonPost(FuegoRpcWire::DaemonHttp::kGetHeight, "{}");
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

bool FuegoRpcClient::sendRawTransaction(const std::string& txHex) {
  try {
    Common::JsonValue reqJson(Common::JsonValue::OBJECT);
    reqJson.insert("tx_as_hex", txHex);

    std::string responseBody = daemonPost(FuegoRpcWire::DaemonHttp::kSendRawTransaction, reqJson.toString());
    Common::JsonValue json = Common::JsonValue::fromString(responseBody);

    if (!json.isObject() || !json.contains("status")) {
      return false;
    }

    return json("status").getString() == "OK";
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getInfo(NodeInfo& info) {
  try {
    std::string responseBody = daemonPost(FuegoRpcWire::DaemonHttp::kGetInfo, "{}");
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
    std::string responseBody = daemonPost(FuegoRpcWire::DaemonHttp::kGetFuegoPrice, "{}");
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

    std::string responseBody = walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kTransfer, params.str());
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

bool walletResultObject(const std::string& responseBody, Common::JsonValue& result) {
  Common::JsonValue json = Common::JsonValue::fromString(responseBody);
  if (!json.isObject() || json.contains("error") || !json.contains("result") || !json("result").isObject()) {
    return false;
  }
  result = json("result");
  return true;
}

}

bool FuegoRpcClient::fundSwapNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t mixin,
                                   TransferResult& result) {
  try {
    std::ostringstream params;
    params << "{\"notes\":[";
    for (size_t i = 0; i < notes.size(); ++i) {
      params << (i ? "," : "") << "{\"key\":\"" << notes[i].first << "\",\"amount\":" << notes[i].second << "}";
    }
    params << "],\"mixin\":" << mixin << "}";
    Common::JsonValue res;
    if (!walletResultObject(walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kFundSwapNotes, params.str()), res) || !res.contains("tx_hash")) {
      return false;
    }
    result.txHash = res("tx_hash").getString();
    result.txSecretKey = res.contains("tx_secret_key") ? res("tx_secret_key").getString() : "";
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::payAuntPolFee(uint64_t amount, const std::string& bindingHex, std::string& txHash) {
  try {
    std::ostringstream params;
    params << "{\"amount\":" << amount << ",\"binding\":\"" << bindingHex << "\"}";
    Common::JsonValue res;
    if (!walletResultObject(walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kAuntPolFee, params.str()), res) || !res.contains("tx_hash")) {
      return false;
    }
    txHash = res("tx_hash").getString();
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

// ── Daemon RPC: transaction inspection ───────────────────────────────

bool FuegoRpcClient::getTransactionConfirmations(const std::string& txHashHex,
                                                  uint32_t& confirmations) {
  confirmations = 0;
  Crypto::Hash parsed{};
  if (!Common::podFromHex(txHashHex, parsed)) return false;
  try {
    Common::JsonValue request(Common::JsonValue::OBJECT);
    request.insert("jsonrpc", "2.0");
    request.insert("id", static_cast<int64_t>(0));
    request.insert("method", std::string(FuegoRpcWire::DaemonJsonRpc::kTransactionJson));
    Common::JsonValue params(Common::JsonValue::OBJECT);
    params.insert("hash", txHashHex);
    request.insert("params", params);
    const auto response = Common::JsonValue::fromString(
        daemonPost(FuegoRpcWire::DaemonHttp::kJsonRpc, request.toString()));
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

namespace {

// Outputs of other kinds are left out, so outputIndex, not the vector position, names the output.
std::vector<TxOutputInfo> describeSpendableOutputs(const CryptoNote::Transaction& tx) {
  std::vector<TxOutputInfo> described;
  described.reserve(tx.outputs.size());
  for (size_t position = 0; position < tx.outputs.size(); ++position) {
    const CryptoNote::TransactionOutput& out = tx.outputs[position];
    TxOutputInfo info;
    info.amount = out.amount;
    info.outputIndex = static_cast<uint32_t>(position);
    if (out.target.type() == typeid(CryptoNote::KeyOutput)) {
      info.targetKey = boost::get<CryptoNote::KeyOutput>(out.target).key;
    } else if (out.target.type() == typeid(CryptoNote::TransactionOutputSwapEscrow)) {
      const auto& escrow = boost::get<CryptoNote::TransactionOutputSwapEscrow>(out.target);
      info.isSwapEscrow = true;
      info.escrowClaimKey = escrow.claimKey;
      info.escrowRefundKey = escrow.refundKey;
      info.escrowAdaptorPoint = escrow.adaptorPoint;
      info.escrowRefundTimeout = escrow.refundTimeout;
    } else {
      continue;
    }
    described.push_back(info);
  }
  return described;
}

bool parseOutputEntries(const std::string& responseBody, std::vector<RandomOutputEntry>& entries) {
  const Common::JsonValue json = Common::JsonValue::fromString(responseBody);
  if (!json.isObject() || !json.contains("status") || json("status").getString() != CORE_RPC_STATUS_OK ||
      !json.contains("outs") || !json("outs").isArray()) {
    return false;
  }
  const Common::JsonValue& outs = json("outs");
  std::vector<RandomOutputEntry> parsed(outs.size());
  for (size_t i = 0; i < outs.size(); ++i) {
    const int64_t globalIndex = outs[i]("global_index").getInteger();
    if (globalIndex < 0 || !Common::podFromHex(outs[i]("out_key").getString(), parsed[i].outKey)) return false;
    parsed[i].globalIndex = static_cast<uint64_t>(globalIndex);
  }
  entries = std::move(parsed);
  return true;
}

}

bool FuegoRpcClient::getTransactionOutputs(const std::string& txHashHex,
                                           std::vector<TxOutputInfo>& outputs) {
  return lookupTransactionOutputs(txHashHex, outputs) == NodeLookup::Found;
}

NodeLookup FuegoRpcClient::lookupTransactionOutputs(const std::string& txHashHex,
                                                    std::vector<TxOutputInfo>& outputs) {
  TransactionLookup found;
  const NodeLookup answer = lookupTransaction(txHashHex, found);
  if (answer == NodeLookup::Found) outputs = std::move(found.outputs);
  return answer;
}

NodeLookup FuegoRpcClient::lookupTransaction(const std::string& txHashHex, TransactionLookup& found) {
  try {
    const Common::JsonValue json = Common::JsonValue::fromString(
        daemonPost(FuegoRpcWire::DaemonHttp::kGetTransactions, "{\"txs_hashes\":[\"" + txHashHex + "\"]}"));
    if (!json.isObject()) return NodeLookup::Error;
    if (json.contains("missed_tx") && json("missed_tx").isArray() && json("missed_tx").size() > 0) {
      return NodeLookup::Missing;
    }
    if (!json.contains("txs_as_hex") || !json("txs_as_hex").isArray() || json("txs_as_hex").size() != 1) {
      return NodeLookup::Error;
    }

    std::vector<uint8_t> txBlob;
    CryptoNote::Transaction tx;
    if (!Common::fromHex(json("txs_as_hex")[0].getString(), txBlob) || txBlob.empty() ||
        !CryptoNote::fromBinaryArray(tx, txBlob) ||
        Common::podToHex(CryptoNote::getObjectHash(tx)) != txHashHex) {
      return NodeLookup::Error;
    }
    found.unlockTime = tx.unlockTime;
    found.outputs = describeSpendableOutputs(tx);
    return NodeLookup::Found;
  } catch (const std::exception&) {
    return NodeLookup::Error;
  }
}

bool FuegoRpcClient::getTransactionGlobalIndexes(const std::string& txHashHex, std::vector<uint64_t>& indexes) {
  try {
    CryptoNote::COMMAND_RPC_GET_TX_GLOBAL_OUTPUTS_INDEXES::request request;
    CryptoNote::COMMAND_RPC_GET_TX_GLOBAL_OUTPUTS_INDEXES::response response;
    if (!Common::podFromHex(txHashHex, request.txid)) return false;
    const std::string reply = daemonPost(FuegoRpcWire::DaemonHttp::kGetOutputIndexesBinary,
                                         CryptoNote::storeToBinaryKeyValue(request));
    if (!CryptoNote::loadFromBinaryKeyValue(response, reply) || response.status != CORE_RPC_STATUS_OK) return false;
    indexes = std::move(response.o_indexes);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::getConfirmedOutgoingTransfers(std::vector<FuegoRpcWire::WalletTransferRef>& transfers) {
  try {
    return FuegoRpcWire::parseConfirmedOutgoingTransfers(
        walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kGetTransfers, "{}"), transfers);
  } catch (const std::exception&) {
    return false;
  }
}

SpentState FuegoRpcClient::keyImageSpentState(const Crypto::KeyImage& keyImage) {
  try {
    Common::JsonValue request(Common::JsonValue::OBJECT);
    request.insert("key_image", Common::podToHex(keyImage));
    const auto json = Common::JsonValue::fromString(daemonPost(FuegoRpcWire::DaemonHttp::kIsKeyImageSpent, request.toString()));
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

    return parseOutputEntries(daemonPost(FuegoRpcWire::DaemonHttp::kGetRandomOutsJson, body.str()), entries);
  } catch (const std::exception&) {
    return false;
  }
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

    return parseOutputEntries(daemonPost(FuegoRpcWire::DaemonHttp::kGetOutsJson, body.str()), entries);
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::resolveAlias(const std::string& alias, std::string& addressOut) {
  try {
    std::string body = "{\"alias\":\"" + alias + "\"}";
    std::string responseBody = daemonPost(FuegoRpcWire::DaemonHttp::kGetAlias, body);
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
    std::string respBody = walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kOptimize, params);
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

  std::string respBody = walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kCreateAfkLock, params.str());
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

  std::string respBody = walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kClaimAfkSwap, params.str());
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
  try {
    Common::JsonValue result;
    if (!walletResultObject(walletJsonRpc(FuegoRpcWire::WalletJsonRpc::kGetAddress, "{}"), result) ||
        !result.contains("address")) {
      return false;
    }
    address = result("address").getString();
    return !address.empty();
  } catch (const std::exception&) {
    return false;
  }
}

bool FuegoRpcClient::checkReserveProof(const std::string& address, const std::string& message,
                                        const std::string& signature, bool& good, uint64_t& total) {
  try {
    Common::JsonValue params(Common::JsonValue::OBJECT);
    params.insert("address", address);
    params.insert("message", message);
    params.insert("signature", signature);
    Common::JsonValue request(Common::JsonValue::OBJECT);
    request.insert("jsonrpc", "2.0");
    request.insert("id", static_cast<int64_t>(0));
    request.insert("method", std::string(FuegoRpcWire::DaemonJsonRpc::kCheckReserveProof));
    request.insert("params", params);
    const std::string respBody = daemonPost(FuegoRpcWire::DaemonHttp::kJsonRpc, request.toString());
    if (respBody.empty()) return false;

    const Common::JsonValue json = Common::JsonValue::fromString(respBody);
    if (!json.isObject() || json.contains("error") || !json.contains("result")) return false;
    const Common::JsonValue& result = json("result");
    if (!result.isObject()) return false;

    good = result.contains("good") && result("good").getBool();
    total = result.contains("total") ? static_cast<uint64_t>(result("total").getInteger()) : 0;
    return true;
  } catch (const std::exception&) { return false; }
}

} // namespace XfgSwap
