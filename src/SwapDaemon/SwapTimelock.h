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
// XFG confirmations the escrow funding needs before the rings are built and before Alice locks.
constexpr uint32_t XFG_ESCROW_LOCK_CONFIRMATIONS = 10;
// Alice claims without waiting for counterparty confirmations once this few blocks are left.
constexpr uint32_t XFG_URGENT_CLAIM_BLOCKS = 12;
// The operator may give up on a funding attempt nobody can find after this many XFG blocks.
constexpr uint32_t FUNDING_ATTEMPT_EXPIRY_BLOCKS = 180;
// Time between initiating and locking that the automatic counterparty window leaves room for.
constexpr uint64_t SWAP_SETUP_ALLOWANCE_SEC = 14400;
// A node whose newest block is older than this is stalled or still syncing: an escrow it shows
// as unspent may already be refunded.
constexpr uint64_t MAX_TIP_AGE_SEC = DEFAULT_SAFETY_MARGIN_SEC;
constexpr uint64_t MIN_XFG_WINDOW_BLOCKS = 180;
// Seven days at the 480 s target. No pair may tie up XFG for longer.
constexpr uint64_t MAX_XFG_WINDOW_BLOCKS = 1260;
constexpr uint64_t MIN_CLAIM_RUNWAY_MS = 3600ULL * 1000ULL;
constexpr uint64_t MIN_CLAIM_RUNWAY_BLOCKS = 30;

// Conservative block-interval bounds in milliseconds.  The minimum is used
// when converting a required claim runway into blocks; the maximum is used
// when proving the counterparty deadline fits inside the XFG deadline. UTXO chains
// count at twice the catalog maximum: proof-of-work intervals run long.
uint64_t minMsPerBlock(SwapPair pair);
uint64_t maxMsPerBlock(SwapPair pair);

// Fastest sustained XFG block interval: the difficulty algorithm clamps each solve
// time to at least DIFFICULTY_TARGET / 3.
uint64_t xfgMinMsPerBlock();

// How far the XFG refund deadline must outlast the counterparty timeout: the claim's
// confirmations at the slowest interval plus the escrow lock depth at the fastest XFG
// interval, never under DEFAULT_SAFETY_MARGIN_SEC. Saturates at UINT64_MAX.
uint64_t timelockMarginSec(SwapPair pair, uint64_t requiredConfirmations);

// Compatibility name for the ordering-side (maximum) estimate.
uint64_t msPerBlock(SwapPair pair);

// Number of blocks needed to cover at least one hour at the fastest catalog
// bound, never fewer than 30. Returns 0 for invalid catalog metadata.
uint64_t claimRunwayBlocks(SwapPair pair);

// Adds required confirmations to claimRunwayBlocks with overflow checking.
bool minimumCounterpartyWindowBlocks(SwapPair pair,
                                     uint64_t requiredConfirmations,
                                     uint64_t& out);

// True when the counterparty timeout still leaves the minimum window.
bool counterpartyWindowSufficient(SwapPair pair,
                                  uint64_t requiredConfirmations,
                                  uint64_t ctrCurrentHeight,
                                  uint64_t ctrTimeoutHeight);

// The minimum counterparty window plus SWAP_SETUP_ALLOWANCE_SEC at the fastest interval.
bool automaticCounterpartyWindowBlocks(SwapPair pair,
                                       uint64_t requiredConfirmations,
                                       uint64_t& out);

// The smallest XFG window that outlasts the given counterparty window by timelockMarginSec.
bool minimumXfgWindowBlocks(SwapPair pair,
                            uint64_t requiredConfirmations,
                            uint64_t ctrWindowBlocks,
                            uint64_t& out);

// The smallest XFG window, never under MIN_XFG_WINDOW_BLOCKS, that outlasts the given
// counterparty window by timelockMarginSec.
bool automaticXfgWindowBlocks(SwapPair pair,
                              uint64_t requiredConfirmations,
                              uint64_t ctrWindowBlocks,
                              uint64_t& out);

// True when the XFG refund height is ahead by at most MAX_XFG_WINDOW_BLOCKS.
bool xfgWindowWithinLimit(uint64_t xfgCurrentHeight, uint64_t xfgTimeoutHeight);

// Returns true if the XFG refund window at the fastest XFG interval outlasts the
// counterparty timeout by at least marginSec wall-clock seconds.
// Both current heights and timeout heights must be passed in native units.
bool timelockOrderingOk(SwapPair pair,
                        uint64_t xfgCurrentHeight,
                        uint64_t xfgTimeoutHeight,
                        uint64_t ctrCurrentHeight,
                        uint64_t ctrTimeoutHeight,
                        uint64_t marginSec = DEFAULT_SAFETY_MARGIN_SEC);

} // namespace XfgSwap
