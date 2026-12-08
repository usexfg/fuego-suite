// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include <gtest/gtest.h>

#include <limits>
#include <numeric>
#include <random>
#include <stdexcept>

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteCore/WalletOutputs.h"
#include "Logging/LoggerGroup.h"

using namespace CryptoNote;

namespace {

uint64_t sum(const std::vector<uint64_t>& values) {
  return std::accumulate(values.begin(), values.end(), uint64_t(0));
}

class WalletOutputsTest : public ::testing::Test {
protected:
  Logging::LoggerGroup logger;
  Currency mainnet = CurrencyBuilder(logger).currency();
  Currency testnet = CurrencyBuilder(logger).testnet(true).currency();
  const uint64_t C = parameters::COIN;
};

} // namespace

TEST_F(WalletOutputsTest, RulesSwitchOnePoolLifetimeBeforeTheFork) {
  const uint64_t poolLife = mainnet.mempoolTxLiveTime() / mainnet.difficultyTarget();
  const uint32_t fork = parameters::UPGRADE_HEIGHT_V12;
  EXPECT_EQ(BLOCK_MAJOR_VERSION_11, walletRulesVersion(mainnet, static_cast<uint32_t>(fork - poolLife)));
  EXPECT_EQ(BLOCK_MAJOR_VERSION_12, walletRulesVersion(mainnet, static_cast<uint32_t>(fork - poolLife + 1)));
  EXPECT_EQ(BLOCK_MAJOR_VERSION_12, walletRulesVersion(testnet, 1));
}

TEST_F(WalletOutputsTest, BeforeV12OutputsKeepTheirOldShape) {
  uint64_t unpaid = 7;
  const std::vector<uint64_t> digits = xfgOutputAmounts(mainnet, 2 * C + 12345, BLOCK_MAJOR_VERSION_11, unpaid);
  EXPECT_EQ(0u, unpaid);
  EXPECT_EQ(2 * C + 12345, sum(digits));
  EXPECT_EQ(heatOutputAmounts(7 * C + 3, BLOCK_MAJOR_VERSION_11, unpaid).front(), 5 * C + 3);
  EXPECT_EQ(0u, unpaid);

  XfgChange change;
  ASSERT_TRUE(settleXfgChange(mainnet, 3 * C, 40, parameters::MINIMUM_FEE, BLOCK_MAJOR_VERSION_11, change));
  EXPECT_EQ(parameters::MINIMUM_FEE, change.fee);
  EXPECT_EQ(3 * C - parameters::MINIMUM_FEE, sum(change.amounts));
}

TEST_F(WalletOutputsTest, FromV12OutputsAreNotesAndTheRestIsUnpaid) {
  uint64_t unpaid = 0;
  const std::vector<uint64_t> notes = xfgOutputAmounts(mainnet, 2 * C + 12345, BLOCK_MAJOR_VERSION_12, unpaid);
  EXPECT_EQ(345u, unpaid);
  EXPECT_EQ(2 * C + 12000, sum(notes));
  for (uint64_t note : notes) EXPECT_TRUE(isCanonicalNote(AssetType::XFG, note));

  const std::vector<uint64_t> heat = heatOutputAmounts(7 * C + 1234567, BLOCK_MAJOR_VERSION_12, unpaid);
  EXPECT_EQ(34567u, unpaid);
  for (uint64_t note : heat) EXPECT_TRUE(isCanonicalNote(AssetType::HEAT, note));
  EXPECT_EQ(7 * C + 1200000, payableHeat(7 * C + 1234567, BLOCK_MAJOR_VERSION_12));
  EXPECT_EQ(7 * C + 1234567, payableHeat(7 * C + 1234567, BLOCK_MAJOR_VERSION_11));
  EXPECT_FALSE(xfgAmountIsPayable(C + 1, BLOCK_MAJOR_VERSION_12));
  EXPECT_TRUE(xfgAmountIsPayable(C + 1, BLOCK_MAJOR_VERSION_11));
}

TEST_F(WalletOutputsTest, ChangeAndFeeSettleTogetherFromV12) {
  std::mt19937_64 rng(20261208);
  for (int i = 0; i < 20000; ++i) {
    const size_t otherOutputs = static_cast<size_t>(rng() % 40);
    const uint64_t requestedFee = (rng() % 3) * parameters::MINIMUM_FEE;
    const uint64_t changeWanted = rng() % (5000 * C);
    const uint64_t available =
        changeWanted + xfgFeeToReserve(mainnet, otherOutputs, requestedFee, BLOCK_MAJOR_VERSION_12);
    XfgChange change;
    ASSERT_TRUE(settleXfgChange(mainnet, available, otherOutputs, requestedFee, BLOCK_MAJOR_VERSION_12, change));
    ASSERT_EQ(available, sum(change.amounts) + change.fee);
    ASSERT_GE(change.fee, requestedFee);
    ASSERT_GE(change.fee, mainnet.minimumFee(BLOCK_MAJOR_VERSION_12, otherOutputs + change.amounts.size()));
    for (uint64_t note : change.amounts) ASSERT_TRUE(isCanonicalNote(AssetType::XFG, note));
  }
}

TEST_F(WalletOutputsTest, SettleRefusesWhatCannotCoverTheFloor) {
  XfgChange change;
  const uint64_t floor = mainnet.minimumFee(BLOCK_MAJOR_VERSION_12, 20);
  EXPECT_FALSE(settleXfgChange(mainnet, floor - 1, 20, 0, BLOCK_MAJOR_VERSION_12, change));
  ASSERT_TRUE(settleXfgChange(mainnet, floor, 20, 0, BLOCK_MAJOR_VERSION_12, change));
  EXPECT_TRUE(change.amounts.empty());
  EXPECT_EQ(floor, change.fee);
}

