#pragma once

#include "../IChainClient.h"
#include "EthRpcClient.h"
#include <string>
#include <memory>
#include <mutex>

namespace XfgSwap {

class EthChainClient : public IChainClient {
public:
  EthChainClient(std::unique_ptr<EthRpcClient> rpc, const std::string& address,
                 const std::string& chainName = "ETH");

  std::string chainName() const override { return m_chainName; }
  std::string readinessError() override;
  std::string readinessErrorFor(SwapRole) override { return readinessError(); }
  std::string claimDeadlineError(const SwapParams& params) override;
  bool isReadyForNewSwap() override { return readinessError().empty(); }
  uint64_t configuredChainId() const override {
    return m_rpc ? m_rpc->expectedChainId() : 0;
  }
  bool supportsPtlc() const override { return false; }
  // EVM swaps are point locks on the pinned PointTimelock; there is no hash lock.
  bool supportsPurePtlc() const override { return pointLockSupport() == PointLockSupport::AVAILABLE; }
  PointLockSupport pointLockSupport() const override;


  // Canonical endian transforms (ContractAbi endian rule): Solidity uint256 /
  // libsecp256k1 read scalars BIG-endian; CryptoNote stores LITTLE-endian;
  // cross-curve reuse is sound because t < l_ed25519 < n_secp.
  // secretBeHex: CryptoNote LE scalar -> canonical BE hex (PointTimelock claim).
  static std::string secretBeHex(const Crypto::SecretKey& t);
  // secretLeHexFromBe: on-chain revealed BE scalar hex -> CryptoNote LE hex
  // (XFG adaptor consumption). Empty input / wrong length => empty.
  static std::string secretLeHexFromBe(const std::string& beHex64);

  ChainClientResult lock(const SwapParams& params) override;
  ChainClientResult lockPtlc(const SwapParams& params) override { return lock(params); }
  ChainClientResult verifyLock(const SwapParams& params) override;
  ChainClientResult matchOwnLock(const SwapParams& params) override;
  LockSearch findLock(const SwapParams& params, ChainClientResult& lock) override;
  ChainClientResult claim(const SwapParams& params) override;
  // Sends the claim again: in place of the pending one, or anew if it is gone.
  ChainClientResult bumpClaim(const SwapParams& params) override;
  ChainClientResult refund(const SwapParams& params) override;
  ChainClientResult getTransactionDetails(const std::string& txId,
                                          ChainClientResult& result) override;

  std::string getReceiveAddress() const override { return m_address; }
  ChainClientResult verifyReserveProof(const std::string& expectedMessage,
                                       uint64_t minAmount,
                                       const std::string& proof) override;
  ChainClientResult verifyReserveProofWide(const std::string& expectedMessage,
                                           const AtomicAmount& minAmount,
                                           const std::string& proof) override;
  bool getCurrentHeight(uint64_t& height) override;
  bool getDeadlineClockNow(uint64_t& now) override;
  bool getRefundClockNow(uint64_t& now) override;
  bool transactionReverted(const std::string& txId) override;
  std::string tryExtractClaimedSecret(const SwapParams& params) override;
  bool hasConfirmedClaim(const SwapParams& params) override;
  LockRefund lockRefunded(const SwapParams& params) override;

private:
  bool lockOpenUntil(const SwapParams& params, uint64_t minDeadline, std::string& error,
                     const std::string& blockTag = "latest", bool evenIfSpent = false);
  std::string finalityError();
  bool trustedNow(uint64_t& now, std::string& error);
  bool deadlineFloor(uint64_t ticks, uint64_t& floor, std::string& error);

  std::unique_ptr<EthRpcClient> m_rpc;
  std::string m_address;
  std::string m_chainName;
  mutable std::mutex m_pointLockMutex;
  mutable bool m_pointLockConfirmed = false;
};

} // namespace XfgSwap
