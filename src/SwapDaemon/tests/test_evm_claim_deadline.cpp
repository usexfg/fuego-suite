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
#include "SwapDaemon/Ethereum/ContractAbi.h"
#include "SwapDaemon/Ethereum/EthChainClient.h"
#include "SwapDaemon/Ethereum/EthRpcClient.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapTimelock.h"
#include "crypto/secp_adaptor.h"
#include <HTTP/httplib.h>

#include <cstdio>
#include <cstring>
#include <cctype>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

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
  std::string sendError;  // empty: the node takes the transaction
  unsigned sends = 0;
  bool estimateFails = false;
  uint64_t estimate = 80000;
  uint64_t sentGasLimit = 0;
  std::string receiptStatus;  // empty: not mined
  uint64_t latestNonce = 7;
  uint64_t pendingNonce = 7;
  bool inPool = false;  // the node knows any hash it is asked for
  uint64_t sentNonce = 0;
  uint64_t sentFee = 0;
  uint64_t tip = 1000000000;
  uint64_t balance = 1000000000000000000ULL;
  unsigned estimates = 0;
  unsigned slowEstimates = 0;          // this many estimates take half a second
  std::vector<std::string> sentRaw;    // accepted or not, in order
  LockView latest;
  LockView finalized;
  std::string lockId;                  // empty: the registry answers any id
  uint64_t finalizedNonce = 7;
  std::string finalizedHash;           // empty: blocks come without one
  bool takesHashes = true;
  bool behind = false;                 // does not have the finalized block it is asked about
  std::vector<std::string> readsAt;    // the block of every state read
};

