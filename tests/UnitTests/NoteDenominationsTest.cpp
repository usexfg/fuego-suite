// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <random>

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/NoteDenominations.h"

using namespace CryptoNote;

namespace {

uint64_t sum(const std::vector<uint64_t>& values) {
  return std::accumulate(values.begin(), values.end(), uint64_t(0));
}

// Fewest notes for `amount` in smallest-note units, by dynamic programming.
size_t fewestNotes(AssetType asset, uint64_t amount) {
  const uint64_t unit = smallestNote(asset);
  const size_t target = static_cast<size_t>(amount / unit);
  std::vector<size_t> best(target + 1, SIZE_MAX);
  best[0] = 0;
  for (size_t value = 1; value <= target; ++value) {
    for (uint64_t note : noteDenominations(asset)) {
      const size_t step = static_cast<size_t>(note / unit);
      if (step <= value && best[value - step] != SIZE_MAX) {
        best[value] = std::min(best[value], best[value - step] + 1);
      }
    }
  }
  return best[target];
}

} // namespace

TEST(NoteDenominations, XfgSeriesIsOneAndThreePerDecadeUpTo1000) {
  const auto& notes = noteDenominations(AssetType::XFG);
  ASSERT_EQ(15u, notes.size());
  EXPECT_EQ(1000u * parameters::COIN, notes.front());
  EXPECT_EQ(parameters::COIN / 10000, notes.back());
  for (size_t i = 0; i + 1 < notes.size(); ++i) {
    const bool oneThenThree = notes[i] * 3 == notes[i + 1] * 10;
    const bool threeThenOne = notes[i] == notes[i + 1] * 3;
    EXPECT_TRUE(oneThenThree || threeThenOne) << notes[i] << " then " << notes[i + 1];
  }
}

TEST(NoteDenominations, HeatSeriesIsOneAndThreePerDecadeFromCentToThreeHundred) {
  const auto& notes = noteDenominations(AssetType::HEAT);
  ASSERT_EQ(10u, notes.size());
  EXPECT_EQ(300u * parameters::COIN, notes.front());
  EXPECT_EQ(parameters::COIN / 100, notes.back());
}

TEST(NoteDenominations, LpHasNoNotes) {
  EXPECT_TRUE(noteDenominations(AssetType::LP).empty());
  EXPECT_FALSE(isCanonicalNote(AssetType::LP, parameters::COIN));
  std::vector<uint64_t> notes;
  EXPECT_EQ(parameters::COIN, splitIntoNotes(AssetType::LP, parameters::COIN, notes));
  EXPECT_TRUE(notes.empty());
}

TEST(NoteDenominations, CanonicalCheckAcceptsOnlyTableValues) {
  EXPECT_TRUE(isCanonicalNote(AssetType::XFG, 3 * parameters::COIN));
  EXPECT_TRUE(isCanonicalNote(AssetType::XFG, 1000));
  EXPECT_FALSE(isCanonicalNote(AssetType::XFG, 2 * parameters::COIN));
  EXPECT_FALSE(isCanonicalNote(AssetType::XFG, 999));
  EXPECT_FALSE(isCanonicalNote(AssetType::XFG, 3000 * parameters::COIN));
  EXPECT_FALSE(isCanonicalNote(AssetType::XFG, 0));
  EXPECT_TRUE(isCanonicalNote(AssetType::HEAT, parameters::COIN / 100));
  EXPECT_FALSE(isCanonicalNote(AssetType::HEAT, 1000));
  EXPECT_FALSE(isCanonicalNote(AssetType::HEAT, 500 * parameters::COIN));
}

TEST(NoteDenominations, SplitReturnsTheRemainderBelowTheSmallestNote) {
  std::vector<uint64_t> notes;
  const uint64_t amount = 12345678901;  // 1234.5678901 XFG
  const uint64_t rest = splitIntoNotes(AssetType::XFG, amount, notes);
  EXPECT_EQ(901u, rest);
  EXPECT_EQ(amount - rest, sum(notes));
  EXPECT_EQ(roundDownToSmallestNote(AssetType::XFG, amount), sum(notes));
  for (uint64_t note : notes) {
    EXPECT_TRUE(isCanonicalNote(AssetType::XFG, note));
  }
  EXPECT_TRUE(std::is_sorted(notes.rbegin(), notes.rend()));
}

