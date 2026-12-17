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
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/TransactionExtra.h"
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

// Mainnet: a pooled transaction lives 12 hours = 43200 s, blocks target 480 s,
// so one pool lifetime is 90 blocks and the margin is twice that, 180 blocks.
TEST_F(WalletOutputsTest, RulesSwitchTwoPoolLifetimesBeforeTheFork) {
  ASSERT_EQ(43200u, mainnet.mempoolTxLiveTime());
  ASSERT_EQ(480u, mainnet.difficultyTarget());
  const uint32_t fork = parameters::UPGRADE_HEIGHT_V11;
  EXPECT_EQ(BLOCK_MAJOR_VERSION_10, walletRulesVersion(mainnet, fork - 180));
  EXPECT_EQ(BLOCK_MAJOR_VERSION_11, walletRulesVersion(mainnet, fork - 179));
  EXPECT_EQ(BLOCK_MAJOR_VERSION_11, walletRulesVersion(mainnet, fork - 90));
  EXPECT_GE(walletRulesVersion(testnet, 1), BLOCK_MAJOR_VERSION_11);
}

TEST_F(WalletOutputsTest, SmallestNoteIsSelectableFromV11Only) {
  EXPECT_EQ(mainnet.defaultDustThreshold(), xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_10));
  EXPECT_EQ(1000u, xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_10));
  EXPECT_EQ(smallestNote(AssetType::XFG) - 1, xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_11));
  EXPECT_EQ(999u, xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_11));
  EXPECT_FALSE(1000u > xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_10));
  EXPECT_TRUE(1000u > xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_11));
  EXPECT_FALSE(999u > xfgSelectionDustThreshold(mainnet, BLOCK_MAJOR_VERSION_11));
}

namespace {

TransactionSourceEntry sourceOwnedBy(const AccountKeys& owner, uint64_t amount) {
  KeyPair previousTxKey = generateKeyPair();
  Crypto::KeyDerivation derivation;
  Crypto::PublicKey outputKey;
  EXPECT_TRUE(Crypto::generate_key_derivation(previousTxKey.publicKey, owner.viewSecretKey, derivation));
  EXPECT_TRUE(Crypto::derive_public_key(derivation, 0, owner.address.spendPublicKey, outputKey));
  TransactionSourceEntry source;
  source.outputs.push_back({0, outputKey});
  source.realOutput = 0;
  source.realTransactionPublicKey = previousTxKey.publicKey;
  source.realOutputIndexInTransaction = 0;
  source.amount = amount;
  return source;
}

bool outputBelongsTo(const Transaction& tx, size_t index, const AccountKeys& account) {
  Crypto::KeyDerivation derivation;
  Crypto::PublicKey expected;
  return Crypto::generate_key_derivation(getTransactionPublicKeyFromExtra(tx.extra), account.viewSecretKey, derivation) &&
         Crypto::derive_public_key(derivation, index, account.address.spendPublicKey, expected) &&
         boost::get<KeyOutput>(tx.outputs[index].target).key == expected;
}

} // namespace

// A payment and its change of the same amount: if the tie always fell the same
// way, the position of an output would say which one is the change.
TEST_F(WalletOutputsTest, EqualAmountPaymentAndChangeLandInRandomOrder) {
  AccountBase sender, recipient;
  sender.generate();
  recipient.generate();
  Logging::LoggerGroup quiet;
  const std::vector<TransactionDestinationEntry> destinations{
      {3000, recipient.getAccountKeys().address, false}, {3000, sender.getAccountKeys().address, false}};

  size_t recipientFirst = 0;
  const size_t runs = 200;
  for (size_t run = 0; run < runs; ++run) {
    Transaction tx;
    Crypto::SecretKey txSecret;
    ASSERT_TRUE(constructTransaction(sender.getAccountKeys(), {sourceOwnedBy(sender.getAccountKeys(), 7000)}, destinations,
                                     {}, 0, {}, tx, 0, quiet, txSecret, true));
    ASSERT_EQ(2u, tx.outputs.size());
    ASSERT_EQ(tx.outputs[0].amount, tx.outputs[1].amount);
    const bool firstIsRecipient = outputBelongsTo(tx, 0, recipient.getAccountKeys());
    ASSERT_NE(firstIsRecipient, outputBelongsTo(tx, 1, recipient.getAccountKeys()));
    recipientFirst += firstIsRecipient ? 1 : 0;
  }
  EXPECT_GT(recipientFirst, 0u);
  EXPECT_LT(recipientFirst, runs);
}