class ScriptedEvmNode {
public:
  ScriptedEvmNode() {
    m_server.Post("/", [this](const httplib::Request& request, httplib::Response& response) {
      const Common::JsonValue call = Common::JsonValue::fromString(request.body);
      std::unique_lock<std::mutex> guard(m_mutex);
      const std::string method = call("method").getString();
      if (method == "eth_estimateGas" && chain.slowEstimates > 0) {
        --chain.slowEstimates;
        guard.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        guard.lock();
      }
      std::string error = "no answer";
      if (method == "eth_estimateGas") ++chain.estimates;
      if (method == "eth_sendRawTransaction") {
        ++chain.sends;
        const std::string raw = call("params")[0].getString();
        chain.sentRaw.push_back(raw);
        chain.sentNonce = fieldOf(raw, 1);
        chain.sentFee = fieldOf(raw, 3);
        chain.sentGasLimit = fieldOf(raw, 4);
        if (!chain.sendError.empty()) error = chain.sendError;
      }
      const std::string result = chain.silent ? "" : answer(method, call("params"));
      response.set_content("{\"jsonrpc\":\"2.0\",\"id\":" + call("id").toString() +
                               (result.empty() ? ",\"error\":{\"code\":-1,\"message\":\"" + error + "\"}}"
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

  unsigned sends() {
    std::lock_guard<std::mutex> guard(m_mutex);
    return chain.sends;
  }

  uint64_t sentGasLimit() {
    std::lock_guard<std::mutex> guard(m_mutex);
    return chain.sentGasLimit;
  }

  Chain seen() {
    std::lock_guard<std::mutex> guard(m_mutex);
    return chain;
  }

  void set(const std::function<void(Chain&)>& change) {
    std::lock_guard<std::mutex> guard(m_mutex);
    change(chain);
  }

private:
  // A field of a type-2 transaction: chain, nonce, tip, fee, gas limit.
  static uint64_t fieldOf(const std::string& hex, int index) {
    const auto byteAt = [&hex](size_t index) {
      return static_cast<uint8_t>(std::stoul(hex.substr(4 + 2 * index, 2), nullptr, 16));
    };
    size_t at = byteAt(0) >= 0xf8 ? 1 + byteAt(0) - 0xf7 : 1;
    uint64_t field = 0;
    for (int i = 0; i <= index; ++i) {
      const uint8_t head = byteAt(at++);
      if (head < 0x80) {
        field = head;
        continue;
      }
      field = 0;
      for (int j = 0; j < head - 0x80; ++j) field = field << 8 | byteAt(at++);
    }
    return field;
  }
  static std::string quantity(uint64_t value) {
    std::ostringstream out;
    out << "\"0x" << std::hex << value << "\"";
    return out.str();
  }
  std::string block(uint64_t timestamp) const {
    return "{\"number\":" + quantity(BLOCK) + ",\"timestamp\":" + quantity(timestamp) +
           (chain.finalizedHash.empty() ? "" : ",\"hash\":\"" + chain.finalizedHash + "\"") +
           ",\"baseFeePerGas\":\"0x3b9aca00\"}";
  }
  // Whether `at` names the finalized block and this node has it.
  bool hasBlock(const Common::JsonValue& at) const {
    if (chain.behind) return false;
    if (at.isObject()) return chain.takesHashes && at("blockHash").getString() == chain.finalizedHash;
    return "\"" + at.getString() + "\"" == quantity(BLOCK);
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
      const std::string data = params[0]("data").getString();
      const bool known = chain.lockId.empty() || data.substr(data.size() - 64) == chain.lockId;
      const LockView none{false};
      const std::string tag = params[1].isString() ? params[1].getString() : std::string();
      chain.readsAt.push_back(params[1].isString() ? tag : params[1]("blockHash").getString());
      if (tag == "latest") return contract(known ? chain.latest : none);
      if (tag == "finalized" || hasBlock(params[1]))
        return chain.hasFinalized ? contract(known ? chain.finalized : none) : std::string();
      return "";
    }
    if (method == "eth_maxPriorityFeePerGas") return quantity(chain.tip);
    if (method == "eth_estimateGas") return chain.estimateFails ? std::string() : quantity(chain.estimate);
    if (method == "eth_getBalance") return quantity(chain.balance);
    if (method == "eth_getTransactionCount") {
      if (params[1].isString() && params[1].getString() == "latest") return quantity(chain.latestNonce);
      if (params[1].isString() && params[1].getString() == "pending") return quantity(chain.pendingNonce);
      return hasBlock(params[1]) ? quantity(chain.finalizedNonce) : std::string();
    }
    if (method == "eth_getTransactionByHash") return chain.inPool ? "{}" : "null";
    if (method == "eth_sendRawTransaction")
      return chain.sendError.empty() ? "\"0x" + std::string(64, 'f') + "\"" : std::string();
    if (method == "eth_getTransactionReceipt") {
      if (chain.receiptStatus.empty()) return "null";
      return "{\"transactionHash\":\"0x" + std::string(64, 'f') + "\",\"gasUsed\":\"0x5208\",\"blockNumber\":" +
             quantity(BLOCK) + ",\"status\":\"" + chain.receiptStatus + "\"}";
    }
    return "";
  }

  httplib::Server m_server;
  std::thread m_thread;
  std::mutex m_mutex;
  int m_port = 0;
  mutable Chain chain;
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

static void testClockTrust() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  SwapParams params = lockedSwap();
  uint64_t now = 0;
  uint64_t refundNow = 0;

  for (const int64_t skew : {-660, 660}) {
    openLock(node, clockNow() + 6 * 3600);
    node.set([skew](Chain& chain) {
      chain.latestTime += skew;
      chain.finalizedTime = chain.latestTime - 900;
    });
    const std::string label = std::to_string(skew) + " s off: ";
    params.ctrDeadline = clockNow() + 6 * 3600;
    check(!client->getDeadlineClockNow(now), label + "the clock is not trusted");
    check(client->readinessError().find("differ") != std::string::npos, label + "no new swap");
    check(!client->verifyLock(params).success, label + "no lock is accepted");
    const ChainClientResult locked = client->lock(params);
    const ChainClientResult claimed = client->claim(params);
    check(!locked.success && locked.nothingSent && !claimed.success && claimed.nothingSent && node.sends() == 0,
          label + "nothing is locked or claimed");
    check(client->getRefundClockNow(refundNow), label + "a refund still reads the block time");
  }

  openLock(node, clockNow() + 6 * 3600);
  node.set([](Chain& chain) {
    chain.latestTime += 500;
    chain.finalizedTime = chain.latestTime - 900;
  });
  check(client->getDeadlineClockNow(now) && now >= clockNow() + 490, "a block time ahead within tolerance counts");
  openLock(node, clockNow() + 6 * 3600);
  node.set([](Chain& chain) { chain.latestTime -= 500; });
  check(client->getDeadlineClockNow(now) && now >= clockNow() - 5, "a block time behind gives way to the local clock");
  check(client->getRefundClockNow(refundNow) && refundNow <= clockNow() - 490, "a refund goes by the block time");

  const uint64_t deadline = clockNow() - 600;
  openLock(node, deadline);
  node.set([deadline](Chain& chain) { chain.latestTime = deadline - 3600; });
  check(!client->claimDeadlineError(params).empty(), "a halted chain gets no claim");
  check(client->getRefundClockNow(refundNow) && refundNow < deadline, "and no refund before its time passes");
  node.set([deadline](Chain& chain) { chain.latestTime = deadline + 600; });
  check(client->getRefundClockNow(refundNow) && refundNow >= deadline, "once resumed past the deadline it refunds");
  check(!client->claimDeadlineError(params).empty(), "and is not claimed");

  node.set([](Chain& chain) { chain.latestTime = 12; });
  check(!client->getRefundClockNow(refundNow), "a block time that is no unix time is refused");
  node.set([](Chain& chain) { chain.latestTime = 1800000000000ULL; });
  check(!client->getRefundClockNow(refundNow), "a block time in milliseconds is refused");
}

static void testSending() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  SwapParams params = lockedSwap();
  openLock(node, clockNow() + 4 * 3600);
  check(client->claim(params).success && node.sends() == 1, "a claim goes out");

  node.set([](Chain& chain) { chain.estimateFails = true; });
  ChainClientResult result = client->claim(params);
  check(!result.success && result.nothingSent, "a claim that cannot be estimated was not sent");
  node.set([](Chain& chain) {
    chain.estimateFails = false;
    chain.sendError = "insufficient funds for gas * price + value";
  });
  result = client->claim(params);
  check(!result.success && result.nothingSent, "a claim the node refuses was not sent");
  node.set([](Chain& chain) { chain.inPool = true; });
  result = client->claim(params);
  check(!result.success && !result.nothingSent, "unless the node holds the transaction after all");
  node.set([](Chain& chain) { chain.inPool = false; });
  node.set([](Chain& chain) { chain.sendError = "request timed out"; });
  result = client->claim(params);
  check(!result.success && !result.nothingSent, "any other failed send may have been sent");

  std::string slot;
  params.saveRefundSlot = [&slot](const std::string& next) {
    slot = next;
    return true;
  };
  node.set([](Chain& chain) { chain.sendError = "transaction underpriced"; });
  result = client->refund(params);
  check(!result.success && result.nothingSent && slot.empty(), "a refused refund leaves no fee to outbid");
  node.set([](Chain& chain) { chain.sendError.clear(); });
  check(client->refund(params).success, "and goes out unchanged when the node takes it");

  openLock(node, clockNow() + 1800);
  const unsigned sent = node.sends();
  result = client->claim(params);
  check(!result.success && result.nothingSent && node.sends() == sent, "no first claim inside the runway");
  params.claimSecretIsPublic = true;
  check(client->claim(params).success, "a claim with a public t goes out inside the runway");
  openLock(node, clockNow() - 1);
  result = client->claim(params);
  check(!result.success && result.nothingSent, "but never past the deadline");

  const std::string txId = "0x" + std::string(64, 'f');
  check(!client->transactionReverted(txId), "a transaction not yet mined has not reverted");
  node.set([](Chain& chain) { chain.receiptStatus = "0x1"; });
  check(!client->transactionReverted(txId), "a successful one has not reverted");
  node.set([](Chain& chain) { chain.receiptStatus = "0x0"; });
  check(client->transactionReverted(txId), "status 0 is a revert");
  check(!client->hasConfirmedClaim(params), "and records no claim");
}

static void testClaimResend() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  SwapParams params = lockedSwap();
  openLock(node, clockNow() + 4 * 3600);
  std::string slot;
  unsigned sentWhenSaved = 99;
  params.saveClaimSlot = [&](const std::string& next) {
    if (slot.empty()) sentWhenSaved = node.sends();
    slot = next;
    params.ctrClaimSlot = next;
    return true;
  };
  const auto kept = [&params](const ChainClientResult& result) {
    params.ctrClaimSlot = result.chainState;
    return result;
  };
  check(kept(client->claim(params)).success && sentWhenSaved == 0 && !slot.empty(), "the claim's slot is saved first");
  const Chain first = node.seen();

  node.set([](Chain& chain) { chain.inPool = true; });
  check(kept(client->bumpClaim(params)).success, "a pending claim is sent again");
  Chain next = node.seen();
  check(next.sends == 2 && next.sentNonce == first.sentNonce && next.sentFee > first.sentFee,
        "in its place, at a higher fee");

  node.set([](Chain& chain) {
    chain.inPool = false;
    chain.pendingNonce = chain.latestNonce = 9;
  });
  check(kept(client->bumpClaim(params)).success, "a claim that is gone is sent again");
  next = node.seen();
  check(next.sends == 3 && next.sentNonce == 9, "as a new transaction");

  node.set([](Chain& chain) {
    chain.inPool = true;
    chain.tip = 249000000000ULL;
    chain.latestNonce = chain.pendingNonce = 7;
  });
  slot.clear();
  params.ctrClaimSlot.clear();
  node.set([](Chain& chain) { chain.inPool = false; });
  kept(client->claim(params));
  node.set([](Chain& chain) { chain.inPool = true; });
  ChainClientResult result;
  unsigned raises = 0;
  while (raises < 40 && (result = kept(client->bumpClaim(params))).success) ++raises;
  check(raises < 40 && result.error.find("ceiling") != std::string::npos, "at the fee ceiling the claim is kept");
  check(!params.ctrClaimSlot.empty(), "with its slot");

  openLock(node, clockNow() - 1);
  const unsigned sent = node.sends();
  check(!client->bumpClaim(params).success && node.sends() == sent, "nothing is sent past the deadline");
}

static void testQueuedTransactions() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  SwapParams params = lockedSwap();
  openLock(node, clockNow() + 4 * 3600);
  node.set([](Chain& chain) { chain.pendingNonce = 9; });
  const ChainClientResult queued = client->claim(params);
  check(!queued.success && queued.nothingSent && node.sends() == 0, "a new t is not sent behind waiting transactions");
  check(queued.error.find("2 older transactions") != std::string::npos, "which are counted: " + queued.error);
  SwapParams published = params;
  published.claimSecretIsPublic = true;
  check(client->claim(published).success && node.sends() == 1, "a public t is sent all the same");

  openLock(node, clockNow() + 4 * 3600);
  node.set([](Chain& chain) { chain.slowEstimates = 1; });
  std::thread claiming([&] { client->claim(params); });
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  SwapParams other = params;
  client->refund(other);
  claiming.join();
  const Chain seen = node.seen();
  check(seen.sentRaw.size() == 2 && seen.sentRaw[0].find("5a5a5a5a5a5a5a5a") != std::string::npos,
        "no other transaction of this account goes out between the check and the claim");
}

static void testAPublicSecretGoesByTheChainsClock() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  SwapParams params = lockedSwap();
  params.claimSecretIsPublic = true;
  for (const int64_t skew : {-660, 660, -36000}) {
    openLock(node, clockNow() + 36000);
    node.set([skew](Chain& chain) { chain.latestTime += skew; });
    check(client->claim(params).success, "a public t is claimed whatever this computer's clock says");
  }
  openLock(node, clockNow() + 36000);
  node.set([](Chain& chain) { chain.latestTime = chain.latest.deadline; });
  const ChainClientResult late = client->claim(params);
  check(!late.success && late.nothingSent, "but not once the block time reaches the deadline");
}

