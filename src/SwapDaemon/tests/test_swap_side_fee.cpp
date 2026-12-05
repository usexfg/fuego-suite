// Copyright (c) 2017-2026 Fuego Developers

// swapSideFee is consensus arithmetic: floor(amount * bps / divisor) over 128 bits. This compares
// it with an independent reference that uses no mul128/div128_32: unsigned __int128 where the
// compiler has it, otherwise schoolbook long division in decimal-free 32-bit limbs.

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Currency.h"

#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace CryptoNote;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (!condition) { ++g_failures; std::printf("FAIL  %s\n", label.c_str()); }
}

static uint64_t referenceFee(uint64_t amount, uint64_t bps, uint64_t divisor) {
#if defined(__SIZEOF_INT128__)
  const unsigned __int128 wide = static_cast<unsigned __int128>(amount) * bps;
  return static_cast<uint64_t>(wide / divisor);
#else
  uint32_t limbs[4] = {0, 0, 0, 0};
  uint64_t carry = 0;
  const uint64_t halves[2] = {amount & 0xFFFFFFFFull, amount >> 32};
  for (int i = 0; i < 2; ++i) {
    const uint64_t lowPart = (bps & 0xFFFFFFFFull) * halves[i];
    const uint64_t highPart = (bps >> 32) * halves[i];
    uint64_t sum = static_cast<uint64_t>(limbs[i]) + (lowPart & 0xFFFFFFFFull);
    limbs[i] = static_cast<uint32_t>(sum);
    carry = (sum >> 32) + (lowPart >> 32);
    sum = static_cast<uint64_t>(limbs[i + 1]) + (highPart & 0xFFFFFFFFull) + carry;
    limbs[i + 1] = static_cast<uint32_t>(sum);
    carry = (sum >> 32) + (highPart >> 32);
    for (int j = i + 2; carry != 0 && j < 4; ++j) {
      sum = static_cast<uint64_t>(limbs[j]) + carry;
      limbs[j] = static_cast<uint32_t>(sum);
      carry = sum >> 32;
    }
  }
  uint64_t remainder = 0;
  uint64_t quotient = 0;
  for (int i = 3; i >= 0; --i) {
    const uint64_t cur = (remainder << 32) | limbs[i];
    const uint64_t q = cur / divisor;
    remainder = cur % divisor;
    if (i < 2) quotient |= q << (32 * i);
  }
  return quotient;
#endif
}

int main() {
  const uint64_t bps = parameters::SWAP_FEE_RATE_BPS;
  const uint64_t divisor = parameters::SWAP_FEE_RATE_DIVISOR;
  const uint64_t testnetBps = parameters::TESTNET_SWAP_FEE_RATE_BPS;

  std::vector<uint64_t> amounts = {0, 1, 99, 100, 101, 100099, 900100, 9999, 10000, 10001,
                                   UINT64_MAX, UINT64_MAX - 1, UINT64_MAX / 2, UINT64_MAX / 100,
                                   UINT64_MAX / 100 + 1, 1ull << 32, (1ull << 32) - 1, (1ull << 63)};
  std::mt19937_64 rng(0x5EEDF00Dull);
  for (int i = 0; i < 200000; ++i) amounts.push_back(rng());
  for (int i = 0; i < 20000; ++i) amounts.push_back(rng() >> (rng() % 64));

  for (uint64_t amount : amounts) {
    check(swapSideFee(amount, false) == referenceFee(amount, bps, divisor),
          "mainnet fee " + std::to_string(amount));
    check(swapSideFee(amount, true) == referenceFee(amount, testnetBps, divisor),
          "testnet fee " + std::to_string(amount));
  }

  check(swapSideFee(0, false) == 0, "zero");
  check(swapSideFee(99, false) == 0, "99 floors to 0");
  check(swapSideFee(100, false) == 1, "100 is 1");
  check(swapSideFee(100099, false) == 1000, "100099 floors to 1000");
  check(swapSideFee(900100, false) == 9001, "900100 is 9001");
  check(swapSideFee(UINT64_MAX, false) == 184467440737095516ull, "UINT64_MAX / 100 floor");

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
