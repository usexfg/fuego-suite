#include <cstdint>
#include <iostream>

#include "CryptoNoteConfig.h"
#include "SwapDaemon/SwapPairCatalog.h"
#include "SwapDaemon/SwapTimelock.h"

static int g_pass = 0;
static int g_fail = 0;
#define CHECK(cond, msg) do { \
  if (cond) { ++g_pass; std::cout << "  PASS: " << msg << "\n"; } \
  else { ++g_fail; std::cerr << "  FAIL: " << msg << "\n"; } \
} while (0)

using namespace XfgSwap;

namespace {

SwapPair firstExecutablePair() {
  for (uint8_t id = 0; id < SWAP_PAIR_COUNT; ++id) {
    if (isExecutableSwapPair(id)) return static_cast<SwapPair>(id);
  }
  return static_cast<SwapPair>(0);
}

uint64_t counterpartyBlocksFillingMs(SwapPair pair, uint64_t windowMs) {
  return windowMs / maxMsPerBlock(pair);
}

}

int main() {
  const SwapPair pair = firstExecutablePair();
  const uint64_t xfgCurrent = 1000;
  const uint64_t xfgBlocks = 180;
  const uint64_t ctrCurrent = 5000;
  const uint64_t nominalXfgMs = xfgBlocks * CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
  const uint64_t fastXfgMs = xfgBlocks * xfgMinMsPerBlock();
  const uint64_t marginMs = DEFAULT_SAFETY_MARGIN_SEC * 1000ULL;

  std::cout << "XFG fast block bound\n";
  CHECK(xfgMinMsPerBlock() == CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL / 3,
        "XFG minimum block interval is one third of the difficulty target");

  std::cout << "timelock ordering uses the fast XFG bound\n";
  {
    const uint64_t ctrBlocks = counterpartyBlocksFillingMs(pair, nominalXfgMs - marginMs);
    CHECK(ctrBlocks * maxMsPerBlock(pair) + marginMs > fastXfgMs,
          "fixture: counterparty window fits nominal XFG time but not fast XFG time");
    CHECK(!timelockOrderingOk(pair, xfgCurrent, xfgCurrent + xfgBlocks,
                              ctrCurrent, ctrCurrent + ctrBlocks),
          "counterparty window sized to nominal XFG time is refused");
  }
  {
    const uint64_t ctrBlocks = counterpartyBlocksFillingMs(pair, fastXfgMs - marginMs);
    CHECK(ctrBlocks > 0 && timelockOrderingOk(pair, xfgCurrent, xfgCurrent + xfgBlocks,
                                              ctrCurrent, ctrCurrent + ctrBlocks),
          "counterparty window sized to fast XFG time is accepted");
  }

  std::cout << "counterparty claim window\n";
  {
    uint64_t minimumBlocks = 0;
    CHECK(minimumCounterpartyWindowBlocks(pair, 6, minimumBlocks) && minimumBlocks > 1,
          "fixture: minimum window exceeds one block");
    CHECK(!counterpartyWindowSufficient(pair, 6, ctrCurrent, ctrCurrent + 1),
          "ctrTimeoutBlock = ctrCurrent + 1 is refused");
    CHECK(!counterpartyWindowSufficient(pair, 6, ctrCurrent, ctrCurrent + minimumBlocks - 1),
          "one block below the minimum window is refused");
    CHECK(counterpartyWindowSufficient(pair, 6, ctrCurrent, ctrCurrent + minimumBlocks),
          "exactly the minimum window is accepted");
    CHECK(!counterpartyWindowSufficient(pair, 6, UINT64_MAX, UINT64_MAX),
          "height overflow is refused");
  }

  std::cout << "\n" << g_pass << " passed, " << g_fail << " failed\n";
  return g_fail == 0 ? 0 : 1;
}
