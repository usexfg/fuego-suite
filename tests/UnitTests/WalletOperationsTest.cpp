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

#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Logging/ConsoleLogger.h"
#include "WalletLegacy/WalletOperations.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Account.h"
#include "crypto/crypto.h"

using namespace CryptoNote;

namespace {

AccountPublicAddress randomAddress() {
  AccountPublicAddress address;
  Crypto::SecretKey unused;
  Crypto::generate_keys(address.spendPublicKey, unused);
  Crypto::generate_keys(address.viewPublicKey, unused);
  return address;
}

std::vector<TransactionExtraField> extraFieldsOf(const WalletSendPlan& plan) {
  std::vector<TransactionExtraField> fields;
  EXPECT_TRUE(parseTransactionExtra(std::vector<uint8_t>(plan.extra.begin(), plan.extra.end()), fields));
  return fields;
}

template <typename Field>
const Field* findField(const std::vector<TransactionExtraField>& fields) {
  for (const auto& field : fields) {
    if (field.type() == typeid(Field)) {
      return &boost::get<Field>(field);
    }
  }
  return nullptr;
}

class MainnetWalletOperations : public ::testing::Test {
protected:
  MainnetWalletOperations()
      : currency(CurrencyBuilder(logger).currency()),
        subaddress(currency.subAddressAsString(randomAddress())),
        masterAddress(currency.accountAddressAsString(randomAddress())) {}

