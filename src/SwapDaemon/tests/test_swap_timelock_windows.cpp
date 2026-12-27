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

  std::cout << "timelock margin follows the counterparty confirmations\n";
  {
    const uint64_t xfgClaimRunwaySec = XFG_ESCROW_LOCK_CONFIRMATIONS * xfgMinMsPerBlock() / 1000ULL;
    CHECK(timelockMarginSec(SwapPair::BTC, 6) == 6 * 1200 + xfgClaimRunwaySec,
          "BTC at 6 confirmations: 6 x 1200 s plus the XFG claim runway");
    CHECK(timelockMarginSec(SwapPair::BCH, 6) == 6 * 1200 + xfgClaimRunwaySec,
          "BCH at 6 confirmations: 6 x 1200 s plus the XFG claim runway");
    CHECK(timelockMarginSec(SwapPair::BTC, 6) > DEFAULT_SAFETY_MARGIN_SEC,
          "BTC at 6 confirmations needs more than the fixed hour");
    CHECK(timelockMarginSec(SwapPair::SOL, 6) == DEFAULT_SAFETY_MARGIN_SEC,
          "a 300 ms chain at 6 confirmations keeps the one-hour floor");
    CHECK(timelockMarginSec(SwapPair::SOL, 1000000) == 1000000ULL * 300 / 1000 + xfgClaimRunwaySec,
          "a fast chain with a huge confirmation count outgrows the floor");
    CHECK(timelockMarginSec(SwapPair::BTC, 12) > timelockMarginSec(SwapPair::BTC, 6),
          "more confirmations widen the margin");
    CHECK(timelockMarginSec(SwapPair::BTC, UINT64_MAX / 2) == UINT64_MAX,
          "an overflowing confirmation count saturates");

    const uint64_t xfgCurrent = 1000;
    const uint64_t xfgBlocks = 600;
    const uint64_t ctrCurrent = 5000;
    const SwapPair pair = SwapPair::BTC;
    const uint64_t marginSec = timelockMarginSec(pair, 6);
    const uint64_t xfgWindowSec = xfgBlocks * xfgMinMsPerBlock() / 1000ULL;
    const uint64_t ctrBlocks = (xfgWindowSec - marginSec) / (maxMsPerBlock(pair) / 1000ULL);
    CHECK(timelockOrderingOk(pair, xfgCurrent, xfgCurrent + xfgBlocks, ctrCurrent, ctrCurrent + ctrBlocks, marginSec),
          "BTC: a counterparty window that leaves the full margin is accepted");
    CHECK(!timelockOrderingOk(pair, xfgCurrent, xfgCurrent + xfgBlocks, ctrCurrent, ctrCurrent + ctrBlocks + 1, marginSec),
          "BTC: one counterparty block over the margin is refused");
    CHECK(timelockOrderingOk(pair, xfgCurrent, xfgCurrent + xfgBlocks, ctrCurrent, ctrCurrent + ctrBlocks + 1,
                             DEFAULT_SAFETY_MARGIN_SEC),
          "fixture: the same window passed under the old fixed hour, so the new margin is what refuses it");
  }

  std::cout << "automatic windows\n";
  {
    struct Expected { SwapPair pair; const char* name; uint64_t xfgBlocks; };
    const Expected expected[] = {
        {SwapPair::BTC, "BTC", 505},           {SwapPair::BCH, "BCH", 505},         {SwapPair::LTC, "LTC", 270},
        {SwapPair::ETH, "ETH", 180},           {SwapPair::ARB, "ARB", 180},         {SwapPair::ROBINHOOD, "ROBINHOOD", 180},
        {SwapPair::PLUME, "PLUME", 180},       {SwapPair::PULSECHAIN, "PULSECHAIN", 180},
        {SwapPair::OPTIMISM, "OPTIMISM", 180}, {SwapPair::BOB, "BOB", 180},         {SwapPair::UNICHAIN, "UNICHAIN", 180},
        {SwapPair::DOMA, "DOMA", 180},         {SwapPair::SOL, "SOL", 192},         {SwapPair::BASE, "BASE", 192},
        {SwapPair::PLASMA, "PLASMA", 192},     {SwapPair::MONAD, "MONAD", 192},     {SwapPair::POLYGON, "POLYGON", 192},
        {SwapPair::BNB, "BNB", 198},           {SwapPair::GLEEC, "GLEEC", 220},     {SwapPair::CRO, "CRO", 234},
        {SwapPair::AVAX, "AVAX", 276},         {SwapPair::GNOSIS, "GNOSIS", 248},   {SwapPair::HYPEREVM, "HYPEREVM", 273},
        {SwapPair::FLARE, "FLARE", 361},       {SwapPair::KAIA, "KAIA", 473},       {SwapPair::SCROLL, "SCROLL", 473},
        {SwapPair::SONEIUM, "SONEIUM", 473},   {SwapPair::MOONRIVER, "MOONRIVER", 473},
        {SwapPair::ROOTSTOCK, "ROOTSTOCK", 475}, {SwapPair::SEI, "SEI", 586},       {SwapPair::PEAQ, "PEAQ", 699},
        {SwapPair::INK, "INK", 923},           {SwapPair::ABSTRACT, "ABSTRACT", 923},
        {SwapPair::LINEA, "LINEA", 6775},      {SwapPair::ZKSYNC, "ZKSYNC", 13525}, {SwapPair::BEAM, "BEAM", 13527}};
    size_t executablePairs = 0;
    for (uint8_t id = 0; id < SWAP_PAIR_COUNT; ++id) executablePairs += isExecutableSwapPair(id);
    CHECK(sizeof(expected) / sizeof(expected[0]) == executablePairs, "every executable pair has an expected window");
    for (const Expected& e : expected) {
      uint64_t ctrWindow = 0;
      uint64_t xfgWindow = 0;
      uint64_t minimumWindow = 0;
      CHECK(automaticCounterpartyWindowBlocks(e.pair, 6, ctrWindow) &&
                automaticXfgWindowBlocks(e.pair, 6, ctrWindow, xfgWindow) &&
                minimumCounterpartyWindowBlocks(e.pair, 6, minimumWindow),
            e.name << " windows derive");
      CHECK((ctrWindow - minimumWindow) * minMsPerBlock(e.pair) >= SWAP_SETUP_ALLOWANCE_SEC * 1000ULL,
            e.name << " leaves the setup allowance above the minimum window");
      CHECK(xfgWindow == e.xfgBlocks, e.name << " XFG window is " << xfgWindow);
      const uint64_t marginSec = timelockMarginSec(e.pair, 6);
      CHECK(timelockOrderingOk(e.pair, 1000, 1000 + xfgWindow, 5000, 5000 + ctrWindow, marginSec),
            e.name << " automatic windows pass the ordering check");
      if (xfgWindow > MIN_XFG_WINDOW_BLOCKS)
        CHECK(!timelockOrderingOk(e.pair, 1000, 999 + xfgWindow, 5000, 5000 + ctrWindow, marginSec),
              e.name << " one XFG block less does not");
      const bool idleChain = e.pair == SwapPair::LINEA || e.pair == SwapPair::ZKSYNC || e.pair == SwapPair::BEAM;
      CHECK(xfgWindowWithinLimit(1000, 1000 + xfgWindow) == !idleChain,
            e.name << (idleChain ? " needs more than the window limit" : " fits the window limit"));
    }
    CHECK(MAX_XFG_WINDOW_BLOCKS == 1260 && xfgWindowWithinLimit(1000, 2260) && !xfgWindowWithinLimit(1000, 2261),
          "1260 blocks pass and 1261 are refused");
    CHECK(!xfgWindowWithinLimit(1000, 1000) && !xfgWindowWithinLimit(1000, 999) &&
              !xfgWindowWithinLimit(0, UINT64_MAX),
          "a passed refund height and a far one are refused");
    uint64_t ignored = 0;
    CHECK(!automaticXfgWindowBlocks(SwapPair::BTC, 6, UINT64_MAX / 2, ignored), "an overflowing window is refused");
    CHECK(XFG_ESCROW_LOCK_CONFIRMATIONS == 10 && XFG_URGENT_CLAIM_BLOCKS == 12 && FUNDING_ATTEMPT_EXPIRY_BLOCKS == 180,
          "the agreed constants");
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
