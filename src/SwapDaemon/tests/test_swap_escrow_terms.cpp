// Copyright (c) 2017-2026 Fuego Developers

// Alice must compare the escrow terms on chain with the negotiated terms before she locks
// anything on the counterparty chain. checkEscrowTerms is the pure comparison; the source
// order test proves the daemon runs it before the counterparty lock.

#include "../SwapEscrowTerms.h"
#include "../SwapTimelock.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#ifndef FUEGO_SOURCE_DIR
#error "FUEGO_SOURCE_DIR must point at the repository src directory"
#endif

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const std::string& what) {
  ++g_checks;
  if (!cond) { ++g_failures; std::printf("FAIL  %s\n", what.c_str()); }
}

static Crypto::PublicKey keyFilledWith(uint8_t byte) {
  Crypto::PublicKey key;
  std::memset(&key, byte, sizeof(key));
  return key;
}

static std::string readSource(const std::string& relativePath) {
  std::ifstream in(std::string(FUEGO_SOURCE_DIR) + "/" + relativePath);
  std::stringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

static std::string functionBody(const std::string& source, const std::string& signature) {
  const size_t start = source.find(signature);
  if (start == std::string::npos) return "";
  const size_t next = source.find("\nbool SwapDaemon::", start + signature.size());
  return source.substr(start, next == std::string::npos ? std::string::npos : next - start);
}

namespace {

const SwapPair PAIR = SwapPair::BTC;
const uint64_t XFG_TIP = 10000;
const uint64_t CTR_CURRENT = 800000;
const uint64_t CTR_TIMEOUT = CTR_CURRENT + 60;

ExpectedEscrowTerms negotiatedTerms() {
  ExpectedEscrowTerms terms;
  terms.amount = 5000000;
  terms.claimKey = keyFilledWith(0x11);
  terms.refundKey = keyFilledWith(0x22);
  terms.adaptorPoint = keyFilledWith(0x33);
  terms.pair = PAIR;
  terms.xfgTipHeight = XFG_TIP;
  terms.ctrCurrentHeight = CTR_CURRENT;
  terms.ctrTimeoutBlock = CTR_TIMEOUT;
  terms.escrowConfirmations = XFG_ESCROW_LOCK_CONFIRMATIONS;
  return terms;
}

uint32_t shortestSafeRefundTimeout() {
  for (uint64_t timeout = XFG_TIP + 1; timeout < XFG_TIP + 100000; ++timeout) {
    if (timelockOrderingOk(PAIR, XFG_TIP, timeout, CTR_CURRENT, CTR_TIMEOUT,
                           timelockMarginSec(PAIR, 6))) {
      return static_cast<uint32_t>(timeout);
    }
  }
  return 0;
}

TxOutputInfo honestOutput(const ExpectedEscrowTerms& terms, uint32_t refundTimeout) {
  TxOutputInfo out;
  out.amount = terms.amount;
  out.isSwapEscrow = true;
  out.escrowClaimKey = terms.claimKey;
  out.escrowRefundKey = terms.refundKey;
  out.escrowAdaptorPoint = terms.adaptorPoint;
  out.escrowRefundTimeout = refundTimeout;
  return out;
}

}

int main() {
  const ExpectedEscrowTerms terms = negotiatedTerms();
  const uint32_t safeTimeout = shortestSafeRefundTimeout();
  check(safeTimeout > XFG_TIP, "fixture: a safe refund timeout exists");

  check(checkEscrowTerms(honestOutput(terms, safeTimeout), terms) == EscrowTermsVerdict::OK,
        "honest escrow at the shortest safe timeout is accepted");
  check(checkEscrowTerms(honestOutput(terms, safeTimeout + 5000), terms) == EscrowTermsVerdict::OK,
        "a longer timeout is accepted");

  {
    TxOutputInfo out = honestOutput(terms, safeTimeout);
    out.escrowAdaptorPoint = keyFilledWith(0x44);
    check(checkEscrowTerms(out, terms) == EscrowTermsVerdict::ADAPTOR_POINT_MISMATCH,
          "a different adaptor point is refused");
  }
  {
    TxOutputInfo out = honestOutput(terms, safeTimeout);
    out.escrowRefundKey = keyFilledWith(0x55);
    check(checkEscrowTerms(out, terms) == EscrowTermsVerdict::REFUND_KEY_MISMATCH,
          "a different refund key is refused");
  }
  {
    TxOutputInfo out = honestOutput(terms, safeTimeout);
    out.escrowClaimKey = keyFilledWith(0x66);
    check(checkEscrowTerms(out, terms) == EscrowTermsVerdict::CLAIM_KEY_MISMATCH,
          "a different claim key is refused");
  }
  {
    TxOutputInfo out = honestOutput(terms, safeTimeout);
    out.amount = terms.amount - 1;
    check(checkEscrowTerms(out, terms) == EscrowTermsVerdict::AMOUNT_MISMATCH,
          "a different amount is refused");
  }
  {
    TxOutputInfo out = honestOutput(terms, safeTimeout);
    out.isSwapEscrow = false;
    check(checkEscrowTerms(out, terms) == EscrowTermsVerdict::NOT_AN_ESCROW_OUTPUT,
          "a plain key output is refused");
  }

  check(checkEscrowTerms(honestOutput(terms, safeTimeout - 1), terms) ==
            EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT,
        "one block under the shortest safe timeout is refused");
  check(checkEscrowTerms(honestOutput(terms, static_cast<uint32_t>(XFG_TIP + 1)), terms) ==
            EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT,
        "refund timeout of tip + 1 (refund-and-claim theft) is refused");
  check(checkEscrowTerms(honestOutput(terms, static_cast<uint32_t>(XFG_TIP)), terms) ==
            EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT,
        "refund timeout equal to the tip is refused");
  check(checkEscrowTerms(honestOutput(terms, 0), terms) == EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT,
        "refund timeout zero is refused");

  {
    ExpectedEscrowTerms laterTip = terms;
    laterTip.xfgTipHeight = safeTimeout;
    check(checkEscrowTerms(honestOutput(terms, safeTimeout), laterTip) ==
              EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT,
          "the window is measured from the current tip, not from negotiation");
  }

  {
    ExpectedEscrowTerms funder = terms;
    funder.enforceRefundWindow = false;
    check(checkEscrowTerms(honestOutput(terms, static_cast<uint32_t>(XFG_TIP + 1)), funder) ==
              EscrowTermsVerdict::OK,
          "the funder's own check does not apply the counterparty window");
  }

  {
    ExpectedEscrowTerms shallow = terms;
    shallow.escrowConfirmations = XFG_ESCROW_LOCK_CONFIRMATIONS - 1;
    check(checkEscrowTerms(honestOutput(terms, safeTimeout), shallow) ==
              EscrowTermsVerdict::INSUFFICIENT_CONFIRMATIONS,
          "an escrow one confirmation short of the lock depth is refused");
    shallow.escrowConfirmations = 0;
    check(checkEscrowTerms(honestOutput(terms, safeTimeout), shallow) ==
              EscrowTermsVerdict::INSUFFICIENT_CONFIRMATIONS,
          "an unconfirmed (pool) escrow is refused");
    ExpectedEscrowTerms funder = shallow;
    funder.enforceRefundWindow = false;
    check(checkEscrowTerms(honestOutput(terms, safeTimeout), funder) ==
              EscrowTermsVerdict::INSUFFICIENT_CONFIRMATIONS,
          "the funder also waits for the lock depth before ESCROW_FUNDED");
    check(checkEscrowTerms(honestOutput(terms, safeTimeout), terms) == EscrowTermsVerdict::OK,
          "an escrow at exactly the lock depth is accepted");
  }
  {
    uint32_t withoutDepthMargin = 0;
    for (uint64_t timeout = XFG_TIP + 1; timeout < XFG_TIP + 100000; ++timeout) {
      if (timelockOrderingOk(PAIR, XFG_TIP, timeout, CTR_CURRENT, CTR_TIMEOUT)) {
        withoutDepthMargin = static_cast<uint32_t>(timeout);
        break;
      }
    }
    check(withoutDepthMargin != 0 && withoutDepthMargin < safeTimeout,
          "the confirmation-derived margin widens the refund-timeout window beyond the fixed hour");
    check(checkEscrowTerms(honestOutput(terms, withoutDepthMargin), terms) ==
              EscrowTermsVerdict::REFUND_TIMEOUT_TOO_SHORT,
          "a timeout safe only under the fixed one-hour margin is refused");
  }

  const std::string daemon = readSource("SwapDaemon/SwapDaemon.cpp");
  const std::string preSigsReady = functionBody(daemon, "bool SwapDaemon::handlePreSigsReady");
  const size_t verifyPos = preSigsReady.find("verifyEscrowFunding(");
  const size_t lockPos = preSigsReady.find("client->lock(params)");
  check(!preSigsReady.empty() && verifyPos != std::string::npos && lockPos != std::string::npos &&
            verifyPos < lockPos,
        "handlePreSigsReady verifies the on-chain escrow before the counterparty lock");

  const std::string verifier = functionBody(daemon, "bool SwapDaemon::verifyEscrowFunding");
  check(verifier.find("getTransactionConfirmations(") != std::string::npos,
        "verifyEscrowFunding reads the escrow confirmations");
  check(verifier.find("checkEscrowTerms(") != std::string::npos,
        "verifyEscrowFunding compares the terms with checkEscrowTerms");

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
