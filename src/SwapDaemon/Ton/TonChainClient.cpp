// Copyright (c) 2017-2026 Fuego Developers

#include "TonChainClient.h"
#include "Common/StringTools.h"
#include "../SwapHashLock.h"
#include "../SwapTimelock.h"
#include <ctime>
#include <limits>

namespace XfgSwap {

namespace {
bool isZeroSecret(const Crypto::SecretKey& s) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
  for (size_t i = 0; i < sizeof(Crypto::SecretKey); ++i) if (p[i]) return false;
  return true;
}
// TON HTLC uses SHA-256(preimage) — same as UTXO family.
std::string tonHashLockHex(const Crypto::SecretKey& t) {
  return bchHashLockHex(t);
}
} // namespace

TonChainClient::TonChainClient(std::unique_ptr<TonRpcClient> rpc,
                               const std::string& walletKeyHex)
  : m_rpc(std::move(rpc)), m_walletKeyHex(walletKeyHex) {}

ChainClientResult TonChainClient::lock(const SwapParams& params) {
  if (!m_rpc) return ChainClientResult::fail("TON lock: no RPC");

  std::string hashHex;
  if (!isZeroSecret(params.adaptorSecret)) {
    hashHex = tonHashLockHex(params.adaptorSecret);
  } else {
    bool nz = false;
    for (size_t i = 0; i < sizeof(params.hashLock); ++i)
      if (reinterpret_cast<const uint8_t*>(&params.hashLock)[i]) { nz = true; break; }
    if (!nz) return ChainClientResult::fail("TON lock: need adaptorSecret or hashLock");
    hashHex = Common::podToHex(params.hashLock);
  }

  uint64_t tipSeqno = 0;
  if (!m_rpc->getMasterchainSeqno(tipSeqno))
    return ChainClientResult::fail("TON lock: masterchain height unavailable");
  uint64_t timeoutUnix = 0;
  if (!timeoutUnixFor(params.ctrTimeoutBlock, tipSeqno, static_cast<uint64_t>(std::time(nullptr)), timeoutUnix))
    return ChainClientResult::fail("TON lock: timeout block " + std::to_string(params.ctrTimeoutBlock) +
                                   " is not ahead of block " + std::to_string(tipSeqno));

  std::string lockRef, err;
  bool ok = m_rpc->lockHtlc(m_walletKeyHex, params.ctrAddress, hashHex,
                            timeoutUnix, params.ctrAmount64(), lockRef, err);
  if (!ok) return ChainClientResult::fail(err.empty() ? "TON lock failed" : err);
  return ChainClientResult::ok(lockRef);
}

namespace {
std::string lowerAscii(std::string text) {
  for (char& c : text) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
  return text;
}
} // namespace

bool TonChainClient::timeoutUnixFor(uint64_t timeoutSeqno, uint64_t tipSeqno, uint64_t nowUnix, uint64_t& timeoutUnix) {
  if (timeoutSeqno <= tipSeqno) return false;
  const uint64_t blockMs = maxMsPerBlock(SwapPair::TON);
  const uint64_t blocksAhead = timeoutSeqno - tipSeqno;
  if (blockMs == 0 || blocksAhead > std::numeric_limits<uint64_t>::max() / blockMs) return false;
  const uint64_t secondsAhead = (blocksAhead * blockMs + 999) / 1000;
  if (nowUnix > std::numeric_limits<uint64_t>::max() - secondsAhead) return false;
  timeoutUnix = nowUnix + secondsAhead;
  return true;
}

bool TonChainClient::runwaySeconds(uint64_t requiredConfirmations, uint64_t& seconds) {
  uint64_t windowBlocks = 0;
  if (!minimumCounterpartyWindowBlocks(SwapPair::TON, requiredConfirmations, windowBlocks)) return false;
  const uint64_t blockMs = minMsPerBlock(SwapPair::TON);
  if (blockMs == 0 || windowBlocks > std::numeric_limits<uint64_t>::max() / blockMs) return false;
  seconds = (windowBlocks * blockMs + 999) / 1000;
  return true;
}

