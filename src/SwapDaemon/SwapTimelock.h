// Copyright (c) 2017-2026 Fuego Developers
//
// Wall-clock cross-chain timelock comparator.
// XFG block timing is DIFFICULTY_TARGET seconds (see CryptoNoteConfig.h);
// counterparty chains vary.
// The safety invariant: XFG refund window must outlast the
// counterparty timeout by a safety margin in wall-clock time.

#pragma once

#include "SwapTypes.h"
#include <cstdint>
#include <string>

namespace XfgSwap {

// Safety margin: XFG refund window must outlast counterparty by at least this.
constexpr uint64_t DEFAULT_SAFETY_MARGIN_SEC = 3600;
constexpr uint64_t MIN_CLAIM_RUNWAY_MS = 3600ULL * 1000ULL;
constexpr uint64_t MIN_CLAIM_RUNWAY_BLOCKS = 30;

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

// Conservative block-interval bounds in milliseconds.  The minimum is used
// when converting a required claim runway into blocks; the maximum is used
// when proving the counterparty deadline fits inside the XFG deadline.
uint64_t minMsPerBlock(SwapPair pair);
uint64_t maxMsPerBlock(SwapPair pair);

// Compatibility name for the ordering-side (maximum) estimate.
uint64_t msPerBlock(SwapPair pair);

// Number of blocks needed to cover at least one hour at the fastest catalog
// bound, never fewer than 30. Returns 0 for invalid catalog metadata.
uint64_t claimRunwayBlocks(SwapPair pair);

// Adds required confirmations to claimRunwayBlocks with overflow checking.
bool minimumCounterpartyWindowBlocks(SwapPair pair,
                                     uint64_t requiredConfirmations,
                                     uint64_t& out);

// Returns true if the XFG refund window (xfgTimeoutH - xfgCurH)*DIFFICULTY_TARGET
// outlasts the counterparty timeout by at least marginSec wall-clock seconds.
// Both current heights and timeout heights must be passed in native units.
bool timelockOrderingOk(SwapPair pair,
                        uint64_t xfgCurrentHeight,
                        uint64_t xfgTimeoutHeight,
                        uint64_t ctrCurrentHeight,
                        uint64_t ctrTimeoutHeight,
                        uint64_t marginSec = DEFAULT_SAFETY_MARGIN_SEC);

// Counterparty blocks of the lock a seller gets without naming a timeout: half
// the XFG window, at most NOTE_DEFAULT_COUNTER_LOCK_MS, and never fewer than
// minimumBlocks. Returns 0 for invalid catalog metadata.
uint64_t defaultCounterLockBlocks(SwapPair pair, uint64_t xfgBlocks, uint64_t minimumBlocks);

// Empty when the pair's shortest claimable window fits the longest lock allowed.
std::string notePairRefusal(SwapPair pair, uint64_t requiredConfirmations);

// Blocks a counterparty lock must still have to run when it is made: what the
// claimer asks before claiming, plus the lock's own confirmations.
bool noteLockWindowBlocks(SwapPair pair, uint64_t requiredConfirmations, uint64_t& out);

// Empty when a counterparty lock made now, and one made any time within the next
// leadBlocks XFG blocks, satisfies every bound above.
std::string noteTimelockRefusal(SwapPair pair,
                                uint64_t requiredConfirmations,
                                uint64_t xfgCurrentHeight,
                                uint64_t xfgTimeoutHeight,
                                uint64_t ctrCurrentHeight,
                                uint64_t ctrTimeoutHeight,
                                uint32_t leadBlocks = 0);

} // namespace XfgSwap
