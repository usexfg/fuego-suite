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

namespace XfgSwap {

// Safety margin: XFG refund window must outlast counterparty by at least this.
constexpr uint64_t DEFAULT_SAFETY_MARGIN_SEC = 3600;
// XFG confirmations an escrow funding tx needs before the counterparty coin is
// locked against it. The daemon already waits for 6 XFG confirmations before it
// acts on a confirmed XFG claim; the lock is the more exposed step (a reorg
// after it strands the locker's coin behind a vanished escrow), so it uses the
// same depth: 6 blocks at the 480 s target is 48 minutes of work Bob must
// redo to reverse it.
constexpr uint32_t XFG_ESCROW_LOCK_CONFIRMATIONS = 6;
constexpr uint64_t MIN_CLAIM_RUNWAY_MS = 3600ULL * 1000ULL;
constexpr uint64_t MIN_CLAIM_RUNWAY_BLOCKS = 30;

// Conservative block-interval bounds in milliseconds.  The minimum is used
// when converting a required claim runway into blocks; the maximum is used
// when proving the counterparty deadline fits inside the XFG deadline.
uint64_t minMsPerBlock(SwapPair pair);
uint64_t maxMsPerBlock(SwapPair pair);

// Fastest sustained XFG block interval the difficulty algorithm treats as
// plausible: LWMA-1 clamps each solve time to at least DIFFICULTY_TARGET / 3.
uint64_t xfgMinMsPerBlock();

// How far the XFG refund deadline must outlast the counterparty timeout: the longer of the fixed
// DEFAULT_SAFETY_MARGIN_SEC and the time Bob's counterparty claim needs to reach
// requiredConfirmations at that chain's slowest block interval, plus the XFG confirmations
// Alice then waits for at the fastest plausible XFG interval. Saturates at UINT64_MAX when the
// product overflows, which timelockOrderingOk refuses.
uint64_t timelockMarginSec(SwapPair pair, uint64_t requiredConfirmations);

// Wall-clock seconds the escrow lock confirmations take at the fastest
// plausible XFG block interval.
uint64_t xfgEscrowLockDepthSec();

// Compatibility name for the ordering-side (maximum) estimate.
uint64_t msPerBlock(SwapPair pair);

// Number of blocks needed to cover at least one hour at the fastest catalog
// bound, never fewer than 30. Returns 0 for invalid catalog metadata.
uint64_t claimRunwayBlocks(SwapPair pair);

// Adds required confirmations to claimRunwayBlocks with overflow checking.
bool minimumCounterpartyWindowBlocks(SwapPair pair,
                                     uint64_t requiredConfirmations,
                                     uint64_t& out);

// True when the counterparty timeout leaves the required confirmations plus the
// one-hour claim runway, measured at the fastest counterparty block interval.
bool counterpartyWindowSufficient(SwapPair pair,
                                  uint64_t requiredConfirmations,
                                  uint64_t ctrCurrentHeight,
                                  uint64_t ctrTimeoutHeight);

// Returns true if the XFG refund window (xfgTimeoutH - xfgCurH) at the fastest
// plausible XFG block interval outlasts the counterparty timeout by at least marginSec wall-clock seconds.
// Both current heights and timeout heights must be passed in native units.
bool timelockOrderingOk(SwapPair pair,
                        uint64_t xfgCurrentHeight,
                        uint64_t xfgTimeoutHeight,
                        uint64_t ctrCurrentHeight,
                        uint64_t ctrTimeoutHeight,
                        uint64_t marginSec = DEFAULT_SAFETY_MARGIN_SEC);

} // namespace XfgSwap
