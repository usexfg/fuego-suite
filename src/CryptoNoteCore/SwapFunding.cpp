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

#include "SwapFunding.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_map>

#include "../CryptoNoteConfig.h"
#include "Currency.h"
#include "NoteDenominations.h"
#include "WalletOutputs.h"

namespace CryptoNote {

namespace {

constexpr size_t EXHAUSTIVE_OUTPUTS = 64;
constexpr size_t SEARCH_STEPS = 200000;
constexpr size_t MAX_SPLIT_NOTES = 32;
// Room for the outputs of a funding or a split, its change included.
constexpr size_t OUTPUTS_ALLOWED_FOR = 64;

uint64_t saturatingAdd(uint64_t a, uint64_t b) {
  return b > std::numeric_limits<uint64_t>::max() - a ? std::numeric_limits<uint64_t>::max() : a + b;
}

uint64_t saturatingSum(const std::vector<uint64_t>& amounts) {
  return std::accumulate(amounts.begin(), amounts.end(), uint64_t{0}, saturatingAdd);
}

struct Division {
  const std::vector<uint64_t>& amounts;
  const uint64_t escrowTotal;
  const uint64_t feeTotal;
  const size_t maxInputs;
  std::vector<size_t> order;
  std::vector<uint64_t> remaining;
  std::vector<size_t> chosen;
  size_t steps = SEARCH_STEPS;

  Division(const std::vector<uint64_t>& amounts, uint64_t escrowTotal, uint64_t feeTotal, size_t maxInputs)
      : amounts(amounts), escrowTotal(escrowTotal), feeTotal(feeTotal), maxInputs(maxInputs), order(amounts.size()),
        remaining(amounts.size() + 1, 0) {
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return amounts[a] > amounts[b]; });
    for (size_t i = order.size(); i > 0; --i) remaining[i - 1] = saturatingAdd(remaining[i], amounts[order[i - 1]]);
  }

  // Takes outputs in the given order until the fee part is covered.
  bool accumulate(const std::vector<size_t>& sequence) {
    chosen.clear();
    uint64_t taken = 0;
    std::vector<char> used(amounts.size(), 0);
    for (size_t index : sequence) {
      if (taken >= feeTotal) break;
      taken = saturatingAdd(taken, amounts[index]);
      used[index] = 1;
      chosen.push_back(index);
    }
    uint64_t left = 0;
    size_t counted = 0;
    for (size_t index : order) {
      if (used[index] || counted == maxInputs) continue;
      left = saturatingAdd(left, amounts[index]);
      ++counted;
    }
    return taken >= feeTotal && chosen.size() <= maxInputs && left >= escrowTotal;
  }

  bool search(size_t i, uint64_t taken, uint64_t left) {
    if (taken >= feeTotal) return saturatingAdd(left, remaining[i]) >= escrowTotal;
    if (i == order.size() || steps == 0 || chosen.size() >= maxInputs) return false;
    --steps;
    if (saturatingAdd(taken, remaining[i]) < feeTotal || saturatingAdd(left, remaining[i]) < escrowTotal) return false;
    const uint64_t amount = amounts[order[i]];
    chosen.push_back(order[i]);
    if (search(i + 1, saturatingAdd(taken, amount), left)) return true;
    chosen.pop_back();
    size_t next = i;
    while (next < order.size() && amounts[order[next]] == amount) left = saturatingAdd(left, amounts[order[next++]]);
    return search(next, taken, left);
  }
};

}

uint64_t swapFundingTarget(const Currency& currency, const std::vector<uint64_t>& noteAmounts) {
  return saturatingAdd(saturatingSum(noteAmounts),
                       xfgFeeToReserve(currency, noteAmounts.size(), currency.minimumFee(), BLOCK_MAJOR_VERSION_11));
}

size_t maxXfgInputsPerTransaction(const Currency& currency) {
  return currency.getApproximateMaximumInputCount(currency.transactionMaxSize(), OUTPUTS_ALLOWED_FOR,
                                                  currency.maxMixin());
}

std::optional<std::vector<size_t>> divideForSwap(const std::vector<uint64_t>& amounts, uint64_t escrowTotal,
                                                 uint64_t feeTotal, size_t maxInputs) {
  Division division(amounts, escrowTotal, feeTotal, maxInputs);
  std::vector<size_t> ascending(division.order.rbegin(), division.order.rend());
  if (division.accumulate(ascending) || division.accumulate(division.order)) return division.chosen;
  for (size_t index : ascending) {
    if (amounts[index] >= feeTotal && division.accumulate({index})) return division.chosen;
  }
  division.chosen.clear();
  if (amounts.size() <= EXHAUSTIVE_OUTPUTS && division.search(0, 0, 0)) return division.chosen;
  return std::nullopt;
}