static void testLostLockAnswer() {
  ScriptedEvmNode node;
  auto alice = clientFor(node);
  SwapParams params = lockedSwap();
  params.ctrDeadline = clockNow() + 36000;
  const std::string signer = "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A";
  Crypto::SecpPubKey secpPub;
  Crypto::hexToSecpPubKey(params.secpPubHex, secpPub);
  const std::string id = EthRpcClient::computePointContractId(
      signer, params.ctrAddress, params.ctrAmount,
      EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size()), params.ctrDeadline);

  openLock(node, params.ctrDeadline);
  node.set([](Chain& chain) { chain.sendError = "request timed out"; });
  const ChainClientResult lost = alice->lock(params);
  check(!lost.success && !lost.nothingSent && lost.txId == id, "a lost lock answer still names the contract id");
  check(lost.error.find(id) != std::string::npos && lost.error.find("transaction 0x") != std::string::npos,
        "and logs it with the transaction hash: " + lost.error);

  ChainClientResult found;
  check(alice->findLock(params, found) == IChainClient::LockSearch::FOUND && found.txId == id, "the lock is found");
  node.set([](Chain& chain) { --chain.latest.deadline; });
  check(alice->findLock(params, found) == IChainClient::LockSearch::UNKNOWN, "an earlier deadline is not this lock");

  // The seller can claim before the buyer's daemon looks again.
  params.ctrLockTxId = id;
  for (const bool refunded : {false, true}) {
    openLock(node, params.ctrDeadline);
    node.set([refunded](Chain& chain) {
      chain.latest.claimed = !refunded;
      chain.latest.refunded = refunded;
    });
    check(alice->findLock(params, found) == IChainClient::LockSearch::FOUND && found.txId == id,
          refunded ? "a refunded lock is still found" : "a claimed lock is still found");
    check(alice->matchOwnLock(params).success, "and taken up");
    check(!alice->verifyLock(params).success, "though it is no lock to claim");
  }
  params.ctrLockTxId.clear();
  openLock(node, params.ctrDeadline);

}

