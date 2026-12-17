// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include "LegacySpendCap.h"

#include <algorithm>
#include <limits>
#include <tuple>

#include "../Serialization/ISerializer.h"
#include "../Serialization/SerializationOverloads.h"

namespace CryptoNote {

namespace {

SpendIndex commitmentIndex(AssetType asset, uint64_t amount) {
  return SpendIndex{SpendIndexKind::Commitment, asset, amount};
}

uint64_t countOf(const std::map<SpendIndex, uint64_t>& counts, const SpendIndex& index) {
  auto it = counts.find(index);
  return it == counts.end() ? 0 : it->second;
}

void increase(std::map<SpendIndex, uint64_t>& counts, const SpendIndex& index, uint64_t by) {
  uint64_t& count = counts[index];
  count = count > std::numeric_limits<uint64_t>::max() - by ? std::numeric_limits<uint64_t>::max() : count + by;
}

void decrease(std::map<SpendIndex, uint64_t>& counts, const SpendIndex& index, uint64_t by) {
  auto it = counts.find(index);
  if (it == counts.end()) return;
  if (it->second <= by) {
    counts.erase(it);
  } else {
    it->second -= by;
  }
}

}  // namespace

bool SpendIndex::operator<(const SpendIndex& other) const {
  return std::make_tuple(kind, asset, amount) < std::make_tuple(other.kind, other.asset, other.amount);
}

bool SpendIndex::operator==(const SpendIndex& other) const {
  return kind == other.kind && asset == other.asset && amount == other.amount;
}

void LegacySpendCap::clear() {
  m_spent.clear();
  m_eligibleCommitments.clear();
  m_retiredCommitments.clear();
  m_commitmentSpendsBeforeRetirement.clear();
}

uint64_t LegacySpendCap::spentCount(const SpendIndex& index) const {
  return countOf(m_spent, index);
}

uint64_t LegacySpendCap::eligibleCommitments(AssetType asset, uint64_t amount) const {
  const SpendIndex index = commitmentIndex(asset, amount);
  const uint64_t stillSpendable = std::min(countOf(m_retiredCommitments, index),
                                           countOf(m_commitmentSpendsBeforeRetirement, index));
  const uint64_t live = countOf(m_eligibleCommitments, index);
  return live > std::numeric_limits<uint64_t>::max() - stillSpendable ? std::numeric_limits<uint64_t>::max()
                                                                      : live + stillSpendable;
}

void LegacySpendCap::addSpends(const SpendTally& spends, bool beforeRetirement) {
  for (const auto& spend : spends) {
    increase(m_spent, spend.first, spend.second);
    if (beforeRetirement && spend.first.kind == SpendIndexKind::Commitment) {
      increase(m_commitmentSpendsBeforeRetirement, spend.first, spend.second);
    }
  }
}

void LegacySpendCap::removeSpends(const SpendTally& spends, bool beforeRetirement) {
  for (const auto& spend : spends) {
    decrease(m_spent, spend.first, spend.second);
    if (beforeRetirement && spend.first.kind == SpendIndexKind::Commitment) {
      decrease(m_commitmentSpendsBeforeRetirement, spend.first, spend.second);
    }
  }
}

void LegacySpendCap::addEligibleCommitment(AssetType asset, uint64_t amount) {
  increase(m_eligibleCommitments, commitmentIndex(asset, amount), 1);
}

void LegacySpendCap::removeEligibleCommitment(AssetType asset, uint64_t amount) {
  decrease(m_eligibleCommitments, commitmentIndex(asset, amount), 1);
}

void LegacySpendCap::addRetiredCommitment(AssetType asset, uint64_t amount) {
  increase(m_retiredCommitments, commitmentIndex(asset, amount), 1);
}

void LegacySpendCap::removeRetiredCommitment(AssetType asset, uint64_t amount) {
  decrease(m_retiredCommitments, commitmentIndex(asset, amount), 1);
}

bool LegacySpendCap::admits(const SpendIndex& index, uint64_t newSpends, uint64_t eligible) const {
  const uint64_t spent = spentCount(index);
  return spent <= eligible && newSpends <= eligible - spent;
}

bool LegacySpendCap::operator==(const LegacySpendCap& other) const {
  return m_spent == other.m_spent && m_eligibleCommitments == other.m_eligibleCommitments &&
         m_retiredCommitments == other.m_retiredCommitments &&
         m_commitmentSpendsBeforeRetirement == other.m_commitmentSpendsBeforeRetirement;
}

void LegacySpendCap::Entry::serialize(ISerializer& s) {
  s(kind, "kind");
  s(asset, "asset");
  s(amount, "amount");
  s(count, "count");
}

std::vector<LegacySpendCap::Entry> LegacySpendCap::entriesOf(const std::map<SpendIndex, uint64_t>& counts) {
  std::vector<Entry> entries;
  entries.reserve(counts.size());
  for (const auto& item : counts) {
    entries.push_back(Entry{static_cast<uint8_t>(item.first.kind), static_cast<uint8_t>(item.first.asset),
                            item.first.amount, item.second});
  }
  return entries;
}

std::map<SpendIndex, uint64_t> LegacySpendCap::countsOf(const std::vector<Entry>& entries) {
  std::map<SpendIndex, uint64_t> counts;
  for (const Entry& entry : entries) {
    counts[SpendIndex{static_cast<SpendIndexKind>(entry.kind), static_cast<AssetType>(entry.asset), entry.amount}] =
        entry.count;
  }
  return counts;
}

void LegacySpendCap::serialize(ISerializer& s) {
  std::vector<Entry> spent = entriesOf(m_spent);
  std::vector<Entry> eligible = entriesOf(m_eligibleCommitments);
  s(spent, "legacy_spent");
  s(eligible, "legacy_eligible_commitments");
  std::vector<Entry> retired = entriesOf(m_retiredCommitments);
  std::vector<Entry> spentBeforeRetirement = entriesOf(m_commitmentSpendsBeforeRetirement);
  s(retired, "legacy_retired_commitments");
  s(spentBeforeRetirement, "legacy_commitment_spends_before_retirement");
  if (s.type() == ISerializer::INPUT) {
    m_spent = countsOf(spent);
    m_eligibleCommitments = countsOf(eligible);
    m_retiredCommitments = countsOf(retired);
    m_commitmentSpendsBeforeRetirement = countsOf(spentBeforeRetirement);
  }
}

}  // namespace CryptoNote
