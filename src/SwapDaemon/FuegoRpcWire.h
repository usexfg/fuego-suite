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

#pragma once

#include "Common/JsonValue.h"

#include <cctype>
#include <cstdio>
#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace XfgSwap {
namespace FuegoRpcWire {

// The status code of a reply's status line ("HTTP/1.1 200 OK"), or 0 when the line is malformed.
inline int parseHttpStatus(const std::string& headerBlock) {
  const size_t space = headerBlock.find(' ');
  if (headerBlock.compare(0, 5, "HTTP/") != 0 || space == std::string::npos || headerBlock.size() < space + 4) return 0;
  int status = 0;
  for (size_t i = space + 1; i < space + 4; ++i) {
    if (headerBlock[i] < '0' || headerBlock[i] > '9') return 0;
    status = status * 10 + (headerBlock[i] - '0');
  }
  const bool endsHere = headerBlock.size() == space + 4 || headerBlock[space + 4] == ' ' || headerBlock[space + 4] == '\r';
  return status >= 100 && endsHere ? status : 0;
}

inline bool isSuccessStatus(int status) { return status >= 200 && status < 300; }

// True when any header line is Transfer-Encoding naming chunked. The client does not decode chunk
// framing, so such a reply is refused rather than parsed with the framing inside the body.
inline bool usesChunkedTransferEncoding(const std::string& headerBlock) {
  const std::string name = "transfer-encoding";
  size_t lineStart = headerBlock.find("\r\n");
  while (lineStart != std::string::npos) {
    lineStart += 2;
    const size_t lineEnd = headerBlock.find("\r\n", lineStart);
    std::string line = headerBlock.substr(lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart);
    lineStart = lineEnd;
    for (char& c : line) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (line.compare(0, name.size(), name) == 0 && line.find("chunked", name.size()) != std::string::npos) return true;
  }
  return false;
}

// Resolves `host` to a dotted IPv4 string, giving up after `timeoutMs`. A numeric address is
// returned as is. The lookup runs on its own thread because getaddrinfo cannot be interrupted;
// an abandoned lookup finishes harmlessly on its own. Returns "" on failure or timeout.
inline std::string resolveIpv4Within(const std::string& host, uint64_t timeoutMs,
                                     const std::function<std::string(const std::string&)>& resolver) {
  unsigned a, b, c, d;
  char tail;
  if (std::sscanf(host.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
    return host;
  }
  struct Shared {
    std::mutex mutex;
    std::condition_variable done;
    bool finished = false;
    std::string address;
  };
  const auto shared = std::make_shared<Shared>();
  std::thread([shared, host, resolver]() {
    const std::string address = resolver(host);
    std::lock_guard<std::mutex> lock(shared->mutex);
    shared->address = address;
    shared->finished = true;
    shared->done.notify_all();
  }).detach();
  std::unique_lock<std::mutex> lock(shared->mutex);
  if (!shared->done.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() { return shared->finished; })) return "";
  return shared->address;
}

enum class ContentLength { ABSENT, VALID, INVALID };

// `headerBlock` is the status line and headers without the closing blank line. A length that is
// not plain digits, overflows 64 bits, exceeds `maxValue`, or appears twice with different
// values is INVALID.
inline ContentLength parseContentLength(const std::string& headerBlock, uint64_t maxValue, uint64_t& value) {
  const std::string name = "content-length";
  bool found = false;
  size_t lineStart = headerBlock.find("\r\n");
  while (lineStart != std::string::npos) {
    lineStart += 2;
    const size_t lineEnd = headerBlock.find("\r\n", lineStart);
    const std::string line = headerBlock.substr(lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart);
    lineStart = lineEnd;
    const size_t colon = line.find(':');
    if (colon != name.size()) continue;
    bool sameName = true;
    for (size_t i = 0; i < name.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(line[i])) != name[i]) sameName = false;
    if (!sameName) continue;

    size_t begin = colon + 1;
    size_t end = line.size();
    while (begin < end && (line[begin] == ' ' || line[begin] == '\t')) ++begin;
    while (end > begin && (line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
    if (begin == end) return ContentLength::INVALID;
    uint64_t parsed = 0;
    for (size_t i = begin; i < end; ++i) {
      if (line[i] < '0' || line[i] > '9') return ContentLength::INVALID;
      const uint64_t digit = static_cast<uint64_t>(line[i] - '0');
      if (parsed > (UINT64_MAX - digit) / 10) return ContentLength::INVALID;
      parsed = parsed * 10 + digit;
    }
    if (parsed > maxValue) return ContentLength::INVALID;
    if (found && parsed != value) return ContentLength::INVALID;
    value = parsed;
    found = true;
  }
  return found ? ContentLength::VALID : ContentLength::ABSENT;
}

// Every endpoint and method name FuegoRpcClient sends. test_rpc_method_names checks each
// one against the server tables, and that FuegoRpcClient.cpp holds no name literal outside
// this list.
namespace DaemonHttp {
constexpr const char* kGetHeight = "/getheight";
constexpr const char* kGetInfo = "/getinfo";
constexpr const char* kSendRawTransaction = "/sendrawtransaction";
constexpr const char* kGetTransactions = "/gettransactions";
constexpr const char* kGetRandomOutsJson = "/getrandom_outs_json";
constexpr const char* kGetOutsJson = "/get_outs_json";
constexpr const char* kGetOutputIndexesBinary = "/get_o_indexes.bin";
constexpr const char* kIsKeyImageSpent = "/is_key_image_spent";
constexpr const char* kGetFuegoPrice = "/get_fuego_price";
constexpr const char* kGetAlias = "/get_alias";
constexpr const char* kJsonRpc = "/json_rpc";
}

namespace DaemonJsonRpc {
constexpr const char* kTransactionJson = "f_transaction_json";
constexpr const char* kCheckReserveProof = "check_reserve_proof";
}

namespace WalletJsonRpc {
constexpr const char* kTransfer = "transfer";
constexpr const char* kGetBalance = "getbalance";
constexpr const char* kGetAddress = "get_address";
constexpr const char* kGetTransfers = "get_transfers";
constexpr const char* kCreateAfkLock = "create_afk_lock";
constexpr const char* kClaimAfkSwap = "claim_afk_swap";
constexpr const char* kFundSwapNotes = "fund_swap_notes";
constexpr const char* kAuntPolFee = "auntpol_fee";
constexpr const char* kOptimize = "optimize";
}

constexpr const char* kDaemonHttpPaths[] = {
    DaemonHttp::kGetHeight, DaemonHttp::kGetInfo, DaemonHttp::kSendRawTransaction,
    DaemonHttp::kGetTransactions, DaemonHttp::kGetRandomOutsJson, DaemonHttp::kGetOutsJson,
    DaemonHttp::kGetOutputIndexesBinary, DaemonHttp::kIsKeyImageSpent,
    DaemonHttp::kGetFuegoPrice, DaemonHttp::kGetAlias, DaemonHttp::kJsonRpc};

constexpr const char* kDaemonJsonRpcMethods[] = {
    DaemonJsonRpc::kTransactionJson, DaemonJsonRpc::kCheckReserveProof};

constexpr const char* kWalletJsonRpcMethods[] = {
    WalletJsonRpc::kTransfer, WalletJsonRpc::kGetBalance, WalletJsonRpc::kGetAddress,
    WalletJsonRpc::kGetTransfers, WalletJsonRpc::kCreateAfkLock, WalletJsonRpc::kClaimAfkSwap,
    WalletJsonRpc::kFundSwapNotes, WalletJsonRpc::kAuntPolFee, WalletJsonRpc::kOptimize};

// The wallet RPC answers a JSON-RPC envelope: {"result": {"available_balance": N, ...}}.
// available_balance is the unlocked, spendable amount; locked and pending coins are excluded
// because they cannot fund a new escrow. Returns false on any malformed or error reply so
// callers fail closed.
inline bool parseWalletSpendableBalance(const std::string& body, uint64_t& atomic) {
  try {
    const Common::JsonValue json = Common::JsonValue::fromString(body);
    if (!json.isObject() || json.contains("error") || !json.contains("result")) return false;
    const Common::JsonValue& result = json("result");
    if (!result.isObject() || !result.contains("available_balance")) return false;
    const int64_t value = result("available_balance").getInteger();
    atomic = value <= 0 ? 0 : static_cast<uint64_t>(value);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

// One confirmed wallet transaction as the wallet's get_transfers lists it. The wallet RPC
// reports no per-output data, so this is only a pointer to a transaction the node can
// return in full.
struct WalletTransferRef {
  std::string txHashHex;
  uint64_t blockHeight = 0;
  uint64_t unlockTime = 0;
};

// Incoming transfers are left out. Unconfirmed transactions are never listed by get_transfers. A malformed entry fails the
// whole parse rather than being skipped, so a funding decision never rests on a partial list.
inline bool parseConfirmedOutgoingTransfers(const std::string& body, std::vector<WalletTransferRef>& refs) {
  try {
    const Common::JsonValue json = Common::JsonValue::fromString(body);
    if (!json.isObject() || json.contains("error") || !json.contains("result")) return false;
    const Common::JsonValue& result = json("result");
    if (!result.isObject() || !result.contains("transfers") || !result("transfers").isArray()) return false;
    const Common::JsonValue& transfers = result("transfers");
    refs.clear();
    for (size_t i = 0; i < transfers.size(); ++i) {
      const Common::JsonValue& entry = transfers[i];
      if (!entry.isObject() || !entry.contains("transactionHash") || !entry.contains("blockIndex") ||
          !entry.contains("unlockTime") || !entry.contains("output")) {
        return false;
      }
      if (!entry("output").getBool()) continue;
      WalletTransferRef ref;
      ref.txHashHex = entry("transactionHash").getString();
      const int64_t blockIndex = entry("blockIndex").getInteger();
      const int64_t unlockTime = entry("unlockTime").getInteger();
      if (ref.txHashHex.size() != 64 || blockIndex < 0 || unlockTime < 0) return false;
      ref.blockHeight = static_cast<uint64_t>(blockIndex);
      ref.unlockTime = static_cast<uint64_t>(unlockTime);
      refs.push_back(std::move(ref));
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace FuegoRpcWire
}  // namespace XfgSwap
