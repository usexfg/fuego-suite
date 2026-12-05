// Copyright (c) 2017-2026 Fuego Developers
//
// TON IChainClient — SHA-256 HTLC hashlock, toncenter HTTP API.
// Full claim/refund BOC building is staged; verifyLock + extract paths work
// against a pre-deployed contract with readable state.

#pragma once

#include "../IChainClient.h"
#include "TonRpcClient.h"
#include <memory>
#include <string>

namespace XfgSwap {

class TonChainClient : public IChainClient {
public:
  TonChainClient(std::unique_ptr<TonRpcClient> rpc, const std::string& walletKeyHex);

  std::string chainName() const override { return "TON"; }
  ChainClientResult lock(const SwapParams& params) override;
  ChainClientResult verifyLock(const SwapParams& params) override;
  ChainClientResult claim(const SwapParams& params) override;
  ChainClientResult refund(const SwapParams& params) override;
  ChainClientResult verifyReserveProof(const std::string& expectedMessage,
                                       uint64_t minAmount,
                                       const std::string& proof) override;
  std::string tryExtractClaimedSecret(const SwapParams& params) override;
  bool getCurrentHeight(uint64_t& height) override;

  // params.ctrTimeoutBlock is a masterchain seqno like every counterparty timeout the swap
  // negotiates; the contract compares its timeout with now(), unix seconds. This converts the seqno
  // deadline to the unix time the contract needs, at the catalog's slowest TON block interval.
  // False when the deadline is not ahead of the tip or the arithmetic overflows.
  static bool timeoutUnixFor(uint64_t timeoutSeqno, uint64_t tipSeqno, uint64_t nowUnix, uint64_t& timeoutUnix);

  // Seconds a lock's unix timeout must still lie ahead of now: the required confirmations plus the
  // one-hour claim runway, measured at the fastest TON block interval.
  static bool runwaySeconds(uint64_t requiredConfirmations, uint64_t& seconds);

  // The lock decision on contract state already read from the chain. The contract reports its
  // timeout in unix seconds and it is judged against nowUnix plus the runway in seconds. A state the
  // contract did not report in full (balance-only fallback, empty hash, zero timeout, empty
  // recipient) is refused.
  static ChainClientResult judgeLock(const TonHtlcState& state, const SwapParams& params, uint64_t nowUnix);

private:
  std::unique_ptr<TonRpcClient> m_rpc;
  std::string m_walletKeyHex;
};

} // namespace XfgSwap