std::vector<size_t> selectInputsLeaving(const std::vector<uint64_t>& amounts, uint64_t needed, uint64_t reserve,
                                        size_t maxInputs) {
  const uint64_t total = saturatingSum(amounts);
  // One output from each power of ten in turn, smallest first.
  std::unordered_map<uint64_t, std::vector<size_t>> buckets;
  for (size_t i = 0; i < amounts.size(); ++i) {
    const int numberOfDigits = static_cast<int>(floor(log10(amounts[i]))) + 1;
    buckets[numberOfDigits].push_back(i);
  }

  std::vector<size_t> selected;
  uint64_t found = 0;
  while (found < needed && !buckets.empty()) {
    for (auto bucket = buckets.begin(); bucket != buckets.end();) {
      if (bucket->second.empty()) {
        bucket = buckets.erase(bucket);
        continue;
      }
      const size_t index = bucket->second.back();
      bucket->second.pop_back();
      ++bucket;
      const uint64_t withIt = saturatingAdd(found, amounts[index]);
      const bool keepsReserve = reserve == 0 || (total >= withIt && total - withIt >= reserve);
      if (found < needed && keepsReserve) {
        selected.push_back(index);
        found = withIt;
      }
    }
  }
  if (selected.size() > maxInputs && reserve == 0) {
    // Largest first is the fewest inputs there can be.
    std::vector<size_t> largest(amounts.size());
    std::iota(largest.begin(), largest.end(), size_t{0});
    std::stable_sort(largest.begin(), largest.end(), [&](size_t a, size_t b) { return amounts[a] > amounts[b]; });
    std::vector<size_t> fewest;
    uint64_t sum = 0;
    for (size_t index : largest) {
      if (sum >= needed) break;
      sum = saturatingAdd(sum, amounts[index]);
      fewest.push_back(index);
    }
    if (fewest.size() <= maxInputs) return fewest;
  }
  if ((found < needed || selected.size() > maxInputs) && reserve != 0) {
    if (auto divided = divideForSwap(amounts, reserve, needed, maxInputs)) return *divided;
  }
  return selected;
}

const char* swapFundingStatusName(SwapFundingStatus status) {
  switch (status) {
    case SwapFundingStatus::Ready: return "ready";
    case SwapFundingStatus::NeedsSplit: return "needs_split";
    case SwapFundingStatus::Locked: return "locked";
    case SwapFundingStatus::Insufficient: return "insufficient";
    case SwapFundingStatus::Fragmented: return "fragmented";
  }
  return "insufficient";
}

std::optional<SwapSplit> planSwapSplit(const Currency& currency, uint64_t spendable, uint64_t escrowTotal,
                                       uint64_t feeTotal) {
  std::vector<uint64_t> candidates;
  for (uint64_t note : noteDenominations(AssetType::XFG)) {
    if (note >= feeTotal) candidates.push_back(note);
    if (feeTotal <= spendable) candidates.push_back(feeTotal / note * note + (feeTotal % note != 0 ? note : 0));
  }

  std::optional<SwapSplit> best;
  size_t bestNotes = 0;
  for (uint64_t amount : candidates) {
    // Sending one of the two totals itself would mark the payment as a swap's.
    if (amount == 0 || amount > spendable || amount == escrowTotal || amount == feeTotal) continue;
    std::vector<uint64_t> notes;
    if (splitIntoNotes(AssetType::XFG, amount, notes) != 0 || notes.size() > MAX_SPLIT_NOTES) continue;
    const uint64_t fee = xfgFeeToReserve(currency, notes.size(), currency.minimumFee(), BLOCK_MAJOR_VERSION_11);
    if (saturatingAdd(saturatingAdd(amount, fee), escrowTotal) > spendable) continue;
    if (!best || notes.size() < bestNotes || (notes.size() == bestNotes && amount < best->amount)) {
      best = SwapSplit{amount, fee};
      bestNotes = notes.size();
    }
  }
  return best;
}

SwapFundingReport assessSwapFunding(const Currency& currency, const SwapFundingOutputs& outputs,
                                    uint64_t escrowTotal, uint64_t feeTotal) {
  SwapFundingReport report;
  report.spendable = saturatingSum(outputs.spendable);
  report.spendableOutputs = outputs.spendable.size();
  report.lockedAmount = outputs.pendingTotal;
  const size_t most = maxXfgInputsPerTransaction(currency);
  if (divideForSwap(outputs.spendable, escrowTotal, feeTotal, most)) {
    report.status = SwapFundingStatus::Ready;
    return report;
  }

  const uint64_t needed = saturatingAdd(escrowTotal, feeTotal);
  std::optional<SwapSplit> split = planSwapSplit(currency, report.spendable, escrowTotal, feeTotal);
  // A split is a transaction too, and cannot spend more than one holds.
  std::vector<uint64_t> largest = outputs.spendable;
  std::sort(largest.rbegin(), largest.rend());
  largest.resize(std::min(largest.size(), most));
  const bool outOfReach = split && saturatingAdd(split->amount, split->fee) > saturatingSum(largest);
  if (outOfReach) split.reset();
  if (outputs.pendingTotal != 0 && saturatingAdd(report.spendable, outputs.pendingTotal) >= needed) {
    std::vector<uint64_t> later = outputs.spendable;
    later.insert(later.end(), outputs.locked.begin(), outputs.locked.end());
    // While change is unconfirmed its pieces are unknown, and may be a split under way.
    if (outputs.unconfirmedChange != 0 || !split || divideForSwap(later, escrowTotal, feeTotal, most)) {
      report.status = SwapFundingStatus::Locked;
      report.waitBlocks = outputs.waitBlocks;
      return report;
    }
  }
  // A division that only the size limit rules out is not one a split is sure to mend.
  if (outOfReach || divideForSwap(outputs.spendable, escrowTotal, feeTotal)) {
    report.status = SwapFundingStatus::Fragmented;
    return report;
  }
  if (split) {
    report.status = SwapFundingStatus::NeedsSplit;
    report.splitFee = split->fee;
    return report;
  }
  report.splitFee = xfgFeeToReserve(currency, 1, currency.minimumFee(), BLOCK_MAJOR_VERSION_11);
  const uint64_t wanted = saturatingAdd(needed, report.splitFee);
  const uint64_t held = saturatingAdd(report.spendable, outputs.pendingTotal);
  report.missingAmount = wanted > held ? wanted - held : currency.minimumFee();
  return report;
}

}
