#pragma once

#include "SwapTypes.h"
#include "ChainClientResult.h"
#include <string>
#include <memory>

namespace XfgSwap {

class IChainClient {
public:
  virtual ~IChainClient() = default;
  virtual std::string chainName() const = 0;
  virtual ChainClientResult lock(const SwapParams& params) = 0;
  virtual ChainClientResult verifyLock(const SwapParams& params) = 0;
  virtual ChainClientResult claim(const SwapParams& params) = 0;
  virtual ChainClientResult refund(const SwapParams& params) = 0;

  // A configured client may remain available to recover existing swaps even
  // when it cannot safely start a new one. Never use this to gate claim/refund.
  virtual bool isReadyForNewSwap() { return true; }
  // Optional explanation surfaced by the daemon catalog. Subclasses with a
  // preflight (notably generic EVM) override this without changing recovery.
  virtual std::string readinessError() { return ""; }
  // Readiness to start a new swap in `role`. A transport can serve one role
  // only (SPV verifies and claims for Bob but cannot fund Alice's lock).
  virtual std::string readinessErrorFor(SwapRole role) {
    (void)role;
    std::string error = readinessError();
    if (error.empty() && !isReadyForNewSwap()) error = chainName() + " client is not ready for new swaps";
    return error;
  }
  virtual uint64_t configuredChainId() const { return 0; }

  // Derived from the live client mode when creating a swap, then persisted
  // with the swap so confirmation policy survives daemon restarts.
  virtual bool usesSpvVerification() const { return false; }

  // ── PTLC capability + PTLC lock path ──
  // Override in PTLC-capable clients (BTC Taproot, SOL ed25519, XMR/ZANO).
  // For HTLC-only chains (most EVMs, TON, SIA) keep default false → negotiate yields BRIDGE.
  virtual bool supportsPtlc() const { return false; }

  // True when this client implements PURE point locks (P2TR key-path / native
  // adaptor verify) — i.e. lockType == SwapLockType::PTLC is funded on-chain
  // with no H(t) hashlock component (PTLC_PURE_PLAN P2.2/P2.3).
  // Clients that only do the PTLC_HTLC_BRIDGE hybrid keep the default false.
  virtual bool supportsPurePtlc() const { return false; }
  // UNKNOWN: the client cannot tell right now whether its point lock exists
  // (e.g. the registry's chain is unreachable); swaps on the pair must wait
  // rather than fall back to a hash lock.
  enum class PointLockSupport { NONE, AVAILABLE, UNKNOWN };
  virtual PointLockSupport pointLockSupport() const {
    return supportsPurePtlc() ? PointLockSupport::AVAILABLE : PointLockSupport::NONE;
  }
  virtual ChainClientResult lockPtlc(const SwapParams& params) {
    (void)params;
    return ChainClientResult::fail("PTLC not supported on " + chainName());
  }
  virtual ChainClientResult verifyPtlcLock(const SwapParams& params) {
    return verifyLock(params);
  }

  // The local counterparty-chain receive address for this client (the
  // address HTLC claims/refunds pay into). Advertised in AFK fill results
  // so the taker locks CTR to the maker's address. Empty when not
  // configured or not derivable.
  virtual std::string getReceiveAddress() const { return ""; }

  // UTXO HTLC chains: the compressed secp256k1 key (hex) this daemon claims
  // with. Bob sends it to Alice, whose lock script pays it. Empty elsewhere.
  virtual std::string getClaimPubKey() const { return ""; }

  // Verify a counterparty reserve proof.
  // expectedMessage: the proof's signed message must equal this (binds the proof
  //   to a specific swap/offer — pass the offerId). Empty disables the binding check.
  // minAmount: minimum counterparty-chain balance the proof must demonstrate.
  virtual ChainClientResult verifyReserveProof(const std::string& expectedMessage,
                                               uint64_t minAmount,
                                               const std::string& proof) = 0;

  // Preserve legacy 64-bit adapters, but never silently narrow a wide EVM
  // requirement. EVM clients override this with a full-width balance check.
  virtual ChainClientResult verifyReserveProofWide(const std::string& expectedMessage,
                                                   const AtomicAmount& minAmount,
                                                   const std::string& proof) {
    uint64_t narrow = 0;
    if (!atomicAmountToUint64(minAmount, narrow))
      return ChainClientResult::fail("counterparty amount exceeds adapter range");
    return verifyReserveProof(expectedMessage, narrow, proof);
  }

  // Get transaction details including SPV confirmation status.
  // Populates ChainClientResult with confirmed/spvVerified/confirmations fields.
  virtual ChainClientResult getTransactionDetails(const std::string& txId,
                                                  ChainClientResult& result) {    (void)txId;
    result = ChainClientResult::fail("getTransactionDetails not implemented");
    return result;
  }

  // If the counterparty HTLC has been claimed on-chain, recover the preimage
  // (adaptor secret) from the claim path. Returns lowercase hex of 32-byte
  // secret, or empty if not yet claimed / not supported.
  virtual std::string tryExtractClaimedSecret(const SwapParams& params) {
    (void)params;
    return {};
  }

  // Why Bob must not claim (publish t) now, before anything is broadcast;
  // empty when the claim may proceed. Transports with a lock timeout check
  // that the claim can confirm before the refund becomes valid.
  virtual std::string claimDeadlineError(const SwapParams& params) {
    (void)params;
    return "";
  }

  // True when the chain mined this transaction and it changed nothing.
  virtual bool transactionReverted(const std::string& txId) {
    (void)txId;
    return false;
  }

  // Chain-state proof that this exact lock was claimed with sufficient
  // finality. Alice cannot depend on Bob sending a claim transaction ID.
  // Replaces an unconfirmed claim with a higher pre-signed fee (point locks).
  virtual ChainClientResult bumpClaim(const SwapParams& params) {
    (void)params;
    return ChainClientResult::notSent(chainName() + " has no higher pre-signed claim fee");
  }
  virtual bool hasConfirmedClaim(const SwapParams& params) {
    (void)params;
    return false;
  }

  virtual LockRefund lockRefunded(const SwapParams& params) {
    (void)params;
    return LockRefund::UNKNOWN;
  }

  virtual bool getCurrentHeight(uint64_t& height) { (void)height; return false; }

  // Now on the clock this chain's swap deadlines are counted in (see
  // DeadlineClock), for starting, locking and claiming. False when it cannot be
  // read or trusted.
  virtual bool getDeadlineClockNow(uint64_t& now) { return getCurrentHeight(now); }
  // Now as the chain's own refund rule sees it.
  virtual bool getRefundClockNow(uint64_t& now) { return getDeadlineClockNow(now); }

  enum class LockSearch { FOUND, ABSENT, UNKNOWN };
  // FOUND fills `lock` with what lock() would have returned for that lock.
  virtual LockSearch findLock(const SwapParams& params, ChainClientResult& lock) {
    (void)params;
    (void)lock;
    return LockSearch::UNKNOWN;
  }
  virtual ChainClientResult matchOwnLock(const SwapParams& params) {
    return params.lockType == SwapLockType::PTLC ? verifyPtlcLock(params) : verifyLock(params);
  }
};

} // namespace XfgSwap
