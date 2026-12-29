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
#include <limits>
#include <numeric>
#include <random>
#include <set>

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteCore/SwapFunding.h"
#include "CryptoNoteCore/WalletOutputs.h"
#include "Logging/LoggerGroup.h"

using namespace CryptoNote;

namespace {

constexpr uint64_t MAXIMUM = std::numeric_limits<uint64_t>::max();

uint64_t sum(const std::vector<uint64_t>& values) {
  return std::accumulate(values.begin(), values.end(), uint64_t{0});
}

bool divisionExists(const std::vector<uint64_t>& amounts, uint64_t escrowTotal, uint64_t feeTotal) {
  for (uint32_t set = 0; set < (1u << amounts.size()); ++set) {
    uint64_t fee = 0, rest = 0;
    for (size_t i = 0; i < amounts.size(); ++i) ((set >> i & 1) ? fee : rest) += amounts[i];
    if (fee >= feeTotal && rest >= escrowTotal) return true;
  }
  return false;
}

// True when the answer is a set of distinct outputs that does divide as asked.
bool isDivision(const std::vector<uint64_t>& amounts, const std::vector<size_t>& chosen, uint64_t escrowTotal,
                uint64_t feeTotal) {
  const std::set<size_t> distinct(chosen.begin(), chosen.end());
  if (distinct.size() != chosen.size()) return false;
  uint64_t fee = 0, rest = sum(amounts);
  for (size_t index : chosen) {
    if (index >= amounts.size()) return false;
    fee += amounts[index];
    rest -= amounts[index];
  }
  return fee >= feeTotal && rest >= escrowTotal;
}

bool divides(const std::vector<uint64_t>& amounts, uint64_t escrowTotal, uint64_t feeTotal) {
  const auto chosen = divideForSwap(amounts, escrowTotal, feeTotal);
  EXPECT_TRUE(!chosen || isDivision(amounts, *chosen, escrowTotal, feeTotal));
  return chosen.has_value();
}

struct SwapFundingRules : ::testing::Test {
  Logging::LoggerGroup quiet;
  Currency currency = CurrencyBuilder(quiet).currency();
};

}

TEST(DivideForSwap, OneOutputNeverDivides) {
  EXPECT_FALSE(divides({1000000}, 500, 100));
  EXPECT_FALSE(divides({}, 1, 1));
}

TEST(DivideForSwap, TwoOutputsNeedBothToBeLargeEnough) {
  EXPECT_FALSE(divides({1000000, 1}, 500, 100));
  EXPECT_TRUE(divides({1000000, 100}, 500, 100));
  EXPECT_TRUE(divides({100, 1000000}, 500, 100));
}

TEST(DivideForSwap, EqualAndSmallOutputs) {
  EXPECT_TRUE(divides({300, 300}, 300, 300));
  EXPECT_FALSE(divides({300, 300}, 301, 300));
  EXPECT_TRUE(divides(std::vector<uint64_t>(5000, 10), 40000, 10000));
  EXPECT_FALSE(divides(std::vector<uint64_t>(5000, 10), 40001, 10000));
}

TEST(DivideForSwap, ExactFitAndOneUnitShort) {
  EXPECT_TRUE(divides({70, 30, 50}, 80, 70));
  EXPECT_FALSE(divides({70, 30, 50}, 81, 70));
  EXPECT_FALSE(divides({70, 30, 49}, 80, 70));
}

TEST(DivideForSwap, AmountsNearTheTypeLimit) {
  EXPECT_TRUE(divides({MAXIMUM, MAXIMUM}, MAXIMUM, MAXIMUM));
  EXPECT_FALSE(divides({MAXIMUM, 5}, MAXIMUM, 6));
  EXPECT_FALSE(divides({MAXIMUM - 1}, MAXIMUM - 1, 1));
}

TEST(DivideForSwap, AgreesWithEverySubsetUpToTwelveOutputs) {
  std::mt19937_64 random(7);
  size_t possible = 0, missed = 0;
  for (int round = 0; round < 20000; ++round) {
    std::vector<uint64_t> amounts(1 + random() % 12);
    const uint64_t range = round % 2 ? 8 : 1000;
    for (uint64_t& amount : amounts) amount = 1 + random() % range;
    const uint64_t escrowTotal = 1 + random() % (sum(amounts) + 2);
    const uint64_t feeTotal = 1 + random() % (sum(amounts) / 2 + 2);
    const bool exists = divisionExists(amounts, escrowTotal, feeTotal);
    const bool found = divides(amounts, escrowTotal, feeTotal);
    ASSERT_FALSE(found && !exists);
    possible += exists;
    missed += exists && !found;
  }
  printf("missed %zu of %zu possible divisions\n", missed, possible);
  EXPECT_GT(possible, 1000u);
  EXPECT_EQ(0u, missed);
}

