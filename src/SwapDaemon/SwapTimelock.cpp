// Copyright (c) 2017-2026 Fuego Developers

#include "SwapTimelock.h"
#include "CryptoNoteConfig.h"
#include <algorithm>
#include <limits>

namespace XfgSwap {

uint64_t minMsPerBlock(SwapPair pair) {
  const auto* descriptor = swapPairDescriptor(pair);
  return descriptor ? descriptor->minBlockTimeMs : 600000;
}

uint64_t maxMsPerBlock(SwapPair pair) {
  const auto* descriptor = swapPairDescriptor(pair);
  return descriptor ? descriptor->maxBlockTimeMs : 600000;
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
  const uint64_t xfgBlockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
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

uint64_t defaultCounterLockBlocks(SwapPair pair, uint64_t xfgBlocks, uint64_t minimumBlocks) {
  const uint64_t xfgBlockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
  const uint64_t slowMs = maxMsPerBlock(pair);
  if (slowMs == 0 || xfgBlocks > std::numeric_limits<uint64_t>::max() / xfgBlockMs) return 0;
  const uint64_t windowMs = std::min<uint64_t>(xfgBlocks * xfgBlockMs / 2, NOTE_DEFAULT_COUNTER_LOCK_MS);
  return std::max<uint64_t>(windowMs / slowMs, minimumBlocks);
}

bool noteLockWindowBlocks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out) {
  const uint64_t confirmations = requiredConfirmations ? requiredConfirmations : 6;
  uint64_t claimable = 0;
  if (!minimumCounterpartyWindowBlocks(pair, confirmations, claimable) ||
      confirmations > std::numeric_limits<uint64_t>::max() - claimable)
    return false;
  out = claimable + confirmations;
  return true;
}

std::string notePairRefusal(SwapPair pair, uint64_t requiredConfirmations) {
  uint64_t blocks = 0;
  const uint64_t blockMs = maxMsPerBlock(pair);
  if (blockMs == 0 || !noteLockWindowBlocks(pair, requiredConfirmations, blocks))
    return "the pair's block times are unknown";
  if (blocks <= NOTE_MAX_COUNTER_LOCK_MS / blockMs) return "";
  const uint64_t tenthsOfHours = (blocks * blockMs + 359999) / 360000;
  return std::string(swapPairToString(pair)) + " needs a counterparty lock of " + std::to_string(blocks) +
         " blocks, up to " + std::to_string(tenthsOfHours / 10) + "." + std::to_string(tenthsOfHours % 10) +
         " hours, and a lock may run for at most 12";
}

std::string noteTimelockRefusal(SwapPair pair,
                                uint64_t requiredConfirmations,
                                uint64_t xfgCurrentHeight,
                                uint64_t xfgTimeoutHeight,
                                uint64_t ctrCurrentHeight,
                                uint64_t ctrTimeoutHeight,
                                uint32_t leadBlocks) {
  const uint64_t xfgBlockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
  const uint64_t fastMs = minMsPerBlock(pair);
  const uint64_t slowMs = maxMsPerBlock(pair);
  uint64_t window = 0;
  if (fastMs == 0 || slowMs == 0 || !noteLockWindowBlocks(pair, requiredConfirmations, window))
    return "the pair's block times are unknown";
  const uint64_t leadMs = static_cast<uint64_t>(leadBlocks) * xfgBlockMs;
  if (!timelockOrderingOk(pair, xfgCurrentHeight + leadBlocks, xfgTimeoutHeight, ctrCurrentHeight, ctrTimeoutHeight,
                          NOTE_LOCK_MARGIN_BLOCKS * CryptoNote::parameters::DIFFICULTY_TARGET))
    return "not enough time is left for a lock";
  if (ctrTimeoutHeight - ctrCurrentHeight > NOTE_MAX_COUNTER_LOCK_MS / slowMs)
    return "the counterparty lock would run for more than 12 hours";
  if (ctrTimeoutHeight - ctrCurrentHeight < window + (leadMs + fastMs - 1) / fastMs)
    return "the counterparty timeout leaves too few blocks to claim";
  return "";
}

} // namespace XfgSwap