ChainClientResult TonChainClient::judgeLock(const TonHtlcState& st, const SwapParams& params, uint64_t nowUnix) {
  if (st.claimed || st.refunded)
    return ChainClientResult::fail("TON verifyLock: already claimed/refunded");
  if (st.amountNano < params.ctrAmount64())
    return ChainClientResult::fail("TON verifyLock: amount too low");

  std::string expectedHash;
  if (!isZeroSecret(params.adaptorSecret))
    expectedHash = tonHashLockHex(params.adaptorSecret);
  else {
    bool nz = false;
    for (size_t i = 0; i < sizeof(params.hashLock); ++i)
      if (reinterpret_cast<const uint8_t*>(&params.hashLock)[i]) { nz = true; break; }
    if (nz) expectedHash = Common::podToHex(params.hashLock);
  }
  if (expectedHash.empty())
    return ChainClientResult::fail("TON verifyLock: no hashLock or adaptorSecret to compare with");
  if (st.hashLockHex.empty())
    return ChainClientResult::fail("TON verifyLock: the contract reported no hashlock");
  if (lowerAscii(st.hashLockHex) != lowerAscii(expectedHash))
    return ChainClientResult::fail("TON verifyLock: hashlock mismatch");

  if (params.ctrTimeoutBlock == 0)
    return ChainClientResult::fail("TON verifyLock: no negotiated timeout to compare with");
  if (st.timeoutUnix == 0)
    return ChainClientResult::fail("TON verifyLock: the contract reported no timeout");

  if (params.ctrAddress.empty())
    return ChainClientResult::fail("TON verifyLock: no negotiated recipient to compare with");
  if (st.recipient.empty())
    return ChainClientResult::fail("TON verifyLock: the contract reported no recipient");
  if (lowerAscii(st.recipient) != lowerAscii(params.ctrAddress))
    return ChainClientResult::fail("TON verifyLock: recipient mismatch");

  uint64_t runwaySec = 0;
  if (!runwaySeconds(params.requiredConfirmations, runwaySec) ||
      nowUnix > std::numeric_limits<uint64_t>::max() - runwaySec || st.timeoutUnix < nowUnix + runwaySec) {
    return ChainClientResult::fail("TON verifyLock: timeout " + std::to_string(st.timeoutUnix) +
                                   " (unix seconds) leaves fewer than " + std::to_string(runwaySec) +
                                   " seconds to claim from " + std::to_string(nowUnix));
  }
  return ChainClientResult::ok(params.ctrLockTxId);
}

ChainClientResult TonChainClient::verifyLock(const SwapParams& params) {
  if (!m_rpc) return ChainClientResult::fail("TON verifyLock: no RPC");
  std::string addr = params.ctrLockTxId.empty() ? m_rpc->htlcAddress() : params.ctrLockTxId;
  if (addr.empty()) return ChainClientResult::fail("TON verifyLock: no HTLC address");

  TonHtlcState st;
  if (!m_rpc->getHtlcState(addr, st))
    return ChainClientResult::fail("TON verifyLock: get_state failed");
  const ChainClientResult verdict = judgeLock(st, params, static_cast<uint64_t>(std::time(nullptr)));
  return verdict.success ? ChainClientResult::ok(addr) : verdict;
}

ChainClientResult TonChainClient::claim(const SwapParams& params) {
  if (!m_rpc) return ChainClientResult::fail("TON claim: no RPC");
  std::string addr = params.ctrLockTxId.empty() ? m_rpc->htlcAddress() : params.ctrLockTxId;
  std::string claimRef, err;
  bool ok = m_rpc->claimHtlc(m_walletKeyHex, addr,
                             Common::podToHex(params.adaptorSecret), claimRef, err);
  if (!ok) return ChainClientResult::fail(err.empty() ? "TON claim failed" : err);
  return ChainClientResult::ok(claimRef);
}

ChainClientResult TonChainClient::refund(const SwapParams& params) {
  if (!m_rpc) return ChainClientResult::fail("TON refund: no RPC");
  std::string addr = params.ctrLockTxId.empty() ? m_rpc->htlcAddress() : params.ctrLockTxId;
  std::string refundRef, err;
  bool ok = m_rpc->refundHtlc(m_walletKeyHex, addr, refundRef, err);
  if (!ok) return ChainClientResult::fail(err.empty() ? "TON refund failed" : err);
  return ChainClientResult::ok(refundRef);
}

ChainClientResult TonChainClient::verifyReserveProof(const std::string&,
                                                     uint64_t,
                                                     const std::string&) {
  return ChainClientResult::fail("TON verifyReserveProof: not implemented");
}

std::string TonChainClient::tryExtractClaimedSecret(const SwapParams& params) {
  if (!m_rpc) return {};
  std::string addr = params.ctrLockTxId.empty() ? m_rpc->htlcAddress() : params.ctrLockTxId;
  if (addr.empty()) return {};
  TonHtlcState st;
  if (!m_rpc->getHtlcState(addr, st)) return {};
  if (!st.claimed) return {};
  if (st.preimageHex.size() != 64) return {};
  bool any = false;
  for (char c : st.preimageHex) if (c != '0') { any = true; break; }
  if (!any) return {};
  return st.preimageHex;
}

bool TonChainClient::getCurrentHeight(uint64_t& height) {
  if (!m_rpc) return false;
  return m_rpc->getMasterchainSeqno(height);
}

} // namespace XfgSwap