TEST(SelectInputs, TheFeePaymentLeavesTheEscrowItsOutput) {
  constexpr uint64_t ESCROW = 1000000, FEE = 20000;
  std::vector<uint64_t> amounts{ESCROW * 50, FEE + 500};
  std::mt19937 random(11);
  size_t tookLargeWithoutReserve = 0;
  for (int round = 0; round < 1000; ++round) {
    std::shuffle(amounts.begin(), amounts.end(), random);
    for (const uint64_t reserve : {uint64_t{0}, ESCROW}) {
      const auto chosen = selectInputsLeaving(amounts, FEE, reserve);
      bool large = false;
      uint64_t found = 0;
      for (size_t index : chosen) {
        large = large || amounts[index] == ESCROW * 50;
        found += amounts[index];
      }
      ASSERT_GE(found, FEE);
      if (reserve == 0) tookLargeWithoutReserve += large;
      else ASSERT_FALSE(large);
    }
  }
  EXPECT_GT(tookLargeWithoutReserve, 100u);
}

TEST(SelectInputs, ReserveHoldsForRandomWalletsAndFallsBackToTheDivision) {
  std::mt19937_64 random(5);
  for (int round = 0; round < 5000; ++round) {
    std::vector<uint64_t> amounts(2 + random() % 8);
    for (uint64_t& amount : amounts) amount = 1 + random() % 5000;
    const uint64_t reserve = 1 + random() % sum(amounts);
    const uint64_t needed = 1 + random() % sum(amounts);
    const auto chosen = selectInputsLeaving(amounts, needed, reserve);
    uint64_t found = 0;
    for (size_t index : chosen) found += amounts[index];
    ASSERT_GE(sum(amounts) - found, reserve);
    ASSERT_EQ(divisionExists(amounts, reserve, needed), found >= needed);
  }
}

TEST_F(SwapFundingRules, TargetCountsTheNotesAndTheFeeSetAsideForThem) {
  EXPECT_EQ(400000 + xfgFeeToReserve(currency, 2, currency.minimumFee(), BLOCK_MAJOR_VERSION_11),
            swapFundingTarget(currency, {300000, 100000}));
}

TEST_F(SwapFundingRules, SplitSendsOneNoteThatIsNeitherTotal) {
  const auto split = planSwapSplit(currency, 100000000, 5000000, 90000);
  ASSERT_TRUE(split);
  EXPECT_EQ(100000u, split->amount);
  EXPECT_EQ(xfgFeeToReserve(currency, 1, currency.minimumFee(), BLOCK_MAJOR_VERSION_11),
            split->fee);

  // The fee total is itself a note: the next one up is sent.
  EXPECT_EQ(300000u, planSwapSplit(currency, 100000000, 5000000, 100000)->amount);
  // As is a note that equals the escrow total.
  EXPECT_EQ(300000u, planSwapSplit(currency, 100000000, 100000, 90000)->amount);
}

TEST_F(SwapFundingRules, SplitUsesTheFewestNotesWhenNoSingleNoteLeavesTheEscrow) {
  const uint64_t fee = xfgFeeToReserve(currency, 2, currency.minimumFee(), BLOCK_MAJOR_VERSION_11);
  const auto split = planSwapSplit(currency, 10000000 + 200000 + fee, 10000000, 130000);
  ASSERT_TRUE(split);
  std::vector<uint64_t> notes;
  EXPECT_EQ(0u, splitIntoNotes(AssetType::XFG, split->amount, notes));
  EXPECT_EQ(2u, notes.size());
  EXPECT_GE(split->amount, 130000u);
  EXPECT_LE(split->amount, 200000u);
  EXPECT_FALSE(planSwapSplit(currency, 10000000 + 130000, 10000000, 130000));
}

TEST_F(SwapFundingRules, StatusFollowsWhatTheWalletHolds) {
  constexpr uint64_t ESCROW = 5000000, FEE = 90000;
  SwapFundingOutputs one;
  one.spendable = {100000000};
  const SwapFundingReport needsSplit = assessSwapFunding(currency, one, ESCROW, FEE);
  EXPECT_EQ(SwapFundingStatus::NeedsSplit, needsSplit.status);
  EXPECT_EQ(1u, needsSplit.spendableOutputs);
  EXPECT_GT(needsSplit.splitFee, 0u);

  SwapFundingOutputs two;
  two.spendable = {ESCROW, FEE};
  EXPECT_EQ(SwapFundingStatus::Ready, assessSwapFunding(currency, two, ESCROW, FEE).status);

  // A split under way: nothing spendable, the change not yet seen piece by piece.
  SwapFundingOutputs sent;
  sent.pendingTotal = 99960000;
  sent.unconfirmedChange = 99960000;
  sent.waitBlocks = 4;
  const SwapFundingReport locked = assessSwapFunding(currency, sent, ESCROW, FEE);
  EXPECT_EQ(SwapFundingStatus::Locked, locked.status);
  EXPECT_EQ(4u, locked.waitBlocks);

  // The same with one output untouched, large enough to be split again.
  sent.spendable = {50000000};
  EXPECT_EQ(SwapFundingStatus::Locked, assessSwapFunding(currency, sent, ESCROW, FEE).status);

  // Confirmed and still locked pieces that will divide.
  SwapFundingOutputs maturing = one;
  maturing.locked = {FEE};
  maturing.pendingTotal = FEE;
  EXPECT_EQ(SwapFundingStatus::Locked, assessSwapFunding(currency, maturing, ESCROW, FEE).status);

  // Locked outputs too small to help do not hold the split back.
  maturing.locked = {1000, 1000};
  maturing.pendingTotal = 2000;
  EXPECT_EQ(SwapFundingStatus::NeedsSplit, assessSwapFunding(currency, maturing, ESCROW, FEE).status);

  SwapFundingOutputs poor;
  poor.spendable = {ESCROW + FEE};
  const SwapFundingReport insufficient = assessSwapFunding(currency, poor, ESCROW, FEE);
  EXPECT_EQ(SwapFundingStatus::Insufficient, insufficient.status);
  EXPECT_EQ(insufficient.splitFee, insufficient.missingAmount);
}