// HEAT sends add the change after the recipient's notes; ordering the two
// lists together must put either first when the amounts tie.
TEST_F(WalletOutputsTest, HeatPaymentAndChangeNotesLandInRandomOrder) {
  const std::vector<uint64_t> payment{5000};
  const std::vector<uint64_t> change{5000};
  size_t paymentFirst = 0;
  const size_t runs = 200;
  for (size_t run = 0; run < runs; ++run) {
    const std::vector<PaymentOrChangeNote> ordered = paymentAndChangeInOutputOrder(payment, change);
    ASSERT_EQ(2u, ordered.size());
    ASSERT_NE(ordered[0].isChange, ordered[1].isChange);
    paymentFirst += ordered[0].isChange ? 0 : 1;
  }
  EXPECT_GT(paymentFirst, 0u);
  EXPECT_LT(paymentFirst, runs);
}

TEST_F(WalletOutputsTest, PaymentAndChangeNotesComeOutAscendingWithNothingLost) {
  const std::vector<PaymentOrChangeNote> ordered = paymentAndChangeInOutputOrder({9000, 1000, 5000}, {2000, 7000});
  ASSERT_EQ(5u, ordered.size());
  uint64_t paymentSum = 0, changeSum = 0;
  for (size_t i = 0; i < ordered.size(); ++i) {
    if (i > 0) EXPECT_LE(ordered[i - 1].amount, ordered[i].amount);
    (ordered[i].isChange ? changeSum : paymentSum) += ordered[i].amount;
  }
  EXPECT_EQ(15000u, paymentSum);
  EXPECT_EQ(9000u, changeSum);
}

TEST_F(WalletOutputsTest, BeforeV11OutputsKeepTheirOldShape) {
  uint64_t unpaid = 7;
  const std::vector<uint64_t> digits = xfgOutputAmounts(mainnet, 2 * C + 12345, BLOCK_MAJOR_VERSION_10, unpaid);
  EXPECT_EQ(0u, unpaid);
  EXPECT_EQ(2 * C + 12345, sum(digits));
  EXPECT_EQ(heatOutputAmounts(7 * C + 3, BLOCK_MAJOR_VERSION_10, unpaid).front(), 5 * C + 3);
  EXPECT_EQ(0u, unpaid);

  XfgChange change;
  ASSERT_TRUE(settleXfgChange(mainnet, 3 * C, 40, parameters::MINIMUM_FEE, BLOCK_MAJOR_VERSION_10, change));
  EXPECT_EQ(parameters::MINIMUM_FEE, change.fee);
  EXPECT_EQ(3 * C - parameters::MINIMUM_FEE, sum(change.amounts));
}

TEST_F(WalletOutputsTest, FromV11OutputsAreNotesAndTheRestIsUnpaid) {
  uint64_t unpaid = 0;
  const std::vector<uint64_t> notes = xfgOutputAmounts(mainnet, 2 * C + 12345, BLOCK_MAJOR_VERSION_11, unpaid);
  EXPECT_EQ(345u, unpaid);
  EXPECT_EQ(2 * C + 12000, sum(notes));
  for (uint64_t note : notes) EXPECT_TRUE(isCanonicalNote(AssetType::XFG, note));

  const std::vector<uint64_t> heat = heatOutputAmounts(7 * C + 1234567, BLOCK_MAJOR_VERSION_11, unpaid);
  EXPECT_EQ(34567u, unpaid);
  for (uint64_t note : heat) EXPECT_TRUE(isCanonicalNote(AssetType::HEAT, note));
  EXPECT_EQ(7 * C + 1200000, payableHeat(7 * C + 1234567, BLOCK_MAJOR_VERSION_11));
  EXPECT_EQ(7 * C + 1234567, payableHeat(7 * C + 1234567, BLOCK_MAJOR_VERSION_10));
  EXPECT_FALSE(xfgAmountIsPayable(C + 1, BLOCK_MAJOR_VERSION_11));
  EXPECT_TRUE(xfgAmountIsPayable(C + 1, BLOCK_MAJOR_VERSION_10));
}

