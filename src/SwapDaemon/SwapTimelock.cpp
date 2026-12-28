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

uint64_t minMsPerTick(SwapPair pair) {
  return deadlineClock(pair) == DeadlineClock::UnixTime ? 1000 : minMsPerBlock(pair);
}

uint64_t maxMsPerTick(SwapPair pair) {
  return deadlineClock(pair) == DeadlineClock::UnixTime ? 1000 : maxMsPerBlock(pair);
}

uint64_t claimRunwayTicks(SwapPair pair) {
  const uint64_t minTickMs = minMsPerTick(pair);
  if (minTickMs == 0) return 0;
  uint64_t ticks = MIN_CLAIM_RUNWAY_MS / minTickMs;
  if (MIN_CLAIM_RUNWAY_MS % minTickMs != 0) ++ticks;
  return ticks < MIN_CLAIM_RUNWAY_HEIGHT_TICKS ? MIN_CLAIM_RUNWAY_HEIGHT_TICKS : ticks;
}

bool finalityTicks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out) {
  if (deadlineClock(pair) == DeadlineClock::ChainHeight) {
    out = requiredConfirmations;
    return true;
  }
  const uint64_t blockMs = maxMsPerBlock(pair);
  if (blockMs == 0 || requiredConfirmations > (std::numeric_limits<uint64_t>::max() - 999) / blockMs) return false;
  out = (requiredConfirmations * blockMs + 999) / 1000;
  return true;
}

bool minimumCounterpartyWindowTicks(SwapPair pair,
                                    uint64_t requiredConfirmations,
                                    uint64_t& out) {
  const uint64_t runway = claimRunwayTicks(pair);
  uint64_t finality = 0;
  if (runway == 0 || !finalityTicks(pair, requiredConfirmations, finality) ||
      finality > std::numeric_limits<uint64_t>::max() - runway) {
    return false;
  }
  out = finality + runway;
  return true;
}

bool timelockOrderingOk(SwapPair pair,
                        uint64_t xfgCurrentHeight,
                        uint64_t xfgTimeoutHeight,
                        uint64_t ctrNow,
                        uint64_t ctrDeadline,
                        uint64_t marginSec) {
  // Guard underflow
  if (xfgTimeoutHeight <= xfgCurrentHeight ||
      ctrDeadline <= ctrNow) {
    return false;
  }

  const uint64_t xfgBlocks = xfgTimeoutHeight - xfgCurrentHeight;
  const uint64_t xfgBlockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
  const uint64_t ctrTicks = ctrDeadline - ctrNow;
  const uint64_t ctrTickMs = maxMsPerTick(pair);
  if (xfgBlockMs == 0 || ctrTickMs == 0) return false;

  const uint64_t max = std::numeric_limits<uint64_t>::max();
  if (xfgBlocks > max / xfgBlockMs ||
      ctrTicks > max / ctrTickMs ||
      marginSec > max / 1000ULL) {
    return false;
  }
  const uint64_t xfgDeadlineMs = xfgBlocks * xfgBlockMs;
  const uint64_t ctrDeadlineMs = ctrTicks * ctrTickMs;
  const uint64_t marginMs = marginSec * 1000ULL;
  if (ctrDeadlineMs > max - marginMs) return false;

  return xfgDeadlineMs >= ctrDeadlineMs + marginMs;
}

uint64_t defaultCounterLockTicks(SwapPair pair, uint64_t xfgBlocks, uint64_t minimumTicks) {
  const uint64_t xfgBlockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
  const uint64_t slowMs = maxMsPerTick(pair);
  if (slowMs == 0 || xfgBlocks > std::numeric_limits<uint64_t>::max() / xfgBlockMs) return 0;
  const uint64_t windowMs = std::min<uint64_t>(xfgBlocks * xfgBlockMs / 2, NOTE_DEFAULT_COUNTER_LOCK_MS);
  return std::max<uint64_t>(windowMs / slowMs, minimumTicks);
}

bool noteLockWindowTicks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out) {
  const uint64_t confirmations = requiredConfirmations ? requiredConfirmations : 6;
  uint64_t claimable = 0;
  uint64_t finality = 0;
  if (!minimumCounterpartyWindowTicks(pair, confirmations, claimable) ||
      !finalityTicks(pair, confirmations, finality) ||
      finality > std::numeric_limits<uint64_t>::max() - claimable)
    return false;
  out = claimable + finality;
  return true;
}

std::string notePairRefusal(SwapPair pair, uint64_t requiredConfirmations) {
  uint64_t ticks = 0;
  const uint64_t tickMs = maxMsPerTick(pair);
  if (tickMs == 0 || !noteLockWindowTicks(pair, requiredConfirmations, ticks))
    return "the pair's block times are unknown";
  if (ticks <= NOTE_MAX_COUNTER_LOCK_MS / tickMs) return "";
  const uint64_t tenthsOfHours = (ticks * tickMs + 359999) / 360000;
  const char* unit = deadlineClock(pair) == DeadlineClock::UnixTime ? " seconds" : " blocks";
  return std::string(swapPairToString(pair)) + " needs a counterparty lock of " + std::to_string(ticks) + unit +
         ", up to " + std::to_string(tenthsOfHours / 10) + "." + std::to_string(tenthsOfHours % 10) +
         " hours, and a lock may run for at most 12";
}

std::string noteTimelockRefusal(SwapPair pair,
                                uint64_t requiredConfirmations,
                                uint64_t xfgCurrentHeight,
                                uint64_t xfgTimeoutHeight,
                                uint64_t ctrNow,
                                uint64_t ctrDeadline,
                                uint32_t leadBlocks) {
  const uint64_t xfgBlockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
  const uint64_t fastMs = minMsPerTick(pair);
  const uint64_t slowMs = maxMsPerTick(pair);
  uint64_t window = 0;
  if (fastMs == 0 || slowMs == 0 || !noteLockWindowTicks(pair, requiredConfirmations, window))
    return "the pair's block times are unknown";
  const uint64_t leadMs = static_cast<uint64_t>(leadBlocks) * xfgBlockMs;
  if (!timelockOrderingOk(pair, xfgCurrentHeight + leadBlocks, xfgTimeoutHeight, ctrNow, ctrDeadline,
                          NOTE_LOCK_MARGIN_BLOCKS * CryptoNote::parameters::DIFFICULTY_TARGET))
    return "not enough time is left for a lock";
  if (ctrDeadline - ctrNow > NOTE_MAX_COUNTER_LOCK_MS / slowMs)
    return "the counterparty lock would run for more than 12 hours";
  if (ctrDeadline - ctrNow < window + (leadMs + fastMs - 1) / fastMs)
    return "the counterparty deadline leaves too little time to claim";
  return "";
}

} // namespace XfgSwap
