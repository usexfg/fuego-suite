// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even
// the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <string>
#include <cstdint>
#include <thread>
#include <atomic>
#include <memory>
#include "../Logging/LoggerRef.h"
#include "SwapDaemon.h"

// Forward-declare httplib to avoid pulling in the massive header.
namespace httplib { class Server; class Request; }
namespace Common { class JsonValue; }

namespace XfgSwap {

class SwapDaemon;
struct SwapParams;

// Lightweight JSON-RPC server for the Flutter wallet.
// Binds to 127.0.0.1 and exposes swap management methods.
//
// Methods:
//   status          {}                                     → daemon network/profile/readiness status
//   initiate_swap  {pair, xfg_amount, ctr_amount, peer, [role], [expected_peer_pubkey],
//                   [our_swap_secret_key], [swap_id], [afk]}; afk also needs the maker's
//                   signed fill result: offer_id, adaptor_point, hash_lock, pre_sig,
//                   ctr_address, [ctr_claim_pubkey], created_at, maker_signature
//                  → {swap_id, our_swap_pubkey}
//   accept         {swap_id}                              → {success, state}
//   list_swaps     {}                                     → {swaps: [...]} (each with stateName/pairName)
//   swap_status    {swap_id}                              → {swap: {...}} (with stateName/pairName)
//   refund         {swap_id}                              → {success}
//   check_timeouts {}                                     → {processed, refunded: [...]}
//   list_chains    {}                                     → {chains: [...]} catalog + readiness
class RpcServer {
  friend struct RpcServerTestAccess;
public:
  // Every JSON-RPC POST requires X-Swap-Token: <token> or Bearer <token>.
  RpcServer(SwapDaemon& daemon, Logging::ILogger& logger,
            const std::string& controlToken);
  ~RpcServer();

  // Start listening on the given port (127.0.0.1 only).
  // Returns false if the port is already in use.
  bool start(uint16_t port);

  // Stop the server and join the thread.
  void stop();

  bool isRunning() const { return m_running.load(); }

private:
  void registerRoutes();
  bool authorize(const httplib::Request& req) const;

  // JSON-RPC dispatcher: parses body, routes to handler, returns JSON response.
  std::string dispatch(const std::string& body);

  // Individual method handlers — return the "result" portion as a JSON string.
  std::string handleInitiateSwap(const std::string& params);
  std::string handleAccept(const std::string& params);
  std::string handleSplitSwapOutputs(const std::string& params);
  std::string handleGetReserveProof(const std::string& params);
  // Empty when the AFK fill result in `root` is signed by the expected peer; sets ctrPubKey.
  std::string applySignedFillResult(const Common::JsonValue& root, SwapParams& params);
  std::string handleListSwaps(const std::string& params);
  std::string handleSwapStatus(const std::string& params);
  std::string handleRefund(const std::string& params);
  std::string handleCheckTimeouts(const std::string& params);
  std::string handleListChains(const std::string& params);

  // Build a JSON-RPC error response.
  static constexpr int FUNDING_NOT_READY = -32010;
  static constexpr int SPLIT_OUTCOME_UNKNOWN = -32011;
  static std::string rpcError(int code, const std::string& message, int id = 0);
  std::string fundingError(const SwapDaemon::SwapFundingState& funding);
  static std::string rpcSuccess(const std::string& result, int id = 0);

  SwapDaemon& m_daemon;
  Logging::LoggerRef m_logger;
  std::string m_controlToken;
  std::unique_ptr<httplib::Server> m_server;
  std::thread m_thread;
  std::atomic<bool> m_running{false};
};

} // namespace XfgSwap