TEST_F(WalletOutputsTest, ChangeAndFeeSettleTogetherFromV11) {
  std::mt19937_64 rng(20261208);
  for (int i = 0; i < 20000; ++i) {
    const size_t otherOutputs = static_cast<size_t>(rng() % 40);
    const uint64_t requestedFee = (rng() % 3) * parameters::MINIMUM_FEE;
    const uint64_t changeWanted = rng() % (5000 * C);
    const uint64_t available =
        changeWanted + xfgFeeToReserve(mainnet, otherOutputs, requestedFee, BLOCK_MAJOR_VERSION_11);
    XfgChange change;
    ASSERT_TRUE(settleXfgChange(mainnet, available, otherOutputs, requestedFee, BLOCK_MAJOR_VERSION_11, change));
    ASSERT_EQ(available, sum(change.amounts) + change.fee);
    ASSERT_GE(change.fee, requestedFee);
    ASSERT_GE(change.fee, mainnet.minimumFee(BLOCK_MAJOR_VERSION_11, otherOutputs + change.amounts.size()));
    for (uint64_t note : change.amounts) ASSERT_TRUE(isCanonicalNote(AssetType::XFG, note));
  }
}

// 999.9999 XFG has a nine in every decade from 0.0001 to 100 XFG, and a nine
// needs three notes: 7 decades x 3 = 21 notes, the most any change below the top
// note splits into. A wallet that selects wanted + reserve must always get at
// least `wanted` back with a fee inside the reserve, including where the change
// lands on that 21-note split; kMaxNotesBelowTopNote (28) has to cover it.
TEST_F(WalletOutputsTest, TheFeeReserveCoversTheWorstCaseChange) {
  const uint64_t worstChange = 9999999000ULL;
  std::vector<uint64_t> worstNotes;
  ASSERT_EQ(0u, splitIntoNotes(AssetType::XFG, worstChange, worstNotes));
  ASSERT_EQ(21u, worstNotes.size());

  bool reachedTheWorstSplit = false;
  for (size_t otherOutputs : {size_t(0), size_t(1), size_t(10)}) {
    const uint64_t reserve = xfgFeeToReserve(mainnet, otherOutputs, parameters::MINIMUM_FEE, BLOCK_MAJOR_VERSION_11);
    for (int64_t offset = -40000; offset <= 40000; offset += 1000) {
      const uint64_t wanted = worstChange - reserve + 1000 * (otherOutputs + 21) + offset;
      XfgChange change;
      ASSERT_TRUE(settleXfgChange(mainnet, wanted + reserve, otherOutputs, parameters::MINIMUM_FEE,
                                  BLOCK_MAJOR_VERSION_11, change));
      EXPECT_LE(change.fee, reserve) << "other " << otherOutputs << " offset " << offset;
      EXPECT_GE(sum(change.amounts), wanted) << "other " << otherOutputs << " offset " << offset;
      reachedTheWorstSplit = reachedTheWorstSplit || change.amounts.size() >= 21;
    }
  }
  EXPECT_TRUE(reachedTheWorstSplit);
}

TEST_F(WalletOutputsTest, SettleRefusesWhatCannotCoverTheFloor) {
  XfgChange change;
  const uint64_t floor = mainnet.minimumFee(BLOCK_MAJOR_VERSION_11, 20);
  EXPECT_FALSE(settleXfgChange(mainnet, floor - 1, 20, 0, BLOCK_MAJOR_VERSION_11, change));
  ASSERT_TRUE(settleXfgChange(mainnet, floor, 20, 0, BLOCK_MAJOR_VERSION_11, change));
  EXPECT_TRUE(change.amounts.empty());
  EXPECT_EQ(floor, change.fee);
}

TEST_F(WalletOutputsTest, AnAmountBeyondTheMoneySupplyIsRefusedNotSplit) {
  uint64_t unpaid = 0;
  EXPECT_NO_THROW(xfgOutputAmounts(mainnet, mainnet.moneySupply(), BLOCK_MAJOR_VERSION_11, unpaid));
  for (uint8_t version : {BLOCK_MAJOR_VERSION_10, BLOCK_MAJOR_VERSION_11}) {
    EXPECT_THROW(xfgOutputAmounts(mainnet, mainnet.moneySupply() + 1, version, unpaid), std::invalid_argument);
    EXPECT_THROW(xfgOutputAmounts(mainnet, std::numeric_limits<uint64_t>::max(), version, unpaid),
                 std::invalid_argument);
  }
}