TEST_F(WalletOutputsTest, AnAmountBeyondTheMoneySupplyIsRefusedNotSplit) {
  uint64_t unpaid = 0;
  EXPECT_NO_THROW(xfgOutputAmounts(mainnet, mainnet.moneySupply(), BLOCK_MAJOR_VERSION_12, unpaid));
  for (uint8_t version : {BLOCK_MAJOR_VERSION_11, BLOCK_MAJOR_VERSION_12}) {
    EXPECT_THROW(xfgOutputAmounts(mainnet, mainnet.moneySupply() + 1, version, unpaid), std::invalid_argument);
    EXPECT_THROW(xfgOutputAmounts(mainnet, std::numeric_limits<uint64_t>::max(), version, unpaid),
                 std::invalid_argument);
  }
}

TEST_F(WalletOutputsTest, ASplitIntoTooManyNotesIsRefusedNotAllocated) {
  const uint64_t topHeatNote = noteDenominations(AssetType::HEAT).front();
  const uint64_t topXfgNote = noteDenominations(AssetType::XFG).front();
  uint64_t unpaid = 0;
  EXPECT_EQ(kMaxNotesPerSplit, heatOutputAmounts(kMaxNotesPerSplit * topHeatNote, BLOCK_MAJOR_VERSION_12, unpaid).size());
  EXPECT_EQ(kMaxNotesPerSplit, xfgPayoutAmounts(kMaxNotesPerSplit * topXfgNote, BLOCK_MAJOR_VERSION_12, unpaid).size());

  const uint64_t topHeatBill = parameters::HEAT_BILL_DENOMINATIONS.front();
  EXPECT_THROW(heatOutputAmounts((kMaxNotesPerSplit + 1) * topHeatBill, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  EXPECT_THROW(heatOutputAmounts((kMaxNotesPerSplit + 1) * topHeatNote, BLOCK_MAJOR_VERSION_12, unpaid),
               std::invalid_argument);
  EXPECT_THROW(heatPayoutAmounts(std::numeric_limits<uint64_t>::max(), BLOCK_MAJOR_VERSION_12, unpaid),
               std::invalid_argument);
  EXPECT_THROW(xfgPayoutAmounts((kMaxNotesPerSplit + 1) * topXfgNote, BLOCK_MAJOR_VERSION_12, unpaid),
               std::invalid_argument);
}

TEST_F(WalletOutputsTest, ChangeThatWrappedBelowZeroIsNotSettled) {
  XfgChange change;
  const uint64_t wrapped = 5 - 7ull;
  EXPECT_FALSE(settleXfgChange(mainnet, wrapped, 1, parameters::MINIMUM_FEE, BLOCK_MAJOR_VERSION_12, change));
  EXPECT_FALSE(settleXfgChange(mainnet, std::numeric_limits<uint64_t>::max(), 0, 0, BLOCK_MAJOR_VERSION_12, change));
}

TEST_F(WalletOutputsTest, ChangeSettlesBelowTheReserveWhenTheLeftoverIsEnough) {
  const size_t otherOutputs = 1;
  const uint64_t fee = mainnet.minimumFee(BLOCK_MAJOR_VERSION_12, otherOutputs);
  for (uint64_t wantedChange : {uint64_t(0), uint64_t(1000), uint64_t(3000), uint64_t(98765000), 7 * C}) {
    uint64_t unpaid = 0;
    const size_t changeNotes = xfgOutputAmounts(mainnet, wantedChange, BLOCK_MAJOR_VERSION_12, unpaid).size();
    const uint64_t floor = mainnet.minimumFee(BLOCK_MAJOR_VERSION_12, otherOutputs + changeNotes);
    const uint64_t available = wantedChange + std::max(fee, floor);
    ASSERT_LT(available, wantedChange + xfgFeeToReserve(mainnet, otherOutputs, fee, BLOCK_MAJOR_VERSION_12));
    XfgChange change;
    ASSERT_TRUE(settleXfgChange(mainnet, available, otherOutputs, fee, BLOCK_MAJOR_VERSION_12, change)) << wantedChange;
    EXPECT_EQ(available, sum(change.amounts) + change.fee);
    EXPECT_GE(change.fee, mainnet.minimumFee(BLOCK_MAJOR_VERSION_12, otherOutputs + change.amounts.size()));
  }
}

TEST_F(WalletOutputsTest, V12OnlyFormsAreRefusedWhileTheNextBlockIsBeforeV12) {
  const uint32_t lastV11Height = testnet.upgradeHeight(BLOCK_MAJOR_VERSION_12);
  ASSERT_EQ(BLOCK_MAJOR_VERSION_12, walletRulesVersion(testnet, 1));
  EXPECT_TRUE(v12OnlyFormsNotYetValid(testnet, 1));
  EXPECT_TRUE(v12OnlyFormsNotYetValid(testnet, lastV11Height));
  EXPECT_FALSE(v12OnlyFormsNotYetValid(testnet, lastV11Height + 1));

  const uint64_t poolLife = mainnet.mempoolTxLiveTime() / mainnet.difficultyTarget();
  const uint32_t fork = parameters::UPGRADE_HEIGHT_V12;
  EXPECT_FALSE(v12OnlyFormsNotYetValid(mainnet, static_cast<uint32_t>(fork - poolLife)));
  EXPECT_TRUE(v12OnlyFormsNotYetValid(mainnet, static_cast<uint32_t>(fork - poolLife + 1)));
  EXPECT_FALSE(v12OnlyFormsNotYetValid(mainnet, fork + 1));

  const std::string refusal = v12OnlyFormRefusal(testnet, "A note fusion");
  EXPECT_NE(std::string::npos, refusal.find(std::to_string(lastV11Height + 1))) << refusal;
}
