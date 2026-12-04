// Copyright (c) 2017-2026 Fuego Developers

// Swaps leave no dust: for every amount the daemon accepts, the claim payout and the refund payout
// are made only of outputs of at least DEFAULT_DUST_THRESHOLD atoms, and every amount it refuses
// would have left some.

#include "../SwapTxBuilder.h"
#include "../SwapTypes.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"

#include <cstdio>
#include <cstring>
#include <random>
#include <string>

using namespace XfgSwap;
using CryptoNote::parameters::DEFAULT_DUST_THRESHOLD;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (!condition) { ++g_failures; std::printf("FAIL  %s\n", label.c_str()); }
}

namespace {

struct Payouts {
  uint64_t claimDust = 0;
  uint64_t refundDust = 0;
};

// The claim keeps its remainder as an output, so only a remainder below the threshold is dust
// (an output of exactly the threshold is spendable by the owner's definition: "under 1 Kf is
// dust"). The refund folds any remainder into the miner fee, so any remainder is lost value.
Payouts dustLeftBy(uint64_t amount) {
  Payouts payouts;
  const uint64_t claimPayout = amount - CryptoNote::swapSideFee(amount, false);
  const uint64_t refundPayout = amount - CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE;
  CryptoNote::decompose_amount_into_digits(claimPayout, DEFAULT_DUST_THRESHOLD, [](uint64_t) {},
                                           [&](uint64_t remainder) {
                                             if (remainder < DEFAULT_DUST_THRESHOLD) payouts.claimDust = remainder;
                                           });
  CryptoNote::decompose_amount_into_digits(refundPayout, DEFAULT_DUST_THRESHOLD, [](uint64_t) {},
                                           [&](uint64_t remainder) { payouts.refundDust = remainder; });
  return payouts;
}

SwapParams paramsFor(uint64_t amount) {
  SwapParams params{};
  params.xfgAmount = amount;
  std::memset(&params.escrowTxHash, 0xAB, sizeof(params.escrowTxHash));
  Crypto::SecretKey unused;
  Crypto::generate_keys(params.claimPayout.spendKey, unused);
  Crypto::generate_keys(params.claimPayout.viewKey, unused);
  Crypto::generate_keys(params.ourSwapPubKey, params.ourSwapSecKey);
  Crypto::generate_keys(params.peerSwapPubKey, unused);
  params.role = SwapRole::ALICE;
  return params;
}

bool everyOutputIsSpendable(const CryptoNote::Transaction& tx) {
  for (const auto& output : tx.outputs) if (output.amount < DEFAULT_DUST_THRESHOLD) return false;
  return !tx.outputs.empty();
}

}

int main() {
  check(isDustFreeSwapAmount(MINIMUM_SWAP_XFG_AMOUNT), "the minimum swap conforms");
  check(SWAP_AMOUNT_GRANULARITY == 100000, "granularity is 100000 atoms (0.01 XFG)");

  // A full sweep of the dust arithmetic: conforming exactly when neither payout leaves dust.
  size_t conforming = 0;
  bool exact = true;
  for (uint64_t amount = MINIMUM_SWAP_XFG_AMOUNT; amount < MINIMUM_SWAP_XFG_AMOUNT + 2000000; ++amount) {
    const Payouts dust = dustLeftBy(amount);
    const bool clean = dust.claimDust == 0 && dust.refundDust == 0;
    if (clean != isDustFreeSwapAmount(amount)) { exact = false; std::printf("  amount %llu mismatches\n", static_cast<unsigned long long>(amount)); break; }
    if (clean) ++conforming;
  }
  check(exact, "over 2,000,000 consecutive amounts, an amount is accepted exactly when neither payout has dust");
  check(conforming == 2000000 / SWAP_AMOUNT_GRANULARITY, "one amount in every 100000 conforms");

  // Random large amounts, rounded to the granularity: no dust in either payout.
  std::mt19937_64 rng(37);
  bool largeAmountsClean = true;
  for (int i = 0; i < 20000; ++i) {
    const uint64_t amount = (MINIMUM_SWAP_XFG_AMOUNT + rng() % (1000000ULL * CryptoNote::parameters::COIN)) /
                            SWAP_AMOUNT_GRANULARITY * SWAP_AMOUNT_GRANULARITY;
    const Payouts dust = dustLeftBy(amount);
    if (!isDustFreeSwapAmount(amount) || dust.claimDust != 0 || dust.refundDust != 0) largeAmountsClean = false;
  }
  check(largeAmountsClean, "20000 random conforming amounts up to 1,000,000 XFG leave no dust");

  // The transactions the builder makes, for sampled conforming and non-conforming amounts.
  bool builtClaimsClean = true;
  bool builtRefundsClean = true;
  bool refusedAmountsLeaveDust = true;
  for (int i = 0; i < 300; ++i) {
    const uint64_t amount = MINIMUM_SWAP_XFG_AMOUNT + rng() % (500ULL * CryptoNote::parameters::COIN);
    const bool conformingAmount = isDustFreeSwapAmount(amount);
    const SwapParams params = paramsFor(amount);
    CryptoNote::Transaction claim, refund;
    Crypto::Hash prefix;
    const bool claimBuilt = SwapTxBuilder::buildClaimTx(params, false, claim, prefix);
    const bool refundBuilt = SwapTxBuilder::buildRefundTx(params, params.claimPayout, refund, prefix);
    if (!claimBuilt || !refundBuilt) { builtClaimsClean = false; continue; }
    if (!conformingAmount) {
      refusedAmountsLeaveDust = refusedAmountsLeaveDust && !everyOutputIsSpendable(claim) ||
                                CryptoNote::get_outs_money_amount(refund) != amount - CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE;
    }
  }
  for (uint64_t multiple = 10; multiple < 400; multiple += 7) {
    const uint64_t amount = multiple * SWAP_AMOUNT_GRANULARITY;
    const SwapParams params = paramsFor(amount);
    CryptoNote::Transaction claim, refund;
    Crypto::Hash prefix;
    if (!SwapTxBuilder::buildClaimTx(params, false, claim, prefix) ||
        !SwapTxBuilder::buildRefundTx(params, params.claimPayout, refund, prefix)) {
      builtClaimsClean = false;
      continue;
    }
    builtClaimsClean = builtClaimsClean && everyOutputIsSpendable(claim) &&
                       CryptoNote::get_outs_money_amount(claim) == amount - CryptoNote::swapSideFee(amount, false);
    builtRefundsClean = builtRefundsClean && everyOutputIsSpendable(refund) &&
                        CryptoNote::get_outs_money_amount(refund) == amount - CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE;
  }
  check(builtClaimsClean, "claim transactions at conforming amounts have no output below 1000 atoms and pay x - sideFee");
  check(builtRefundsClean, "refund transactions at conforming amounts have no output below 1000 atoms and pay x - refund fee");
  check(refusedAmountsLeaveDust, "sampled non-conforming amounts do leave a sub-threshold claim output or a folded refund remainder");

  const std::string refusal = dustFreeSwapAmountRefusal(1234567);
  check(refusal.find("1200000") != std::string::npos && refusal.find("1300000") != std::string::npos,
        "the refusal names the nearest conforming amounts on both sides");

  std::printf("test_swap_amount_dust: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
