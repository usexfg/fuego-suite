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

// EVM claim deadline: Bob does not publish t when the on-chain lock no longer
// leaves the claim runway before its timeout, against a scripted JSON-RPC node.

#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "SwapDaemon/Ethereum/EthChainClient.h"
#include "SwapDaemon/Ethereum/EthRpcClient.h"
#include "ScriptedPointTimelock.h"
#include "SwapDaemon/SwapTimelock.h"
#include <HTTP/httplib.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", label.c_str());
  }
}

using ScriptedEvm::addressWord;
using ScriptedEvm::word;

static const char* const REGISTRY = CANONICAL_PTLC_REGISTRY_ADDRESS;
static const char* const RECIPIENT = "0x00000000000000000000000000000000000000aa";
static const uint64_t AMOUNT = 1000000;

// A node whose PointTimelock lock times out at `deadline`.
class ScriptedEvmNode {
public:
  ScriptedEvmNode() {
    m_server.Post("/", [this](const httplib::Request& request, httplib::Response& response) {
      const Common::JsonValue call = Common::JsonValue::fromString(request.body);
      const std::string method = call("method").getString();
      std::string result = "null";
      if (method == "eth_blockNumber") result = "\"0xf4240\"";
      if (method == "eth_getBlockByNumber")
        result = "{\"number\":\"0xf4240\",\"timestamp\":\"0x" + hexOf(now.load()) + "\"}";
      if (method == "eth_getCode") result = "\"" + ScriptedEvm::pinnedRuntimeCode() + "\"";
      if (method == "eth_call") {
        const Common::JsonValue& params = call("params");
        if (params.size() > 1) {
          std::lock_guard<std::mutex> guard(m_tagMutex);
          m_lastTag = params[1].getString();
        }
        if (!silent.load()) result = "\"0x" + contract() + "\"";
      }
      response.set_content("{\"jsonrpc\":\"2.0\",\"id\":" + call("id").toString() + ",\"result\":" + result + "}",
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

  std::atomic<uint64_t> now{1800000000};
  std::atomic<uint64_t> deadline{0};
  std::atomic<bool> claimed{false};
  std::atomic<bool> refunded{false};
  std::atomic<bool> silent{false};
  std::string lastBlockTag() {
    std::lock_guard<std::mutex> guard(m_tagMutex);
    return m_lastTag;
  }

private:
  static std::string hexOf(uint64_t value) {
    std::ostringstream out;
    out << std::hex << value;
    return out.str();
  }
  std::string contract() const {
    return addressWord("0x00000000000000000000000000000000000000bb") + addressWord(RECIPIENT) + word(AMOUNT) +
           addressWord(ScriptedEvm::GENERATOR_ADDRESS) + word(deadline.load()) + word(claimed.load() ? 1 : 0) +
           word(refunded.load() ? 1 : 0) + std::string(64, '0');
  }

  httplib::Server m_server;
  std::thread m_thread;
  int m_port = 0;
  std::mutex m_tagMutex;
  std::string m_lastTag;
};

int main() {
  Crypto::SecretKey secret;
  std::memset(&secret, 0x5a, sizeof(secret));
  ScriptedEvmNode node;
  auto rpc = std::make_unique<EthRpcClient>(node.url(), 0);
  rpc->setPtlcRegistry(REGISTRY);
  EthChainClient bob(std::move(rpc), RECIPIENT, "ETH");

  SwapParams params{};
  params.pair = SwapPair::ETH;
  params.ctrLockTxId = std::string(64, 'c');
  params.ctrAmount = AtomicAmount(std::to_string(AMOUNT));
  params.ctrAddress = RECIPIENT;
  params.adaptorSecret = secret;
  ScriptedEvm::usePointLock(params);

  const uint64_t runway = claimRunwayTicks(SwapPair::ETH);
  node.deadline = node.now + runway;
  check(bob.claimDeadlineError(params).empty(), "a lock with exactly the claim runway left may be claimed");
  node.now = node.now + 1;
  const std::string late = bob.claimDeadlineError(params);
  check(late.find("claim runway") != std::string::npos, "one second inside the runway, t is not published (" + late + ")");
  node.deadline = node.now + runway + 100;
  node.claimed = true;
  check(!bob.claimDeadlineError(params).empty(), "a lock that is no longer open is not claimed");
  node.claimed = false;
  params.secpPubHex = std::string("03") + std::string(ScriptedEvm::GENERATOR_POINT_HEX).substr(2);
  check(!bob.claimDeadlineError(params).empty(), "a lock for another point is not claimed");
  ScriptedEvm::usePointLock(params);

  params.lockType = SwapLockType::PTLC_HTLC_BRIDGE;
  check(bob.claimDeadlineError(params).find("point locks only") != std::string::npos, "a hash lock swap is not claimed");
  check(!bob.lock(params).success && !bob.verifyLock(params).success && !bob.claim(params).success &&
            !bob.refund(params).success,
        "no EVM call accepts a hash lock swap");
  ScriptedEvm::usePointLock(params);

  check(bob.lockRefunded(params) == LockRefund::NOT_REFUNDED, "an open lock is not refunded");
  std::ostringstream deep;
  deep << "0x" << std::hex << (1000000 - 6 + 1);
  check(node.lastBlockTag() == deep.str(), "the registry is read at the required depth (" + node.lastBlockTag() + ")");
  node.refunded = true;
  check(bob.lockRefunded(params) == LockRefund::REFUNDED, "a refunded lock is reported");
  node.silent = true;
  check(bob.lockRefunded(params) == LockRefund::UNKNOWN, "a node that does not answer gives no verdict");

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
