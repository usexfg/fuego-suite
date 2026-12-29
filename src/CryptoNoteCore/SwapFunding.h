// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// A swap seller sends the fee notes and then the escrow notes, in two
// transactions that share no input. Each total below is what input selection has
// to reach for one of them: the notes and the network fee set aside for it.
namespace CryptoNote {

class Currency;

uint64_t swapFundingTarget(const Currency& currency, const std::vector<uint64_t>& noteAmounts);

// The inputs that fit in one transaction at the ring size the sender asks for.
size_t maxXfgInputsPerTransaction(const Currency& currency);

// Indices of a set worth at least `feeTotal` that leaves at least `escrowTotal`
// in the rest, neither part needing more than `maxInputs`. The search is
// bounded, so an answer can be missed, never invented.
std::optional<std::vector<size_t>> divideForSwap(const std::vector<uint64_t>& amounts, uint64_t escrowTotal,
                                                 uint64_t feeTotal, size_t maxInputs = SIZE_MAX);

// Indices of the inputs for a payment of `needed`, from amounts already in
// random order, leaving at least `reserve` unselected. Their sum is below
// `needed` when no such set is found. More than `maxInputs` are chosen only when
// no smaller choice is found either.
std::vector<size_t> selectInputsLeaving(const std::vector<uint64_t>& amounts, uint64_t needed, uint64_t reserve,
                                        size_t maxInputs = SIZE_MAX);

struct SwapFundingOutputs {
  std::vector<uint64_t> spendable;
  std::vector<uint64_t> locked;
  // Everything not spendable yet, change still unconfirmed included.
  uint64_t pendingTotal = 0;
  uint64_t unconfirmedChange = 0;
  uint32_t waitBlocks = 0;
};

// Fragmented: the XFG is there, in pieces too small for one transaction.
enum class SwapFundingStatus { Ready, NeedsSplit, Locked, Insufficient, Fragmented };

const char* swapFundingStatusName(SwapFundingStatus status);

struct SwapSplit {
  uint64_t amount = 0;
  uint64_t fee = 0;
};

// The one own-address payment that lets `spendable` fund both transactions.
std::optional<SwapSplit> planSwapSplit(const Currency& currency, uint64_t spendable, uint64_t escrowTotal,
                                       uint64_t feeTotal);

struct SwapFundingReport {
  SwapFundingStatus status = SwapFundingStatus::Insufficient;
  uint64_t spendable = 0;
  uint64_t spendableOutputs = 0;
  uint64_t lockedAmount = 0;
  uint64_t splitFee = 0;
  uint64_t missingAmount = 0;
  uint32_t waitBlocks = 0;
};

SwapFundingReport assessSwapFunding(const Currency& currency, const SwapFundingOutputs& outputs,
                                    uint64_t escrowTotal, uint64_t feeTotal);

}
