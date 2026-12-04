// Copyright (c) 2017-2026 Fuego Developers

#pragma once

#include "FuegoRpcClient.h"
#include "SwapTypes.h"
#include <cstdint>

namespace XfgSwap {

enum class EscrowTermsVerdict {
  OK,
  NOT_AN_ESCROW_OUTPUT,
  AMOUNT_MISMATCH,
  CLAIM_KEY_MISMATCH,
  REFUND_KEY_MISMATCH,
  ADAPTOR_POINT_MISMATCH,
  REFUND_TIMEOUT_TOO_SHORT,
  INSUFFICIENT_CONFIRMATIONS
};

struct ExpectedEscrowTerms {
  uint64_t amount = 0;
  Crypto::PublicKey claimKey;
  Crypto::PublicKey refundKey;
  Crypto::PublicKey adaptorPoint;
  SwapPair pair = SwapPair::BTC;
  uint32_t escrowConfirmations = 0;
  uint32_t requiredCounterpartyConfirmations = 6;
  bool enforceRefundWindow = true;
  uint64_t xfgTipHeight = 0;
  uint64_t ctrCurrentHeight = 0;
  uint64_t ctrTimeoutBlock = 0;
};

EscrowTermsVerdict checkEscrowTerms(const TxOutputInfo& onChain,
                                    const ExpectedEscrowTerms& expected);

const char* escrowTermsVerdictText(EscrowTermsVerdict verdict);

}