// Without a lock at the latest block, only one finalized block decides.
static void testAnAbsentLockIsShownAtOneBlock() {
  using Search = IChainClient::LockSearch;
  ScriptedEvmNode node;
  auto alice = clientFor(node);
  SwapParams params = lockedSwap();
  params.ctrDeadline = clockNow() + 36000;
  const uint64_t deadline = params.ctrDeadline;
  const std::string signer = "0x19e7e376e7c213b7e7e7e46cc70a5dd086daff2a";
  ChainClientResult found;

  std::string slot;
  unsigned sendsAtSave = 99;
  openLock(node, deadline);
  params.saveLockSlot = [&](const std::string& next) {
    slot = next;
    sendsAtSave = node.sends();
    return false;
  };
  const ChainClientResult held = alice->lock(params);
  check(!held.success && held.nothingSent && node.sends() == 0, "a lock whose slot cannot be saved is not sent");
  params.saveLockSlot = [&](const std::string& next) {
    slot = next;
    sendsAtSave = node.sends();
    return true;
  };
  node.set([](Chain& chain) { chain.sendError = "request timed out"; });
  check(!alice->lock(params).success && sendsAtSave == 0 && node.sends() == 1, "the slot is saved before the send");
  std::string saved = slot;
  for (char& c : saved) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  check(saved == "7 " + signer, "as the nonce and the sender: " + slot);
  Crypto::SecpPubKey secpPub;
  Crypto::hexToSecpPubKey(params.secpPubHex, secpPub);
  const std::string id = EthRpcClient::computePointContractId(
      signer, params.ctrAddress, params.ctrAmount,
      EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size()), params.ctrDeadline);
  params.ctrLockSlot = slot;

  const auto search = [&](const std::function<void(Chain&)>& change) {
    openLock(node, deadline);
    node.set([](Chain& chain) { chain.latest.present = chain.finalized.present = false; });
    node.set(change);
    return alice->findLock(params, found);
  };
  check(search([](Chain&) {}) == Search::UNKNOWN, "a transaction one node dropped may still be mined");
  check(search([](Chain& chain) { chain.latestNonce = chain.pendingNonce = 8; }) == Search::UNKNOWN,
        "a nonce used since the finalized block may still be given back");
  check(search([](Chain& chain) { chain.finalizedNonce = 8; }) == Search::ABSENT,
        "the nonce is used up at the finalized block and there is no lock");
  check(search([](Chain& chain) { chain.finalizedTime = chain.latest.deadline; }) == Search::ABSENT,
        "the finalized block is at the deadline");
  check(search([](Chain& chain) { chain.finalizedTime = chain.latest.deadline - 1; }) == Search::UNKNOWN,
        "a second before it is not");
  check(search([](Chain& chain) {
          chain.finalizedNonce = 8;
          chain.finalized.present = true;
        }) == Search::UNKNOWN,
        "a lock in the finalized block is not absent");
  for (const uint64_t nonce : {7ULL, 8ULL}) {
    check(search([nonce](Chain& chain) {
            chain.behind = true;
            chain.finalizedTime = chain.latest.deadline;
            chain.finalizedNonce = chain.pendingNonce = nonce;
          }) == Search::UNKNOWN,
          "a node without the stamped block shows nothing");
  }

  const std::string hash = "0x" + std::string(64, 'b');
  check(search([&](Chain& chain) {
          chain.finalizedHash = hash;
          chain.finalizedNonce = 8;
        }) == Search::ABSENT &&
            node.seen().readsAt.back() == hash,
        "the reads are by the block's hash");
  check(search([&](Chain& chain) {
          chain.finalizedHash = hash;
          chain.takesHashes = false;
          chain.finalizedNonce = 8;
        }) == Search::ABSENT,
        "or by its number where the node takes no hash");

  // Another key is configured than the one the lock was sent with.
  auto rpc = std::make_unique<EthRpcClient>(node.url(), 0, std::string(63, '0') + "1",
                                            "0x7E5F4552091A69125d5DfCb7b8C2659029395Bdf", 1);
  rpc->setPtlcRegistry(REGISTRY);
  EthChainClient other(std::move(rpc), "0x7E5F4552091A69125d5DfCb7b8C2659029395Bdf", "ETH");
  openLock(node, deadline);
  node.set([&](Chain& chain) { chain.lockId = id; });
  check(other.findLock(params, found) == Search::FOUND && found.txId == id, "the lock is under the saved sender");

  // A record without a saved slot is only ever shown absent by the deadline.
  params.ctrLockSlot.clear();
  check(search([](Chain& chain) { chain.finalizedNonce = 8; }) == Search::UNKNOWN, "no saved nonce");
  check(search([](Chain& chain) { chain.finalizedTime = chain.latest.deadline; }) == Search::ABSENT,
        "but the deadline still shows it");
  check(search([](Chain& chain) { chain.hasFinalized = false; }) == Search::UNKNOWN, "no finalized block, no answer");
}

