// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "AssetType.h"

namespace CryptoNote {

class ISerializer;

enum class SpendIndexKind : uint8_t {
  Key = 0,
  Commitment = 1,
};

// The set of outputs one ring may draw its members from: spends of one input
// kind, in one asset class, of one amount.
struct SpendIndex {
  SpendIndexKind kind = SpendIndexKind::Key;
  AssetType asset = AssetType::XFG;
  uint64_t amount = 0;

  bool operator<(const SpendIndex& other) const;
  bool operator==(const SpendIndex& other) const;
};

using SpendTally = std::map<SpendIndex, uint64_t>;

// Consensus state of the v11 legacy spend cap: no index may carry more spent
// key images than it holds outputs a ring can spend. Spent counts cover every
// block since genesis; eligible counts are kept for commitment indexes only
// (key indexes read the output index). A retired commitment is one a ring can
// no longer spend; a key image may have consumed it before the retirement, so
// an index keeps min(retired, spends before retirement) of them eligible.
// Counts are pushed with a transaction
// and popped with it, so a reorg or a replay reaches the same values.
class LegacySpendCap {
public:
  void clear();

  uint64_t spentCount(const SpendIndex& index) const;
  uint64_t eligibleCommitments(AssetType asset, uint64_t amount) const;

  void addSpends(const SpendTally& spends, bool beforeRetirement = false);
  void removeSpends(const SpendTally& spends, bool beforeRetirement = false);
  void addEligibleCommitment(AssetType asset, uint64_t amount);
  void removeEligibleCommitment(AssetType asset, uint64_t amount);
  void addRetiredCommitment(AssetType asset, uint64_t amount);
  void removeRetiredCommitment(AssetType asset, uint64_t amount);

  // True when `newSpends` more key images fit beside the recorded ones.
  bool admits(const SpendIndex& index, uint64_t newSpends, uint64_t eligible) const;

  bool operator==(const LegacySpendCap& other) const;
  void serialize(ISerializer& s);

  struct Entry {
    uint8_t kind = 0;
    uint8_t asset = 0;
    uint64_t amount = 0;
    uint64_t count = 0;
    void serialize(ISerializer& s);
  };

private:
  static std::vector<Entry> entriesOf(const std::map<SpendIndex, uint64_t>& counts);
  static std::map<SpendIndex, uint64_t> countsOf(const std::vector<Entry>& entries);

  std::map<SpendIndex, uint64_t> m_spent;
  std::map<SpendIndex, uint64_t> m_eligibleCommitments;
  std::map<SpendIndex, uint64_t> m_retiredCommitments;
  std::map<SpendIndex, uint64_t> m_commitmentSpendsBeforeRetirement;
};

}  // namespace CryptoNote
