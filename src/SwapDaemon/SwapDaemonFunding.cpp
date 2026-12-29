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

// Whether the seller's wallet can send both fundings of a swap, asked before a
// swap is saved or announced.

#include "SwapDaemon/SwapDaemon.h"

#include <algorithm>

#include "Common/StringTools.h"
#include "SwapDaemon/SwapFee.h"
#include "SwapDaemon/SwapNoteEscrow.h"

using namespace Logging;

namespace XfgSwap {

namespace {

const std::chrono::seconds OFFER_FUNDING_CACHE{30};

template <typename T>
bool unset(const T& value) {
  const T empty{};
  return std::memcmp(&value, &empty, sizeof(T)) == 0;
}

std::string describeRefusal(const CryptoNote::SwapFundingReport& report) {
  switch (report.status) {
    case CryptoNote::SwapFundingStatus::NeedsSplit:
      return "the XFG outputs cannot fund both the swap and its fee; a split costing up to " +
             std::to_string(report.splitFee) + " atomic XFG is needed (split_swap_outputs)";
    case CryptoNote::SwapFundingStatus::Locked:
      return "XFG is still confirming, about " + std::to_string(report.waitBlocks) + " blocks left";
    case CryptoNote::SwapFundingStatus::Insufficient:
      return "not enough XFG: " + std::to_string(report.missingAmount) + " atomic XFG more is needed";
    case CryptoNote::SwapFundingStatus::Fragmented:
      return "the XFG is in too many small pieces to send in one transaction; combine small notes first "
             "(the wallet's optimize command), then try again";
    case CryptoNote::SwapFundingStatus::Ready:
      break;
  }
  return "";
}

}

// The new swap, plus every other swap this seller has saved and not yet funded.
bool SwapDaemon::swapFundingTotals(uint64_t xfgAmount, const std::string& swapId, SwapFundingTotals& totals) {
  totals = SwapFundingTotals{};
  auto add = [this](uint64_t amount, bool escrow, bool fee, SwapFundingTotals& into) {
    std::vector<uint64_t> escrowNotes, feeNotes;
    if (!planSwapNotes(amount, escrowNotes) ||
        !planSwapFeeNotes(swapProtocolFee(amount), CryptoNote::parameters::MINIMUM_FEE_8KH, feeNotes)) {
      return false;
    }
    if (escrow) into.escrow += CryptoNote::swapFundingTarget(m_currency, escrowNotes);
    if (fee) into.fee += CryptoNote::swapFundingTarget(m_currency, feeNotes);
    return true;
  };
  // A saved sale named here has only what it has not sent left to fund.
  SwapStateMachine named;
  bool escrow = true, fee = true;
  if (!swapId.empty() && m_db.loadSwap(swapId, named)) {
    escrow = unset(named.params().escrowTxHash) && named.params().noteEscrow.fundingIntentHeight == 0;
    fee = unset(named.params().noteEscrow.feeFundingTxHash) && named.params().noteEscrow.feeFundingIntentHeight == 0;
  }
  if (!add(xfgAmount, escrow, fee, totals)) return false;
  // A sale whose refund height has come can never be funded, so it holds nothing back.
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) height = 0;
  for (const std::string& id : m_db.listSwaps()) {
    SwapStateMachine saved;
    if (id == swapId || !m_db.loadSwap(id, saved) || saved.isTerminal()) continue;
    const SwapParams& params = saved.params();
    if (params.role != SwapRole::BOB || params.escrowFormat != EscrowFormat::NOTE_SPLIT) continue;
    const NoteEscrowRecord& record = params.noteEscrow;
    if (record.cooperativeRefundRequested) continue;
    if (params.xfgTimeoutHeight != 0 && height >= params.xfgTimeoutHeight) continue;
    add(params.xfgAmount, unset(params.escrowTxHash) && record.fundingIntentHeight == 0,
        unset(record.feeFundingTxHash) && record.feeFundingIntentHeight == 0, totals);
    totals.savedSales.push_back(id);
  }
  return true;
}

