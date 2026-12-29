// Copyright (c) 2017-2026 Fuego Developers
//
// Wall-clock cross-chain timelock comparator.
// XFG block timing is DIFFICULTY_TARGET seconds (see CryptoNoteConfig.h);
// counterparty chains vary.
// The safety invariant: XFG refund window must outlast the
// counterparty deadline by a safety margin in wall-clock time.
//
// A counterparty deadline is counted in ticks of the pair's deadline clock:
// one second of unix time on EVM chains, one block (or slot) elsewhere.

#pragma once

#include "SwapTypes.h"
#include <cstdint>
#include <string>

namespace XfgSwap {

// Safety margin: XFG refund window must outlast counterparty by at least this.
constexpr uint64_t DEFAULT_SAFETY_MARGIN_SEC = 3600;
constexpr uint64_t MIN_CLAIM_RUNWAY_MS = 3600ULL * 1000ULL;
constexpr uint64_t MIN_CLAIM_RUNWAY_HEIGHT_TICKS = 30;
// An Arbitrum sequencer may set block time up to one hour ahead.
constexpr uint64_t MIN_UNIX_CLAIM_RUNWAY_MS = 2ULL * 3600ULL * 1000ULL;
// How far an EVM node's latest block time may sit from the local clock.
constexpr uint64_t EVM_MAX_CLOCK_SKEW_SECONDS = 600;
// Seconds an EVM transaction may take to be covered by the "finalized" tag.
constexpr uint64_t EVM_FINALITY_ALLOWANCE_SECONDS = 3600;

enum class DeadlineClock { ChainHeight, UnixTime };

constexpr DeadlineClock deadlineClock(SwapPair pair) {
  return isEvmPair(pair) ? DeadlineClock::UnixTime : DeadlineClock::ChainHeight;
}

inline const char* deadlineClockName(SwapPair pair) {
  return deadlineClock(pair) == DeadlineClock::UnixTime ? "unix" : "height";
}

// A note escrow lock needs this much XFG time left beyond the counterparty
// timeout, and the seller claims the counterparty leg only while at least this
// many XFG blocks remain.
constexpr uint64_t NOTE_LOCK_MARGIN_BLOCKS = 120;
// The buyer's claims after the first are sent within this many XFG blocks.
constexpr uint32_t NOTE_CLAIM_SPREAD_BLOCKS = 12;
// XFG refund height a seller gets without naming one, in blocks from now.
constexpr uint32_t NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS = 210;
// Longest a counterparty lock may still have to run when it is made, counted at
// the pair's slowest catalog block time.
constexpr uint64_t NOTE_MAX_COUNTER_LOCK_MS = 12ULL * 3600ULL * 1000ULL;
constexpr uint64_t NOTE_DEFAULT_COUNTER_LOCK_MS = 10ULL * 3600ULL * 1000ULL;

// Conservative block-interval bounds of the catalog, in milliseconds.
uint64_t minMsPerBlock(SwapPair pair);
uint64_t maxMsPerBlock(SwapPair pair);

// Length of one deadline tick. The minimum is used when converting a required
// claim runway into ticks; the maximum when proving the counterparty deadline
// fits inside the XFG deadline.
uint64_t minMsPerTick(SwapPair pair);
uint64_t maxMsPerTick(SwapPair pair);

// Ticks covering the minimum claim runway at the fastest bound, never fewer
// than 30. Returns 0 for invalid catalog metadata.
uint64_t claimRunwayTicks(SwapPair pair);

// Ticks a counterparty transaction may need to become final: the confirmations
// the swap asks for, or on EVM the finality allowance.
bool finalityTicks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out);

// finalityTicks plus claimRunwayTicks with overflow checking.
bool minimumCounterpartyWindowTicks(SwapPair pair,
                                    uint64_t requiredConfirmations,
                                    uint64_t& out);

// Returns true if the XFG refund window (xfgTimeoutH - xfgCurH)*DIFFICULTY_TARGET
// outlasts the counterparty deadline by at least marginSec wall-clock seconds.
// XFG values are block heights; counterparty values are deadline clock ticks.
bool timelockOrderingOk(SwapPair pair,
                        uint64_t xfgCurrentHeight,
                        uint64_t xfgTimeoutHeight,
                        uint64_t ctrNow,
                        uint64_t ctrDeadline,
                        uint64_t marginSec = DEFAULT_SAFETY_MARGIN_SEC);

// Length of the lock a seller gets without naming a deadline: half the XFG
// window, at most NOTE_DEFAULT_COUNTER_LOCK_MS, and never fewer than
// minimumTicks. Returns 0 for invalid catalog metadata.
uint64_t defaultCounterLockTicks(SwapPair pair, uint64_t xfgBlocks, uint64_t minimumTicks);

// Empty when the pair's shortest claimable window fits the longest lock allowed.
std::string notePairRefusal(SwapPair pair, uint64_t requiredConfirmations);

// Ticks a counterparty lock must still have to run when it is made: what the
// claimer asks before claiming, plus the time the lock takes to become final.
bool noteLockWindowTicks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out);

// Empty when a counterparty lock made now, and one made any time within the next
// leadBlocks XFG blocks, satisfies every bound above.
std::string noteTimelockRefusal(SwapPair pair,
                                uint64_t requiredConfirmations,
                                uint64_t xfgCurrentHeight,
                                uint64_t xfgTimeoutHeight,
                                uint64_t ctrNow,
                                uint64_t ctrDeadline,
                                uint32_t leadBlocks = 0);

} // namespace XfgSwap
