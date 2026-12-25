// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#ifndef _WIN32
#include <sys/resource.h>
#endif

#include "CryptoNoteConfig.h"
#include "SwapDaemon/SwapFee.h"
#include "crypto/crypto.h"

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", label);
  }
}

constexpr uint64_t XFG = 10000000;

static bool sameHash(const Crypto::Hash& a, const Crypto::Hash& b) { return std::memcmp(a.data, b.data, 32) == 0; }

static void testAmounts() {
  check(swapProtocolFee(100 * XFG) == 2 * XFG, "the fee is two percent");
  check(swapProtocolFee(1000) == 20, "of a small amount too");
  check(counterChainFeePart(1000) == 10 && counterChainFeePart(1001) == 11 && counterChainFeePart(1) == 1,
        "the claimer's part is one percent rounded up");
  AtomicAmount total;
  check(counterChainLockAmount(1001, total) && total == 1012, "the lock is the amount plus that part");
  check(!counterChainLockAmount((std::numeric_limits<AtomicAmount>::max)(), total), "an overflowing lock is refused");
}

static void testRoundSizes() {
  check(isRoundSwapAmount(100 * XFG) && isRoundSwapAmount(15 * XFG) && isRoundSwapAmount(150000) &&
            isRoundSwapAmount(1000),
        "two significant digits are allowed");
  check(!isRoundSwapAmount(101 * XFG) && !isRoundSwapAmount(1500) && !isRoundSwapAmount(999) && !isRoundSwapAmount(0),
        "three digits, or below the smallest note, are not");
  uint64_t below = 0;
  uint64_t above = 0;
  nearestRoundSwapAmounts(101 * XFG, below, above);
  check(below == 100 * XFG && above == 110 * XFG, "the neighbours of 101 XFG");
  nearestRoundSwapAmounts(999000000, below, above);
  check(below == 990000000 && above == 1000000000, "the neighbour above may gain a digit");
  nearestRoundSwapAmounts(1500, below, above);
  check(below == 1000 && above == 2000, "below ten notes the step is the smallest note");
  nearestRoundSwapAmounts(10, below, above);
  check(below == 0 && above == 1000, "nothing is allowed below the smallest note");
  check(swapAmountRefusal(101 * XFG, 10000).find(std::to_string(100 * XFG) + " below") != std::string::npos,
        "the refusal names the allowed amounts");
  check(!swapAmountRefusal(10000, 10000).empty() && swapAmountRefusal(11000, 10000).empty(),
        "an amount the claim fee would consume is refused");
}

static void testTheAmountCap() {
#ifndef _WIN32
  const rlimit limit = {rlim_t(6000000) * 1024, rlim_t(6000000) * 1024};
  check(setrlimit(RLIMIT_AS, &limit) == 0, "memory limit set");
#endif
  check(maxSwapAmount() == 32000 * XFG && isRoundSwapAmount(32000 * XFG) && swapAmountRefusal(32000 * XFG, 10000).empty(),
        "thirty two of the largest note are allowed");
  for (const uint64_t amount : {33000 * XFG, 32000 * XFG + 1000, uint64_t(10000000000000000000ULL),
                                (std::numeric_limits<uint64_t>::max)() / 1000 * 1000}) {
    std::vector<uint64_t> notes;
    check(!planSwapNotes(amount, notes) && !isRoundSwapAmount(amount), "an amount above the cap has no split");
    check(swapAmountRefusal(amount, 10000).find("at most") != std::string::npos, "and is refused as too large");
    uint64_t below = 1;
    uint64_t above = 1;
    nearestRoundSwapAmounts(amount, below, above);
    check(below == 32000 * XFG && above == 0, "the only neighbour is the cap");
  }
  uint64_t below = 0;
  uint64_t above = 0;
  nearestRoundSwapAmounts(32000 * XFG - 1000, below, above);
  check(below == 31000 * XFG && above == 32000 * XFG, "the neighbours under the cap");
}

int main() {
  testAmounts();
  testRoundSizes();
  testTheAmountCap();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