SwapDaemon::SwapFundingState SwapDaemon::checkSwapFunding(uint64_t xfgAmount, const std::string& swapId) {
  SwapFundingState state;
  state.xfgAmount = xfgAmount;
  state.swapId = swapId;
  SwapFundingTotals totals;
  if (!swapFundingTotals(xfgAmount, swapId, totals)) {
    state.refusal = "the swap amount cannot be split into notes";
    return state;
  }
  if (!m_rpc.swapFundingCheck(totals.escrow, totals.fee, state.report)) {
    state.refusal = "the wallet did not answer swap_funding_check; check that the wallet RPC is running and up to date";
    return state;
  }
  state.answered = true;
  state.refusal = describeRefusal(state.report);
  // The wallet is asked for all of them at once, so a refusal may be their doing.
  if (!state.ready() && !totals.savedSales.empty()) {
    state.refusal += ". The amounts asked for include these saved sales, not yet funded:";
    for (const std::string& id : totals.savedSales) state.refusal += " " + id;
  }
  return state;
}

// For the offer tick, which may ask the wallet no more often than the balance check does.
bool SwapDaemon::offerCanBeFunded(uint64_t xfgAmount) {
  const auto now = std::chrono::steady_clock::now();
  bool wasFundable = true;
  {
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    const auto cached = m_offerFunding.find(xfgAmount);
    if (cached != m_offerFunding.end()) {
      if (now - cached->second.checkedAt < OFFER_FUNDING_CACHE) return cached->second.fundable;
      wasFundable = cached->second.fundable;
    }
  }
  const SwapFundingState state = checkSwapFunding(xfgAmount, "");
  if (wasFundable && !state.ready()) {
    m_logger(WARNING) << "Offer of " << xfgAmount << " atomic XFG held back: " << state.refusal;
  }
  std::lock_guard<std::mutex> lock(m_readinessMutex);
  m_offerFunding[xfgAmount] = OfferFundingCache{now, state.ready()};
  return state.ready();
}

void SwapDaemon::reportFundingStall(const SwapParams& params) {
  const SwapFundingState state = checkSwapFunding(params.xfgAmount, params.swapId);
  const int reason = state.answered ? static_cast<int>(state.report.status) : -1;
  const auto last = m_fundingStalls.find(params.swapId);
  if (last != m_fundingStalls.end() && last->second == reason) return;
  m_fundingStalls[params.swapId] = reason;
  std::string why = state.ready() ? "its outputs can fund it, see the wallet's log for the reason" : state.refusal;
  if (state.answered && state.report.status == CryptoNote::SwapFundingStatus::NeedsSplit) {
    why += ". To split them: xfg-swapd split-outputs " + params.swapId;
  }
  m_logger(ERROR) << "Swap " << params.swapId << ": the wallet sent no funding and will be asked again: " << why;
}

bool SwapDaemon::splitSwapOutputs(uint64_t xfgAmount, const std::string& swapId, uint64_t maxFee,
                                  std::string& txHash, uint64_t& fee, std::string& error, bool* mayHaveBeenSent,
                                  uint64_t* neededFee) {
  if (mayHaveBeenSent) *mayHaveBeenSent = false;
  // Two processes must not split for the same sale at once.
  std::lock_guard<SwapLock> sale(m_saleMutex);
  SwapFundingTotals totals;
  if (!swapFundingTotals(xfgAmount, swapId, totals)) {
    error = "the swap amount cannot be split into notes";
    return false;
  }
  bool open = false;
  if (!m_rpc.splitForSwap(totals.escrow, totals.fee, maxFee, txHash, fee, error, open, neededFee)) {
    if (mayHaveBeenSent) *mayHaveBeenSent = open;
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    m_offerFunding.clear();
  }
  m_logger(INFO) << "Outputs split for a swap, transaction " << txHash;
  return true;
}

}
