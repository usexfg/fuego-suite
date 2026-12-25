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

#include "SwapDaemon/SwapFee.h"

#include <limits>

#include "CryptoNoteConfig.h"

namespace XfgSwap {

namespace {

uint64_t roundStep(uint64_t amount) {
  uint64_t step = 1;
  while (amount / step >= 100) step *= 10;
  return step < SWAP_NOTE_UNIT ? SWAP_NOTE_UNIT : step;
}

}  // namespace

uint64_t swapProtocolFee(uint64_t xfgAmount) {
  return xfgAmount / CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR * (2 * CryptoNote::parameters::SWAP_FEE_RATE_BPS) +
         xfgAmount % CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR * (2 * CryptoNote::parameters::SWAP_FEE_RATE_BPS) /
             CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR;
}

AtomicAmount counterChainFeePart(const AtomicAmount& ctrAmount) {
  const AtomicAmount divisor = CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR;
  const AtomicAmount rate = CryptoNote::parameters::SWAP_FEE_RATE_BPS;
  const AtomicAmount remainder = ctrAmount % divisor * rate;
  return ctrAmount / divisor * rate + remainder / divisor + (remainder % divisor != 0 ? 1 : 0);
}

bool counterChainLockAmount(const AtomicAmount& ctrAmount, AtomicAmount& total) {
  const AtomicAmount part = counterChainFeePart(ctrAmount);
  if (ctrAmount > (std::numeric_limits<AtomicAmount>::max)() - part) return false;
  total = ctrAmount + part;
  return true;
}

bool isRoundSwapAmount(uint64_t xfgAmount) {
  std::vector<uint64_t> notes;
  return xfgAmount != 0 && xfgAmount % roundStep(xfgAmount) == 0 && planSwapNotes(xfgAmount, notes);
}

void nearestRoundSwapAmounts(uint64_t xfgAmount, uint64_t& below, uint64_t& above) {
  if (xfgAmount > maxSwapAmount()) {
    below = maxSwapAmount();
    above = 0;
    return;
  }
  const uint64_t step = roundStep(xfgAmount);
  below = xfgAmount - xfgAmount % step;
  if (below == xfgAmount) below = below >= step ? below - roundStep(below - 1) : 0;
  above = xfgAmount - xfgAmount % step;
  above += step;
  while (below != 0 && !isRoundSwapAmount(below)) below -= roundStep(below - 1);
  while (above <= maxSwapAmount() && !isRoundSwapAmount(above)) above += roundStep(above);
  if (above > maxSwapAmount()) above = 0;
}

std::string swapAmountRefusal(uint64_t xfgAmount, uint64_t claimFeeFloor) {
  uint64_t below = 0;
  uint64_t above = 0;
  if (xfgAmount > maxSwapAmount()) {
    return "A swap amount is at most " + std::to_string(maxSwapAmount()) + " atomic units; " +
           std::to_string(xfgAmount) + " is above that";
  }
  if (!isRoundSwapAmount(xfgAmount)) {
    nearestRoundSwapAmounts(xfgAmount, below, above);
    return "A swap amount has at most two significant digits; " + std::to_string(xfgAmount) +
           " atomic units does not. Nearest allowed amounts: " +
           (below == 0 ? "none below" : std::to_string(below) + " below") + ", " +
           (above == 0 ? "none above" : std::to_string(above) + " above");
  }
  if (xfgAmount <= claimFeeFloor) {
    return "A swap of " + std::to_string(xfgAmount) + " atomic units cannot pay the " +
           std::to_string(claimFeeFloor) + " network fee of its claim";
  }
  return "";
}

}  // namespace XfgSwap
