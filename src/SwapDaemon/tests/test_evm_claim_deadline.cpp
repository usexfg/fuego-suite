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

// EVM deadlines, finality and clock trust, against a scripted JSON-RPC node
// whose latest and finalized blocks can disagree.

#include "Common/JsonValue.h"
#include "ScriptedPointTimelock.h"
#include "SwapDaemon/Ethereum/EthChainClient.h"
#include "SwapDaemon/Ethereum/EthRpcClient.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapTimelock.h"
#include <HTTP/httplib.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

using namespace XfgSwap;
using ScriptedEvm::addressWord;
using ScriptedEvm::word;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", label.c_str());
  }
}

static const char* const REGISTRY = CANONICAL_PTLC_REGISTRY_ADDRESS;
static const char* const RECIPIENT = "0x00000000000000000000000000000000000000aa";
static const uint64_t AMOUNT = 1000000;
static const uint64_t BLOCK = 1000000;

struct LockView {
  bool present = true;
  uint64_t deadline = 0;
  bool claimed = false;
  bool refunded = false;
};

struct Chain {
  uint64_t latestTime = static_cast<uint64_t>(std::time(nullptr));
  uint64_t finalizedTime = latestTime - 900;
  bool hasFinalized = true;
  bool silent = false;
  LockView latest;
  LockView finalized;
};

class ScriptedEvmNode {
public:
  ScriptedEvmNode() {
    m_server.Post("/", [this](const httplib::Request& request, httplib::Response& response) {
      const Common::JsonValue call = Common::JsonValue::fromString(request.body);
      std::lock_guard<std::mutex> guard(m_mutex);
      const std::string result = chain.silent ? "" : answer(call("method").getString(), call("params"));
      response.set_content("{\"jsonrpc\":\"2.0\",\"id\":" + call("id").toString() +
                               (result.empty() ? ",\"error\":{\"code\":-1,\"message\":\"no answer\"}}"
                                               : ",\"result\":" + result + "}"),
                           "application/json");
    });
    m_port = m_server.bind_to_any_port("127.0.0.1");
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
  }
  ~ScriptedEvmNode() {
    m_server.stop();
    if (m_thread.joinable()) m_thread.join();
  }
  std::string url() const { return "http://127.0.0.1:" + std::to_string(m_port); }

  void set(const std::function<void(Chain&)>& change) {
    std::lock_guard<std::mutex> guard(m_mutex);
    change(chain);
  }

private:
  static std::string quantity(uint64_t value) {
    std::ostringstream out;
    out << "\"0x" << std::hex << value << "\"";
    return out.str();
  }
  std::string block(uint64_t timestamp) const {
    return "{\"number\":" + quantity(BLOCK) + ",\"timestamp\":" + quantity(timestamp) +
           ",\"baseFeePerGas\":\"0x3b9aca00\"}";
  }
  static std::string contract(const LockView& lock) {
    if (!lock.present) return "\"0x" + std::string(8 * 64, '0') + "\"";
    return "\"0x" + addressWord("0x00000000000000000000000000000000000000bb") + addressWord(RECIPIENT) +
           word(AMOUNT) + addressWord(ScriptedEvm::GENERATOR_ADDRESS) + word(lock.deadline) +
           word(lock.claimed ? 1 : 0) + word(lock.refunded ? 1 : 0) +
           (lock.claimed ? std::string(63, '0') + "1" : std::string(64, '0')) + "\"";
  }
  std::string answer(const std::string& method, const Common::JsonValue& params) const {
    if (method == "eth_chainId") return "\"0x1\"";
    if (method == "eth_blockNumber") return quantity(BLOCK);
    if (method == "eth_getCode") return "\"" + ScriptedEvm::pinnedRuntimeCode() + "\"";
    if (method == "eth_getBlockByNumber") {
      if (params[0].getString() == "finalized")
        return chain.hasFinalized ? block(chain.finalizedTime) : std::string("null");
      return block(chain.latestTime);
    }
    if (method == "eth_call") {
      const std::string tag = params[1].getString();
      if (tag == "finalized") return chain.hasFinalized ? contract(chain.finalized) : std::string();
      return contract(chain.latest);
    }
    return "";
  }

  httplib::Server m_server;
  std::thread m_thread;
  std::mutex m_mutex;
  int m_port = 0;
  Chain chain;
};

static std::unique_ptr<EthChainClient> clientFor(const ScriptedEvmNode& node) {
  auto rpc = std::make_unique<EthRpcClient>(node.url(), 0, std::string(64, '1'),
                                            "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A", 1);
  rpc->setPtlcRegistry(REGISTRY);
  return std::make_unique<EthChainClient>(std::move(rpc), "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A", "ETH");
}