  Logging::ConsoleLogger logger;
  Currency currency;
  const std::string subaddress;
  const std::string masterAddress;
};

TEST_F(MainnetWalletOperations, AliasFromV12BurnsTheRegistrationFee) {
  const WalletSendPlan plan = planAliasRegistration(currency, "firenode", subaddress, BLOCK_MAJOR_VERSION_12);
  EXPECT_EQ(currency.minimumFee() + parameters::ALIAS_REGISTRATION_FEE, plan.fee);
  ASSERT_EQ(1u, plan.transfers.size());
  EXPECT_EQ(subaddress, plan.transfers[0].address);
  EXPECT_EQ(static_cast<int64_t>(currency.minimumFee()), plan.transfers[0].amount);

  const auto fields = extraFieldsOf(plan);
  const auto* burn = findField<TransactionExtraRemintBurn>(fields);
  ASSERT_NE(nullptr, burn);
  EXPECT_EQ(parameters::ALIAS_REGISTRATION_FEE, burn->amountXfg);
  const auto* registration = findField<TransactionExtraAliasRegistration>(fields);
  ASSERT_NE(nullptr, registration);
  EXPECT_EQ("firenode", registration->alias);
  EXPECT_EQ(subaddress, registration->ownerAddress);
  AccountPublicAddress owner;
  bool ownerIsSubaddress = false;
  ASSERT_TRUE(currency.parseAccountAddressString(subaddress, owner, ownerIsSubaddress));
  uint8_t preimage[64];
  memcpy(preimage, &owner.spendPublicKey, 32);
  memcpy(preimage + 32, &owner.viewPublicKey, 32);
  EXPECT_EQ(Crypto::cn_fast_hash(preimage, sizeof(preimage)), registration->addressHash)
      << "the owner hash is the published subaddress's key hash";
}

TEST_F(MainnetWalletOperations, AliasBeforeV12IsRefused) {
  for (uint8_t version : {BLOCK_MAJOR_VERSION_10, BLOCK_MAJOR_VERSION_11}) {
    EXPECT_THROW(planAliasRegistration(currency, "firenode", subaddress, version), std::invalid_argument);
    EXPECT_THROW(planAliasRegistration(currency, "firenode", masterAddress, version), std::invalid_argument);
  }
}

TEST_F(MainnetWalletOperations, AliasNamesFollowTheConsensusRule) {
  EXPECT_TRUE(isValidAliasName("fire&n0d"));
  EXPECT_FALSE(isValidAliasName("Firenode"));
  EXPECT_FALSE(isValidAliasName("firenod"));
  EXPECT_FALSE(isValidAliasName("firenodes"));
  EXPECT_THROW(planAliasRegistration(currency, "fire-nod", subaddress, BLOCK_MAJOR_VERSION_12), std::invalid_argument);
}

TEST_F(MainnetWalletOperations, DevDonationBurnsTheAmountOnTopOfTheFee) {
  const uint64_t amount = 25 * parameters::COIN;
  const WalletSendPlan plan = planDevDonation(currency, masterAddress, amount);
  EXPECT_EQ(currency.minimumFee() + amount, plan.fee);
  ASSERT_EQ(1u, plan.transfers.size());
  EXPECT_EQ(masterAddress, plan.transfers[0].address);
  const auto fields = extraFieldsOf(plan);
  const auto* burn = findField<TransactionExtraRemintBurn>(fields);
  ASSERT_NE(nullptr, burn);
  EXPECT_EQ(amount, burn->amountXfg);
}

TEST_F(MainnetWalletOperations, DevDonationRefusesAmountsOutsideTheMoneySupply) {
  EXPECT_THROW(planDevDonation(currency, masterAddress, 0), std::invalid_argument);
  EXPECT_THROW(planDevDonation(currency, masterAddress, parameters::MONEY_SUPPLY + 1), std::invalid_argument);
  EXPECT_THROW(planDevDonation(currency, masterAddress, UINT64_MAX), std::invalid_argument);
}

TEST(PaymentSubaddressIndex, ExplicitIndexIsKept) {
  SubaddressIndex index;
  EXPECT_EQ("", choosePaymentSubaddressIndex({"2", "5"}, {{0, 1}, {0, 2}}, index));
  EXPECT_EQ(2u, index.major);
  EXPECT_EQ(5u, index.minor);
}

TEST(PaymentSubaddressIndex, NoArgumentsTakesTheNextMinorUnderMajorZero) {
  SubaddressIndex index;
  EXPECT_EQ("", choosePaymentSubaddressIndex({}, {{0, 1}, {0, 4}, {2, 9}, {1, 7}}, index));
  EXPECT_EQ(0u, index.major);
  EXPECT_EQ(5u, index.minor);
}

TEST(PaymentSubaddressIndex, RefusesThePrimaryAndBadArguments) {
  SubaddressIndex index;
  EXPECT_NE("", choosePaymentSubaddressIndex({"0", "0"}, {}, index));
  EXPECT_NE("", choosePaymentSubaddressIndex({"2"}, {}, index));
  EXPECT_NE("", choosePaymentSubaddressIndex({"-1", "2"}, {}, index));
  EXPECT_NE("", choosePaymentSubaddressIndex({"4294967296", "2"}, {}, index));
  EXPECT_NE("", choosePaymentSubaddressIndex({}, {{0, ALIAS_MINOR_BASE - 1}}, index));
}

TEST(PaymentSubaddressIndex, NeverReachesTheAliasOwnerRange) {
  SubaddressIndex index;
  EXPECT_NE("", choosePaymentSubaddressIndex({"0", "2147483648"}, {}, index));
  EXPECT_NE("", choosePaymentSubaddressIndex({"0", "4294967295"}, {}, index));
  EXPECT_EQ("", choosePaymentSubaddressIndex({"0", "2147483647"}, {}, index));
  EXPECT_EQ("", choosePaymentSubaddressIndex({"1", "2147483648"}, {}, index));
  EXPECT_EQ("", choosePaymentSubaddressIndex({}, {{0, 1}, {0, ALIAS_MINOR_BASE}, {0, ALIAS_MINOR_BASE + 3}}, index));
  EXPECT_EQ(0u, index.major);
  EXPECT_EQ(2u, index.minor);
}

}

namespace {

SwapNoteDestination noteTo(uint64_t amount) {
  SwapNoteDestination note;
  Crypto::SecretKey unused;
  Crypto::generate_keys(note.key, unused);
  note.amount = amount;
  return note;
}

}

TEST(SwapNoteFunding, AcceptsOneToThirtyTwoCanonicalNotes) {
  EXPECT_EQ("", swapNoteFundingRefusal({noteTo(1000)}));
  std::vector<SwapNoteDestination> full;
  for (int i = 0; i < 32; ++i) full.push_back(noteTo(10000000000ULL));
  EXPECT_EQ("", swapNoteFundingRefusal(full));
}

