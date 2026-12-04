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

#include <cstdint>
#include <exception>
#include <string>

namespace XfgSwap {
namespace FuegoRpcWire {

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
constexpr const char* kOptimize = "optimize";
constexpr const char* kGetAddress = "get_address";
constexpr const char* kGetTransfers = "get_transfers";
constexpr const char* kCreateAfkLock = "create_afk_lock";
constexpr const char* kClaimAfkSwap = "claim_afk_swap";
}

constexpr const char* kDaemonHttpPaths[] = {
    DaemonHttp::kGetHeight, DaemonHttp::kGetInfo, DaemonHttp::kSendRawTransaction,
    DaemonHttp::kGetTransactions, DaemonHttp::kGetRandomOutsJson, DaemonHttp::kGetOutsJson,
    DaemonHttp::kGetOutputIndexesBinary, DaemonHttp::kIsKeyImageSpent,
    DaemonHttp::kGetFuegoPrice, DaemonHttp::kGetAlias, DaemonHttp::kJsonRpc};

constexpr const char* kDaemonJsonRpcMethods[] = {
    DaemonJsonRpc::kTransactionJson, DaemonJsonRpc::kCheckReserveProof};

constexpr const char* kWalletJsonRpcMethods[] = {
    WalletJsonRpc::kTransfer, WalletJsonRpc::kOptimize, WalletJsonRpc::kGetBalance, WalletJsonRpc::kGetAddress,
    WalletJsonRpc::kGetTransfers, WalletJsonRpc::kCreateAfkLock, WalletJsonRpc::kClaimAfkSwap};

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

}  // namespace FuegoRpcWire
}  // namespace XfgSwap
