// Copyright (c) 2017-2026 Fuego Developers

#include "SwapEscrowTerms.h"
#include "SwapTimelock.h"
#include <cstring>

namespace XfgSwap {

namespace {

bool sameKey(const Crypto::PublicKey& a, const Crypto::PublicKey& b) {
  return std::memcmp(&a, &b, sizeof(Crypto::PublicKey)) == 0;
}

}

EscrowTermsVerdict checkEscrowTerms(const TxOutputInfo& onChain,
                                    const ExpectedEscrowTerms& expected) {
  if (!onChain.isSwapEscrow) return EscrowTermsVerdict::NOT_AN_ESCROW_OUTPUT;
  if (onChain.amount != expected.amount) return EscrowTermsVerdict::AMOUNT_MISMATCH;
  if (!sameKey(onChain.escrowClaimKey, expected.claimKey)) return EscrowTermsVerdict::CLAIM_KEY_MISMATCH;
  if (!sameKey(onChain.escrowRefundKey, expected.refundKey)) return EscrowTermsVerdict::REFUND_KEY_MISMATCH;
  if (!sameKey(onChain.escrowAdaptorPoint, expected.adaptorPoint)) return EscrowTermsVerdict::ADAPTOR_POINT_MISMATCH;
  if (expected.escrowConfirmations < XFG_ESCROW_LOCK_CONFIRMATIONS) {
    return EscrowTermsVerdict::INSUFFICIENT_CONFIRMATIONS;
  }
  if (expected.enforceRefundWindow &&
      !timelockOrderingOk(expected.pair, expected.xfgTipHeight, onChain.escrowRefundTimeout,
                          expected.ctrCurrentHeight, expected.ctrTimeoutBlock,
                          timelockMarginSec(expected.pair, expected.requiredCounterpartyConfirmations))) {
    return EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT;
  }
  return EscrowTermsVerdict::OK;
}

const char* escrowTermsVerdictText(EscrowTermsVerdict verdict) {
  switch (verdict) {
    case EscrowTermsVerdict::OK: return "escrow terms match";
    case EscrowTermsVerdict::NOT_AN_ESCROW_OUTPUT: return "output is not a swap escrow output";
    case EscrowTermsVerdict::AMOUNT_MISMATCH: return "escrow amount differs from the negotiated amount";
    case EscrowTermsVerdict::CLAIM_KEY_MISMATCH: return "escrow claim key differs from the aggregated escrow key";
    case EscrowTermsVerdict::REFUND_KEY_MISMATCH: return "escrow refund key is not the counterparty's negotiated swap key";
    case EscrowTermsVerdict::ADAPTOR_POINT_MISMATCH: return "escrow adaptor point differs from the negotiated adaptor point";
    case EscrowTermsVerdict::INSUFFICIENT_CONFIRMATIONS: return "escrow funding tx is not yet confirmed to the required XFG depth";
    case EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT: return "escrow refund timeout leaves no safe window for the counterparty lock and claim";
  }
  return "unknown";
}

}
