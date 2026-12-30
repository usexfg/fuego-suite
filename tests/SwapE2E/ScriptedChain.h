#pragma once

#include <cstdio>
#include <cstring>
#include <functional>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "Common/StringTools.h"
#include "SwapDaemon/IChainClient.h"
#include "SwapDaemon/SwapTypes.h"

namespace {

using namespace XfgSwap;

const uint64_t kCounterHeight = 1000;
// The scripted ETH clock counts seconds, so kCounterHeight is its start time.
const uint64_t kCounterLock = 30000;
const AtomicAmount kCounterAmount = 500000000;

struct ScriptedChain {
  struct Lock {
    AtomicAmount amount;
    Crypto::Hash hashLock;
    std::string point = "-";
    uint64_t timeout = 0;
    bool claimed = false;
    bool refunded = false;
    Crypto::SecretKey secret;
  };
  std::mutex mutex;
  std::map<std::string, Lock> locks;
  uint32_t lockCalls = 0;
  uint32_t claimCalls = 0;
  uint64_t height = kCounterHeight;
  bool loseLockAnswer = false;
  std::function<void(const std::string& swapId)> afterLock;
  bool unreadable = false;
  bool holdClaims = false;
  uint32_t refundCalls = 0;
  uint32_t refundsToFail = 0;
  std::vector<std::string> refundSlotsGiven;
  uint32_t refundAnswersToLose = 0;
  std::function<void()> afterSlotSaved;
  uint32_t refundsToDrop = 0;
  bool claimReverted = false;
  bool noPointLock = false;
  bool claimsNotFinal = false;        // claimed at latest, not yet at finalized
  bool refundReceiptAlone = false;    // a deep receipt for a lock that is still open
  bool refundReverted = false;
  uint32_t publicClaimCalls = 0;
  uint32_t refundsNotToSend = 0;
  std::string file;

  void load() {
    std::ifstream stored(file);
    if (!stored.is_open()) return;
    locks.clear();
    std::string name, amount, hash, secret;
    stored >> lockCalls >> claimCalls;
    Lock lock;
    while (stored >> name >> amount >> lock.point >> lock.timeout >> lock.claimed >> lock.refunded >> hash >> secret) {
      parseAtomicAmount(amount, lock.amount);
      Common::podFromHex(hash, lock.hashLock);
      Common::podFromHex(secret, lock.secret);
      locks[name] = lock;
    }
  }

  void store() const {
    {
      std::ofstream out(file + ".tmp", std::ios::trunc);
      out << lockCalls << ' ' << claimCalls << '\n';
      for (const auto& entry : locks) {
        out << entry.first << ' ' << atomicAmountToString(entry.second.amount) << ' ' << entry.second.point << ' '
            << entry.second.timeout << ' '
            << entry.second.claimed << ' ' << entry.second.refunded << ' ' << Common::podToHex(entry.second.hashLock)
            << ' ' << Common::podToHex(entry.second.secret) << '\n';
      }
    }
    std::rename((file + ".tmp").c_str(), file.c_str());
  }
};

class ChainAccess {
public:
  explicit ChainAccess(ScriptedChain& chain) : m_chain(chain), m_guard(chain.mutex) {
    if (m_chain.file.empty()) return;
    m_lock = ::open((m_chain.file + ".lock").c_str(), O_CREAT | O_RDWR, 0600);
    ::flock(m_lock, LOCK_EX);
    m_chain.load();
  }
  ~ChainAccess() {
    if (m_chain.file.empty()) return;
    m_chain.store();
    ::close(m_lock);
  }

private:
  ScriptedChain& m_chain;
  std::lock_guard<std::mutex> m_guard;
  int m_lock = -1;
};

class ScriptedClient : public IChainClient {
public:
  explicit ScriptedClient(ScriptedChain& chain) : m_chain(chain) {}

  static std::string reference(const SwapParams& params) { return "lock" + params.swapId; }