TEST(SwapNoteFunding, RefusesNoNotesAndMoreThanThirtyTwo) {
  EXPECT_NE("", swapNoteFundingRefusal({}));
  std::vector<SwapNoteDestination> tooMany;
  for (int i = 0; i < 33; ++i) tooMany.push_back(noteTo(10000000000ULL));
  EXPECT_NE("", swapNoteFundingRefusal(tooMany));
}

TEST(SwapNoteFunding, RefusesNonCanonicalAmounts) {
  EXPECT_NE("", swapNoteFundingRefusal({noteTo(1001)}));
  EXPECT_NE("", swapNoteFundingRefusal({noteTo(0)}));
  EXPECT_NE("", swapNoteFundingRefusal({noteTo(2000)}));
}

TEST(SwapNoteFunding, RefusesRepeatedKeys) {
  SwapNoteDestination first = noteTo(1000);
  SwapNoteDestination second = noteTo(3000);
  second.key = first.key;
  EXPECT_NE("", swapNoteFundingRefusal({first, second}));
}

TEST(SwapNoteFunding, RefusesKeysThatAreNotPrimeOrderPoints) {
  SwapNoteDestination note = noteTo(1000);
  note.key = Crypto::PublicKey{};
  EXPECT_NE("", swapNoteFundingRefusal({note}));
  std::fill(note.key.data, note.key.data + sizeof(note.key.data), 0xff);
  EXPECT_NE("", swapNoteFundingRefusal({note}));
}

TEST(SwapNoteFunding, TransactionPaysExactlyTheRequestedKeys) {
  Logging::ConsoleLogger logger;
  AccountBase sender;
  sender.generate();
  const AccountKeys& keys = sender.getAccountKeys();

  KeyPair realOutput = generateKeyPair();
  TransactionSourceEntry source;
  source.amount = 100000000000ULL;
  source.realTransactionPublicKey = generateKeyPair().publicKey;
  source.realOutputIndexInTransaction = 0;
  Crypto::KeyDerivation derivation;
  ASSERT_TRUE(Crypto::generate_key_derivation(source.realTransactionPublicKey, keys.viewSecretKey, derivation));
  Crypto::PublicKey ownOutputKey;
  ASSERT_TRUE(Crypto::derive_public_key(derivation, 0, keys.address.spendPublicKey, ownOutputKey));
  source.outputs.push_back(std::make_pair(0u, ownOutputKey));
  source.realOutput = 0;

  const std::vector<SwapNoteDestination> notes = {noteTo(1000), noteTo(30000), noteTo(1000000)};
  std::vector<TransactionDestinationEntry> destinations;
  for (const SwapNoteDestination& note : notes) {
    TransactionDestinationEntry destination(note.amount, keys.address);
    destination.hasFixedOutputKey = true;
    destination.fixedOutputKey = note.key;
    destinations.push_back(destination);
  }
  TransactionDestinationEntry change(source.amount - 1031000 - 100000, keys.address);
  destinations.push_back(change);

  Transaction tx;
  Crypto::SecretKey transactionSK;
  ASSERT_TRUE(constructTransaction(keys, {source}, destinations, std::vector<uint8_t>(), tx, 0, logger, transactionSK));

  std::set<Crypto::PublicKey> paid;
  for (const TransactionOutput& output : tx.outputs) {
    paid.insert(boost::get<KeyOutput>(output.target).key);
  }
  for (const SwapNoteDestination& note : notes) {
    EXPECT_EQ(1u, paid.count(note.key));
  }
  uint64_t toNotes = 0;
  for (const TransactionOutput& output : tx.outputs) {
    if (paid.count(boost::get<KeyOutput>(output.target).key) && std::any_of(notes.begin(), notes.end(), [&](const SwapNoteDestination& n) { return n.key == boost::get<KeyOutput>(output.target).key; })) {
      toNotes += output.amount;
    }
  }
  EXPECT_EQ(1031000u, toNotes);
}