static SwapParams lockedSwap() {
  SwapParams params{};
  params.pair = SwapPair::ETH;
  params.ctrLockTxId = std::string(64, 'c');
  params.ctrAmount = AtomicAmount(std::to_string(AMOUNT));
  params.ctrAddress = RECIPIENT;
  params.requiredConfirmations = 6;
  std::memset(&params.adaptorSecret, 0x5a, sizeof(params.adaptorSecret));
  ScriptedEvm::usePointLock(params);
  return params;
}

static uint64_t clockNow() { return static_cast<uint64_t>(std::time(nullptr)); }

// A chain whose lock is open at both tags until `deadline`.
static void openLock(ScriptedEvmNode& node, uint64_t deadline) {
  node.set([&](Chain& chain) {
    chain = Chain{};
    chain.latest.deadline = chain.finalized.deadline = deadline;
  });
}

static void testClaimRunway() {
  ScriptedEvmNode node;
  auto bob = clientFor(node);
  const SwapParams params = lockedSwap();
  const uint64_t runway = claimRunwayTicks(SwapPair::ETH);
  check(runway == 7200, "the EVM claim runway is two hours");

  openLock(node, clockNow() + runway + 30);
  check(bob->claimDeadlineError(params).empty(), "a lock beyond the claim runway may be claimed");
  openLock(node, clockNow() + runway - 30);
  check(bob->claimDeadlineError(params).find("claim runway") != std::string::npos,
        "inside the runway t is not published");

  openLock(node, clockNow() + 4 * 3600);
  SwapParams otherPoint = params;
  otherPoint.secpPubHex = std::string("03") + std::string(ScriptedEvm::GENERATOR_POINT_HEX).substr(2);
  check(!bob->claimDeadlineError(otherPoint).empty(), "a lock for another point is not claimed");

  SwapParams hashLock = params;
  hashLock.lockType = SwapLockType::PTLC_HTLC_BRIDGE;
  check(bob->claimDeadlineError(hashLock).find("point locks only") != std::string::npos,
        "a hash lock swap is not claimed");
  check(!bob->lock(hashLock).success && !bob->verifyLock(hashLock).success && !bob->claim(hashLock).success &&
            !bob->refund(hashLock).success,
        "no EVM call accepts a hash lock swap");
}

static void testFinality() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  const SwapParams params = lockedSwap();
  openLock(node, clockNow() + 4 * 3600);
  check(client->readinessError().empty(), "a node with a recent finalized block is ready (" +
                                              client->readinessError() + ")");

  node.set([](Chain& chain) { chain.finalizedTime = chain.latestTime - EVM_FINALITY_ALLOWANCE_SECONDS - 60; });
  check(client->readinessError().find("minutes old") != std::string::npos, "a lagging finalized block stops new swaps");
  node.set([](Chain& chain) { chain.hasFinalized = false; });
  check(client->readinessError().find("finalized") != std::string::npos, "a node without finalized is not ready");
  check(!client->claimDeadlineError(params).empty(), "without finalized t is not published");
  check(!client->hasConfirmedClaim(params), "without finalized no claim is final");
  check(client->lockRefunded(params) == LockRefund::NOT_REFUNDED, "without finalized an open lock can still be refunded");

  openLock(node, clockNow() + 4 * 3600);
  node.set([](Chain& chain) { chain.finalized.present = false; });
  check(!client->claimDeadlineError(params).empty(), "a lock that exists only at latest does not release t");

  openLock(node, clockNow() + 4 * 3600);
  node.set([](Chain& chain) { chain.latest.refunded = true; });
  check(!client->claimDeadlineError(params).empty(), "a lock final but gone at latest does not release t");
  check(client->lockRefunded(params) == LockRefund::UNKNOWN, "a refund is not final before the finalized block has it");
  node.set([](Chain& chain) { chain.finalized.refunded = true; });
  check(client->lockRefunded(params) == LockRefund::REFUNDED, "a final refund is reported");

  openLock(node, clockNow() + 4 * 3600);
  node.set([](Chain& chain) { chain.latest.claimed = true; });
  check(!client->tryExtractClaimedSecret(params).empty(), "t is read from the latest block");
  check(!client->hasConfirmedClaim(params), "a claim only at latest is not final");
  node.set([](Chain& chain) { chain.finalized.claimed = true; });
  check(client->hasConfirmedClaim(params), "a claim at finalized is final");

  node.set([](Chain& chain) { chain.silent = true; });
  check(client->lockRefunded(params) == LockRefund::UNKNOWN, "a node that does not answer gives no verdict");
}

int main() {
  testClaimRunway();
  testFinality();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