TEST(NoteDenominations, AmountsAboveTheTopRepeatTheTopNote) {
  std::vector<uint64_t> notes;
  EXPECT_EQ(0u, splitIntoNotes(AssetType::XFG, 100000 * parameters::COIN, notes));
  ASSERT_EQ(100u, notes.size());
  EXPECT_EQ(1000u * parameters::COIN, notes.front());
  EXPECT_EQ(1000u * parameters::COIN, notes.back());
}

TEST(NoteDenominations, GreedySplitUsesTheFewestNotes) {
  for (AssetType asset : {AssetType::XFG, AssetType::HEAT}) {
    const uint64_t unit = smallestNote(asset);
    for (uint64_t units = 1; units <= 2500; ++units) {
      std::vector<uint64_t> notes;
      ASSERT_EQ(0u, splitIntoNotes(asset, units * unit, notes));
      ASSERT_EQ(fewestNotes(asset, units * unit), notes.size()) << units << " units";
    }
  }
}

TEST(NoteDenominations, RandomAmountsSplitExactlyAboveTheRemainder) {
  std::mt19937_64 rng(20261208);
  for (int i = 0; i < 20000; ++i) {
    for (AssetType asset : {AssetType::XFG, AssetType::HEAT}) {
      const uint64_t amount = rng() % (5000000 * parameters::COIN);
      std::vector<uint64_t> notes;
      const uint64_t rest = splitIntoNotes(asset, amount, notes);
      ASSERT_LT(rest, smallestNote(asset));
      ASSERT_EQ(amount, sum(notes) + rest);
    }
  }
}

TEST(NoteDenominations, NoteSplitCheckMatchesTheAscendingSplit) {
  std::mt19937_64 rng(1208);
  for (int i = 0; i < 20000; ++i) {
    const uint64_t amount = roundDownToSmallestNote(AssetType::XFG, rng() % (40000 * parameters::COIN));
    std::vector<uint64_t> notes;
    splitIntoNotes(AssetType::XFG, amount, notes);
    std::reverse(notes.begin(), notes.end());
    ASSERT_TRUE(isNoteSplitOf(AssetType::XFG, amount, notes));
    if (notes.empty()) continue;
    ASSERT_FALSE(isNoteSplitOf(AssetType::XFG, amount + 1000, notes));
    std::vector<uint64_t> descending(notes.rbegin(), notes.rend());
    if (descending != notes) ASSERT_FALSE(isNoteSplitOf(AssetType::XFG, amount, descending));
    notes.pop_back();
    ASSERT_FALSE(isNoteSplitOf(AssetType::XFG, amount, notes));
  }
}

TEST(NoteDenominations, NoteSplitCheckRefusesARemainderAndExtraOutputs) {
  EXPECT_FALSE(isNoteSplitOf(AssetType::XFG, 1001, {1000}));
  EXPECT_FALSE(isNoteSplitOf(AssetType::XFG, 1000, {1000, 1000}));
  EXPECT_FALSE(isNoteSplitOf(AssetType::XFG, 4000, {1000, 1000, 1000, 1000}));
  EXPECT_TRUE(isNoteSplitOf(AssetType::XFG, 4000, {1000, 3000}));
  EXPECT_TRUE(isNoteSplitOf(AssetType::XFG, 0, {}));
  EXPECT_FALSE(isNoteSplitOf(AssetType::LP, 1000, {1000}));
}

// The split of UINT64_MAX is about 1.8e9 top notes; the check must answer
// from the outputs it is given without building it.
TEST(NoteDenominations, NoteSplitCheckOfAHugeAmountCostsOnlyTheOutputs) {
  EXPECT_FALSE(isNoteSplitOf(AssetType::XFG, UINT64_MAX, {10000000000ULL}));
  EXPECT_FALSE(isNoteSplitOf(AssetType::XFG, UINT64_MAX - UINT64_MAX % 1000, std::vector<uint64_t>(64, 10000000000ULL)));
}