  std::string chainName() const override { return "scripted"; }
  PointLockSupport pointLockSupport() const override {
    return m_chain.noPointLock ? PointLockSupport::NONE : PointLockSupport::AVAILABLE;
  }
  ChainClientResult lock(const SwapParams& params) override {
    if (params.saveLockSlot && !params.saveLockSlot("3 0x00000000000000000000000000000000000000bb"))
      return ChainClientResult::notSent("the slot was not saved");
    ChainAccess access(m_chain);
    ++m_chain.lockCalls;
    ScriptedChain::Lock lock;
    lock.amount = params.ctrAmount;
    lock.hashLock = params.hashLock;
    if (!params.secpPubHex.empty()) lock.point = params.secpPubHex;
    lock.timeout = params.ctrDeadline;
    m_chain.locks[reference(params)] = lock;
    if (m_chain.afterLock) m_chain.afterLock(params.swapId);
    if (m_chain.loseLockAnswer) return ChainClientResult::fail("the answer was lost");
    return ChainClientResult::ok(reference(params));
  }
  ChainClientResult verifyLock(const SwapParams& params) override {
    ChainAccess access(m_chain);
    const auto found = m_chain.locks.find(reference(params));
    if (found == m_chain.locks.end() || found->second.amount < params.ctrAmount ||
        !sameCondition(found->second, params))
      return ChainClientResult::fail("no matching lock");
    return ChainClientResult::ok(reference(params));
  }
  LockSearch findLock(const SwapParams& params, ChainClientResult& lock) override {
    ChainAccess access(m_chain);
    if (m_chain.unreadable) return LockSearch::UNKNOWN;
    if (!m_chain.locks.count(reference(params))) return LockSearch::ABSENT;
    lock = ChainClientResult::ok(reference(params));
    return LockSearch::FOUND;
  }
  ChainClientResult matchOwnLock(const SwapParams& params) override {
    ChainAccess access(m_chain);
    const auto found = m_chain.locks.find(params.ctrLockTxId);
    if (m_chain.unreadable || params.ctrLockTxId != reference(params) || found == m_chain.locks.end() ||
        found->second.amount != params.ctrAmount || found->second.timeout != params.ctrDeadline ||
        !sameCondition(found->second, params))
      return ChainClientResult::fail("no matching lock");
    return ChainClientResult::ok(params.ctrLockTxId);
  }
  ChainClientResult claim(const SwapParams& params) override {
    ChainAccess access(m_chain);
    ++m_chain.claimCalls;
    if (params.claimSecretIsPublic) ++m_chain.publicClaimCalls;
    ScriptedChain::Lock& lock = m_chain.locks.at(reference(params));
    if (lock.refunded) return ChainClientResult::fail("refunded");
    // As the EVM client does: the slot is kept before anything is sent.
    if (params.saveClaimSlot && !params.saveClaimSlot("slot")) return ChainClientResult::notSent("slot not saved");
    lock.secret = params.adaptorSecret;
    lock.claimed = !m_chain.holdClaims;
    return ChainClientResult::ok("claim" + params.swapId);
  }
  ChainClientResult refund(const SwapParams& params) override {
    ChainAccess access(m_chain);
    ScriptedChain::Lock& lock = m_chain.locks.at(reference(params));
    ++m_chain.refundCalls;
    m_chain.refundSlotsGiven.push_back(params.ctrRefundSlot);
    const auto sent = [this](ChainClientResult result) {
      result.chainState = "slot " + std::to_string(m_chain.refundCalls);
      return result;
    };
    if (lock.claimed) return ChainClientResult::fail("claimed");
    if (lock.refunded) return ChainClientResult::fail("already refunded");
    if (params.saveRefundSlot && params.saveRefundSlot("slot " + std::to_string(m_chain.refundCalls)) &&
        m_chain.afterSlotSaved)
      m_chain.afterSlotSaved();
    if (m_chain.refundsNotToSend) {
      --m_chain.refundsNotToSend;
      return ChainClientResult::notSent("nothing was sent");
    }
    if (m_chain.refundsToFail) {
      --m_chain.refundsToFail;
      return sent(ChainClientResult::fail("the node went away"));
    }
    if (m_chain.refundsToDrop) {
      --m_chain.refundsToDrop;
      return sent(ChainClientResult::ok("refund" + params.swapId));
    }
    lock.refunded = true;
    if (m_chain.refundAnswersToLose) {
      --m_chain.refundAnswersToLose;
      return sent(ChainClientResult::fail("the answer was lost"));
    }
    return sent(ChainClientResult::ok("refund" + params.swapId));
  }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::ok("");
  }
  std::string tryExtractClaimedSecret(const SwapParams& params) override {
    ChainAccess access(m_chain);
    const auto found = m_chain.locks.find(reference(params));
    if (found == m_chain.locks.end() || !found->second.claimed) return "";
    return Common::podToHex(found->second.secret);
  }
  ChainClientResult getTransactionDetails(const std::string& txId, ChainClientResult& result) override {
    result = ChainClientResult::ok(txId);
    result.confirmed = true;
    result.confirmations = 100;
    if (txId.rfind("refund", 0) == 0) {
      ChainAccess access(m_chain);
      const auto found = m_chain.locks.find("lock" + txId.substr(6));
      if (!m_chain.refundReceiptAlone && (found == m_chain.locks.end() || !found->second.refunded)) {
        result.confirmed = false;
        result.confirmations = 0;
      }
    }
    if (txId.rfind("claim", 0) == 0) {
      ChainAccess access(m_chain);
      const auto found = m_chain.locks.find("lock" + txId.substr(5));
      if (found == m_chain.locks.end() || !found->second.claimed) {
        result.confirmed = false;
        result.confirmations = 0;
      }
    }
    return result;
  }
  bool transactionReverted(const std::string& txId) override {
    ChainAccess access(m_chain);
    return txId.rfind("claim", 0) == 0 ? m_chain.claimReverted
                                        : txId.rfind("refund", 0) == 0 && m_chain.refundReverted;
  }
  bool hasConfirmedClaim(const SwapParams& params) override {
    return !m_chain.claimsNotFinal && !tryExtractClaimedSecret(params).empty();
  }
  LockRefund lockRefunded(const SwapParams& params) override {
    ChainAccess access(m_chain);
    const auto found = m_chain.locks.find(reference(params));
    if (m_chain.unreadable || found == m_chain.locks.end()) return LockRefund::UNKNOWN;
    return found->second.refunded ? LockRefund::REFUNDED : LockRefund::NOT_REFUNDED;
  }
  bool getCurrentHeight(uint64_t& height) override {
    height = m_chain.height;
    return true;
  }

private:
  // A point lock is matched by its point, a hash lock by its hash.
  static bool sameCondition(const ScriptedChain::Lock& lock, const SwapParams& params) {
    if (params.lockType == SwapLockType::PTLC) return !params.secpPubHex.empty() && lock.point == params.secpPubHex;
    return std::memcmp(&lock.hashLock, &params.hashLock, sizeof(Crypto::Hash)) == 0;
  }

  ScriptedChain& m_chain;
};

}  // namespace
