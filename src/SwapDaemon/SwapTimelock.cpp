// Copyright (c) 2017-2026 Fuego Developers

#include "SwapTimelock.h"
#include "CryptoNoteConfig.h"
#include <algorithm>
#include <limits>

namespace XfgSwap {

namespace {

uint64_t blocksCovering(uint64_t durationMs, uint64_t blockMs) {
  return durationMs / blockMs + (durationMs % blockMs != 0 ? 1 : 0);
}

}  // namespace

uint64_t minMsPerBlock(SwapPair pair) {
  const auto* descriptor = swapPairDescriptor(pair);
  return descriptor ? descriptor->minBlockTimeMs : 600000;
}

uint64_t maxMsPerBlock(SwapPair pair) {
  const auto* descriptor = swapPairDescriptor(pair);
  if (!descriptor) return 2 * 600000;
  return descriptor->family == SwapChainFamily::UTXO ? 2 * static_cast<uint64_t>(descriptor->maxBlockTimeMs)
                                                     : descriptor->maxBlockTimeMs;
}

uint64_t xfgMinMsPerBlock() {
  return CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL / 3;
}

uint64_t timelockMarginSec(SwapPair pair, uint64_t requiredConfirmations) {
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  const uint64_t claimDepthBlockMs = maxMsPerBlock(pair);
  const uint64_t lockDepthMs = XFG_ESCROW_LOCK_CONFIRMATIONS * xfgMinMsPerBlock();
  if (claimDepthBlockMs != 0 && requiredConfirmations > (max - lockDepthMs - 999) / claimDepthBlockMs) return max;
  const uint64_t neededSec = (requiredConfirmations * claimDepthBlockMs + lockDepthMs + 999) / 1000ULL;
  return std::max(DEFAULT_SAFETY_MARGIN_SEC, neededSec);
}

uint64_t msPerBlock(SwapPair pair) {
  return maxMsPerBlock(pair);
}

uint64_t claimRunwayBlocks(SwapPair pair) {
  const uint64_t minBlockMs = minMsPerBlock(pair);
  if (minBlockMs == 0) return 0;
  uint64_t blocks = MIN_CLAIM_RUNWAY_MS / minBlockMs;
  if (MIN_CLAIM_RUNWAY_MS % minBlockMs != 0) ++blocks;
  return blocks < MIN_CLAIM_RUNWAY_BLOCKS ? MIN_CLAIM_RUNWAY_BLOCKS : blocks;
}

bool minimumCounterpartyWindowBlocks(SwapPair pair,
                                     uint64_t requiredConfirmations,
                                     uint64_t& out) {
  const uint64_t runway = claimRunwayBlocks(pair);
  if (runway == 0 ||
      requiredConfirmations > std::numeric_limits<uint64_t>::max() - runway) {
    return false;
  }
  out = requiredConfirmations + runway;
  return true;
}

bool counterpartyWindowSufficient(SwapPair pair,
                                  uint64_t requiredConfirmations,
                                  uint64_t ctrCurrentHeight,
                                  uint64_t ctrTimeoutHeight) {
  uint64_t minimumBlocks = 0;
  return minimumCounterpartyWindowBlocks(pair, requiredConfirmations, minimumBlocks) &&
         ctrTimeoutHeight >= ctrCurrentHeight && ctrTimeoutHeight - ctrCurrentHeight >= minimumBlocks;
}

bool automaticCounterpartyWindowBlocks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out) {
  const uint64_t minBlockMs = minMsPerBlock(pair);
  uint64_t minimumBlocks = 0;
  if (minBlockMs == 0 || !minimumCounterpartyWindowBlocks(pair, requiredConfirmations, minimumBlocks)) return false;
  const uint64_t setupBlocks = blocksCovering(SWAP_SETUP_ALLOWANCE_SEC * 1000ULL, minBlockMs);
  if (minimumBlocks > std::numeric_limits<uint64_t>::max() - setupBlocks) return false;
  out = minimumBlocks + setupBlocks;
  return true;
}

bool minimumXfgWindowBlocks(SwapPair pair, uint64_t requiredConfirmations, uint64_t ctrWindowBlocks, uint64_t& out) {
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  const uint64_t ctrBlockMs = maxMsPerBlock(pair);
  const uint64_t marginSec = timelockMarginSec(pair, requiredConfirmations);
  if (ctrBlockMs == 0 || ctrWindowBlocks > max / ctrBlockMs || marginSec > max / 1000ULL) return false;
  const uint64_t ctrDeadlineMs = ctrWindowBlocks * ctrBlockMs;
  const uint64_t marginMs = marginSec * 1000ULL;
  if (ctrDeadlineMs > max - marginMs) return false;
  out = blocksCovering(ctrDeadlineMs + marginMs, xfgMinMsPerBlock());
  return true;
}

bool automaticXfgWindowBlocks(SwapPair pair, uint64_t requiredConfirmations, uint64_t ctrWindowBlocks,
                              uint64_t& out) {
  uint64_t minimumBlocks = 0;
  if (!minimumXfgWindowBlocks(pair, requiredConfirmations, ctrWindowBlocks, minimumBlocks)) return false;
  out = std::max(MIN_XFG_WINDOW_BLOCKS, minimumBlocks);
  return true;
}

bool xfgWindowWithinLimit(uint64_t xfgCurrentHeight, uint64_t xfgTimeoutHeight) {
  return xfgTimeoutHeight > xfgCurrentHeight && xfgTimeoutHeight - xfgCurrentHeight <= MAX_XFG_WINDOW_BLOCKS;
}

bool timelockOrderingOk(SwapPair pair,
                        uint64_t xfgCurrentHeight,
                        uint64_t xfgTimeoutHeight,
                        uint64_t ctrCurrentHeight,
                        uint64_t ctrTimeoutHeight,
                        uint64_t marginSec) {
  // Guard underflow
  if (xfgTimeoutHeight <= xfgCurrentHeight ||
      ctrTimeoutHeight <= ctrCurrentHeight) {
    return false;
  }

  const uint64_t xfgBlocks = xfgTimeoutHeight - xfgCurrentHeight;
  const uint64_t xfgBlockMs = xfgMinMsPerBlock();
  const uint64_t ctrBlocks = ctrTimeoutHeight - ctrCurrentHeight;
  const uint64_t ctrBlockMs = maxMsPerBlock(pair);
  if (xfgBlockMs == 0 || ctrBlockMs == 0) return false;

  const uint64_t max = std::numeric_limits<uint64_t>::max();
  if (xfgBlocks > max / xfgBlockMs ||
      ctrBlocks > max / ctrBlockMs ||
      marginSec > max / 1000ULL) {
    return false;
  }
  const uint64_t xfgDeadlineMs = xfgBlocks * xfgBlockMs;
  const uint64_t ctrDeadlineMs = ctrBlocks * ctrBlockMs;
  const uint64_t marginMs = marginSec * 1000ULL;
  if (ctrDeadlineMs > max - marginMs) return false;

  return xfgDeadlineMs >= ctrDeadlineMs + marginMs;
}

} // namespace XfgSwap