// eth_estimateGas hands t to the node, so it comes after every check that can
// still keep the claim at home.
static void testAnUnfundedClaimKeepsItsSecret() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  const SwapParams params = lockedSwap();
  openLock(node, clockNow() + 4 * 3600);
  node.set([](Chain& chain) { chain.balance = 0; });
  ChainClientResult result = client->claim(params);
  check(!result.success && result.nothingSent && node.seen().estimates == 0,
        "an empty account hands the node no calldata");
  node.set([](Chain& chain) { chain.balance = 150000 * 1000000000ULL; });
  result = client->claim(params);
  check(!result.success && node.seen().estimates == 0, "nor one short of the gas floor at the highest fee");
}

static void testGas() {
  ScriptedEvmNode node;
  auto client = clientFor(node);
  const SwapParams params = lockedSwap();
  openLock(node, clockNow() + 4 * 3600);
  check(client->claim(params).success && node.sentGasLimit() == 150000, "a claim is never sent with less than 150,000 gas");
  node.set([](Chain& chain) { chain.estimate = 1; });
  check(client->claim(params).success && node.sentGasLimit() == 150000, "whatever the node estimates");
  node.set([](Chain& chain) { chain.estimate = 160000; });
  check(client->claim(params).success && node.sentGasLimit() == 200000, "the gas limit is the estimate plus 25%");
  node.set([](Chain& chain) { chain.estimate = 2400000; });
  check(client->claim(params).success && node.sentGasLimit() == 3000000, "a rollup estimate is accepted");
  node.set([](Chain& chain) { chain.estimate = 4000000; });
  check(client->claim(params).success && node.sentGasLimit() == 5000000, "up to the ceiling");
  const unsigned sent = node.sends();
  node.set([](Chain& chain) { chain.estimate = 4000004; });
  const ChainClientResult absurd = client->claim(params);
  check(!absurd.success && absurd.nothingSent && node.sends() == sent, "an absurd estimate is not signed");
}

int main() {
  testGas();
  testAnUnfundedClaimKeepsItsSecret();
  testClaimRunway();
  testFinality();
  testClockTrust();
  testSending();
  testClaimResend();
  testQueuedTransactions();
  testLostLockAnswer();
  testAnAbsentLockIsShownAtOneBlock();
  testAPublicSecretGoesByTheChainsClock();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