TEST_F(SwapFundingRules, PiecesTooSmallForOneTransactionAreNotReady) {
  const size_t most = maxXfgInputsPerTransaction(currency);
  ASSERT_GT(most, 100u);
  ASSERT_LT(most, 400u);
  SwapFundingOutputs crumbs;
  crumbs.spendable.assign(800, 3000);
  EXPECT_EQ(SwapFundingStatus::Fragmented, assessSwapFunding(currency, crumbs, 1500000, 70000).status);
  // Either side alone too long: the escrow side, then the fee side.
  EXPECT_FALSE(divideForSwap(crumbs.spendable, (most + 1) * 3000, 3000, most));
  EXPECT_FALSE(divideForSwap(crumbs.spendable, 3000, (most + 1) * 3000, most));
  EXPECT_TRUE(divideForSwap(crumbs.spendable, most * 3000, most * 3000, most));
  // Money that no one transaction reaches is not missing, and no split is offered for it.
  EXPECT_EQ(SwapFundingStatus::Fragmented, assessSwapFunding(currency, crumbs, 2000000, 70000).status);
  // A large output beside them makes the division possible again.
  crumbs.spendable.push_back(5000000);
  const SwapFundingReport helped = assessSwapFunding(currency, crumbs, 1500000, 70000);
  EXPECT_NE(SwapFundingStatus::Fragmented, helped.status);
}

TEST(SelectInputs, FewerThanTheLimitWhenSuchAChoiceExists) {
  // One power of ten, taken from the end: the small pieces come first.
  std::vector<uint64_t> amounts(40, 900000);
  amounts.insert(amounts.end(), 300, 100000);
  for (const uint64_t reserve : {uint64_t{0}, uint64_t{5000000}}) {
    ASSERT_GT(selectInputsLeaving(amounts, 20000000, reserve).size(), 100u);
    const std::vector<size_t> chosen = selectInputsLeaving(amounts, 20000000, reserve, 100);
    uint64_t sum = 0;
    for (size_t index : chosen) sum += amounts[index];
    EXPECT_GE(sum, 20000000u) << reserve;
    EXPECT_LE(chosen.size(), 100u) << reserve;
  }
}

// The number is the sender's: that many inputs with full rings make a transaction that fits.
TEST_F(SwapFundingRules, ThatManyInputsFitInOneTransaction) {
  const size_t most = maxXfgInputsPerTransaction(currency);
  AccountBase account;
  account.generate();
  const AccountKeys keys = account.getAccountKeys();
  std::vector<TransactionSourceEntry> sources(most);
  for (size_t i = 0; i < most; ++i) {
    TransactionSourceEntry& source = sources[i];
    const KeyPair txKey = generateKeyPair();
    Crypto::KeyDerivation derivation;
    Crypto::PublicKey real;
    ASSERT_TRUE(Crypto::generate_key_derivation(keys.address.viewPublicKey, txKey.secretKey, derivation));
    ASSERT_TRUE(Crypto::derive_public_key(derivation, 0, keys.address.spendPublicKey, real));
    for (size_t member = 0; member <= currency.maxMixin(); ++member) {
      source.outputs.emplace_back(static_cast<uint32_t>(1000000000 + member * 100000000),
                                  member == 0 ? real : generateKeyPair().publicKey);
    }
    source.realOutput = 0;
    source.realTransactionPublicKey = txKey.publicKey;
    source.realOutputIndexInTransaction = 0;
    source.amount = 100000000000;
  }
  std::vector<TransactionDestinationEntry> destinations(64);
  for (auto& destination : destinations) {
    destination.amount = 1000000000;
    destination.addr = keys.address;
    destination.isSubaddress = false;
  }
  Transaction tx;
  Crypto::SecretKey secret;
  ASSERT_TRUE(constructTransaction(keys, sources, destinations, {}, tx, 0, quiet, secret));
  EXPECT_LT(getObjectBinarySize(tx), currency.transactionMaxSize()) << most << " inputs";
}