TEST_F(WalletOutputsTest, ASplitIntoTooManyNotesIsRefusedNotAllocated) {
  const uint64_t topHeatNote = noteDenominations(AssetType::HEAT).front();
  const uint64_t topXfgNote = noteDenominations(AssetType::XFG).front();
  uint64_t unpaid = 0;
  EXPECT_EQ(kMaxNotesPerSplit, heatOutputAmounts(kMaxNotesPerSplit * topHeatNote, BLOCK_MAJOR_VERSION_11, unpaid).size());
  EXPECT_EQ(kMaxNotesPerSplit, xfgPayoutAmounts(kMaxNotesPerSplit * topXfgNote, BLOCK_MAJOR_VERSION_11, unpaid).size());

  const uint64_t topHeatBill = parameters::HEAT_BILL_DENOMINATIONS.front();
  EXPECT_THROW(heatOutputAmounts((kMaxNotesPerSplit + 1) * topHeatBill, BLOCK_MAJOR_VERSION_10, unpaid),
               std::invalid_argument);
  EXPECT_THROW(heatOutputAmounts((kMaxNotesPerSplit + 1) * topHeatNote, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  EXPECT_THROW(heatPayoutAmounts(std::numeric_limits<uint64_t>::max(), BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  EXPECT_THROW(xfgPayoutAmounts((kMaxNotesPerSplit + 1) * topXfgNote, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
}

TEST_F(WalletOutputsTest, TheRemainderOutputsCountTowardTheSplitBound) {
  const uint64_t topHeatNote = noteDenominations(AssetType::HEAT).front();
  const uint64_t topXfgNote = noteDenominations(AssetType::XFG).front();
  const uint64_t topHeatBill = parameters::HEAT_BILL_DENOMINATIONS.front();
  const uint64_t smallestHeatNote = smallestNote(AssetType::HEAT);
  const uint64_t smallestXfgNote = smallestNote(AssetType::XFG);
  const uint64_t smallestHeatBill = parameters::HEAT_BILL_DENOMINATIONS.back();
  uint64_t unpaid = 0;

  EXPECT_EQ(kMaxNotesPerSplit, heatOutputAmounts(kMaxNotesPerSplit * topHeatNote, BLOCK_MAJOR_VERSION_11, unpaid).size());
  EXPECT_EQ(kMaxNotesPerSplit, xfgPayoutAmounts(kMaxNotesPerSplit * topXfgNote, BLOCK_MAJOR_VERSION_11, unpaid).size());
  EXPECT_EQ(kMaxNotesPerSplit, heatOutputAmounts(kMaxNotesPerSplit * topHeatBill, BLOCK_MAJOR_VERSION_10, unpaid).size());

  EXPECT_THROW(heatOutputAmounts(kMaxNotesPerSplit * topHeatNote + smallestHeatNote, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  EXPECT_THROW(xfgPayoutAmounts(kMaxNotesPerSplit * topXfgNote + smallestXfgNote, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  EXPECT_THROW(heatOutputAmounts(kMaxNotesPerSplit * topHeatBill + smallestHeatBill, BLOCK_MAJOR_VERSION_10, unpaid),
               std::invalid_argument);

  const uint64_t severalSmallerHeatNotes = topHeatNote - smallestHeatNote;
  EXPECT_THROW(heatOutputAmounts(kMaxNotesPerSplit * topHeatNote + severalSmallerHeatNotes, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  const uint64_t severalSmallerXfgNotes = topXfgNote - smallestXfgNote;
  EXPECT_THROW(xfgPayoutAmounts(kMaxNotesPerSplit * topXfgNote + severalSmallerXfgNotes, BLOCK_MAJOR_VERSION_11, unpaid),
               std::invalid_argument);
  const uint64_t severalSmallerBills = topHeatBill - smallestHeatBill;
  EXPECT_THROW(heatOutputAmounts(kMaxNotesPerSplit * topHeatBill + severalSmallerBills, BLOCK_MAJOR_VERSION_10, unpaid),
               std::invalid_argument);

  const uint64_t belowSmallestBill = smallestHeatBill - 1;
  EXPECT_EQ(kMaxNotesPerSplit,
            heatOutputAmounts(kMaxNotesPerSplit * topHeatBill + belowSmallestBill, BLOCK_MAJOR_VERSION_10, unpaid).size());
}

TEST_F(WalletOutputsTest, ChangeWhoseRemainderOutputsExceedTheBoundIsNotSettled) {
  const uint64_t topXfgNote = noteDenominations(AssetType::XFG).front();
  const uint64_t fee = mainnet.minimumFee(BLOCK_MAJOR_VERSION_11, 0);
  XfgChange change;
  const uint64_t tooManyNotes = kMaxNotesPerSplit * topXfgNote + smallestNote(AssetType::XFG);
  EXPECT_FALSE(settleXfgChange(mainnet, tooManyNotes + fee, 0, fee, BLOCK_MAJOR_VERSION_11, change));
}

TEST_F(WalletOutputsTest, ChangeThatWrappedBelowZeroIsNotSettled) {
  XfgChange change;
  const uint64_t wrapped = 5 - 7ull;
  EXPECT_FALSE(settleXfgChange(mainnet, wrapped, 1, parameters::MINIMUM_FEE, BLOCK_MAJOR_VERSION_11, change));
  EXPECT_FALSE(settleXfgChange(mainnet, std::numeric_limits<uint64_t>::max(), 0, 0, BLOCK_MAJOR_VERSION_11, change));
}

TEST_F(WalletOutputsTest, ChangeSettlesBelowTheReserveWhenTheLeftoverIsEnough) {
  const size_t otherOutputs = 1;
  const uint64_t fee = mainnet.minimumFee(BLOCK_MAJOR_VERSION_11, otherOutputs);
  for (uint64_t wantedChange : {uint64_t(0), uint64_t(1000), uint64_t(3000), uint64_t(98765000), 7 * C}) {
    uint64_t unpaid = 0;
    const size_t changeNotes = xfgOutputAmounts(mainnet, wantedChange, BLOCK_MAJOR_VERSION_11, unpaid).size();
    const uint64_t floor = mainnet.minimumFee(BLOCK_MAJOR_VERSION_11, otherOutputs + changeNotes);
    const uint64_t available = wantedChange + std::max(fee, floor);
    ASSERT_LT(available, wantedChange + xfgFeeToReserve(mainnet, otherOutputs, fee, BLOCK_MAJOR_VERSION_11));
    XfgChange change;
    ASSERT_TRUE(settleXfgChange(mainnet, available, otherOutputs, fee, BLOCK_MAJOR_VERSION_11, change)) << wantedChange;
    EXPECT_EQ(available, sum(change.amounts) + change.fee);
    EXPECT_GE(change.fee, mainnet.minimumFee(BLOCK_MAJOR_VERSION_11, otherOutputs + change.amounts.size()));
  }
}

TEST_F(WalletOutputsTest, V11OnlyFormsAreRefusedWhileTheNextBlockIsBeforeV11) {
  const uint32_t lastV10Height = testnet.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  ASSERT_GE(walletRulesVersion(testnet, 1), BLOCK_MAJOR_VERSION_11);
  EXPECT_TRUE(v11OnlyFormsNotYetValid(testnet, 1));
  EXPECT_TRUE(v11OnlyFormsNotYetValid(testnet, lastV10Height));
  EXPECT_FALSE(v11OnlyFormsNotYetValid(testnet, lastV10Height + 1));

  const uint32_t fork = parameters::UPGRADE_HEIGHT_V11;
  EXPECT_FALSE(v11OnlyFormsNotYetValid(mainnet, fork - 180));
  EXPECT_TRUE(v11OnlyFormsNotYetValid(mainnet, fork - 179));
  EXPECT_FALSE(v11OnlyFormsNotYetValid(mainnet, fork + 1));

  const std::string refusal = v11OnlyFormRefusal(testnet, "A note fusion");
  EXPECT_NE(std::string::npos, refusal.find(std::to_string(lastV10Height + 1))) << refusal;
}
