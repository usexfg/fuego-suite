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

#include <cstdint>
#include <string>

#include "SwapDaemon/SwapTypes.h"

namespace XfgSwap {

uint64_t swapProtocolFee(uint64_t xfgAmount);

AtomicAmount counterChainFeePart(const AtomicAmount& ctrAmount);
bool counterChainLockAmount(const AtomicAmount& ctrAmount, AtomicAmount& total);

bool isRoundSwapAmount(uint64_t xfgAmount);
void nearestRoundSwapAmounts(uint64_t xfgAmount, uint64_t& below, uint64_t& above);
std::string swapAmountRefusal(uint64_t xfgAmount, uint64_t claimFeeFloor);

}  // namespace XfgSwap
