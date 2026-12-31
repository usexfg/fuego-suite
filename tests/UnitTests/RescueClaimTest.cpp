// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "Common/StringTools.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/RescueClaim.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Wallet/Seed26.h"
#include "crypto/CurveRoot.h"
#include "crypto/subaddress.h"

extern "C" {
#include "crypto/crypto-ops.h"
}

using namespace CryptoNote;

namespace {

const char* const REFUSALS[] = {"None",
                                "UnknownSecretKind",
                                "SecretNotUsable",
                                "AddressNotUsable",
                                "OutputKeyOutsideGroup",
                                "TransactionKeyInvalid",
                                "NoteNotOwned"};

std::string nameOf(RescueRefusal refusal) {
  return REFUSALS[static_cast<size_t>(refusal)];
}

#define EXPECT_REFUSED(expected, check)                       \
  do {                                                        \
    const RescueCheck result = (check);                       \
    EXPECT_EQ(nameOf(expected), nameOf(result.refusal));      \
    EXPECT_EQ(Crypto::KeyImage{}, result.keyImage);           \
  } while (0)

std::array<uint8_t, 32> bytesOf(const Crypto::SecretKey& key) {
  std::array<uint8_t, 32> bytes;
  std::memcpy(bytes.data(), &key, bytes.size());
  return bytes;
}

std::array<uint8_t, 32> bytesFromHex(const std::string& hex) {
  std::array<uint8_t, 32> bytes{};
  const std::string decoded = Common::asString(Common::fromHex(hex));
  EXPECT_EQ(bytes.size(), decoded.size());
  std::copy(decoded.begin(), decoded.end(), bytes.begin());
  return bytes;
}

RescueSecret secretOf(RescueSecretKind kind, const std::array<uint8_t, 32>& bytes) {
  RescueSecret secret;
  secret.kind = kind;
  secret.bytes = bytes;
  return secret;
}

struct Owner {
  AccountKeys keys;
  RescueSecret secret;
};

Owner owner25() {
  AccountBase account;
  account.generate();
  return Owner{account.getAccountKeys(), secretOf(RescueSecretKind::SpendKey25, bytesOf(account.getAccountKeys().spendSecretKey))};
}

Owner owner26() {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  Seed26::DerivedKeys derived;
  EXPECT_TRUE(Seed26::deriveKeys(seed, derived));
  Owner owner;
  owner.keys.address.spendPublicKey = derived.spendPublicKey;
  owner.keys.address.viewPublicKey = derived.viewPublicKey;
  owner.keys.spendSecretKey = derived.spendSecretKey;
  owner.keys.viewSecretKey = derived.viewSecretKey;
  const Crypto::CurveRoot root = Seed26::deriveCurveRoot(seed);
  owner.secret.kind = RescueSecretKind::CurveRoot26;
  std::copy(root.data(), root.data() + Crypto::CURVE_ROOT_SIZE, owner.secret.bytes.begin());
  return owner;
}

const RescueAddress MAIN{};
const RescueAddress V1{RescueAddressForm::SubaddressV1, 3, 7};
const RescueAddress V2{RescueAddressForm::SubaddressV2, 3, 7};

// The keys the wallet subscribes for an address, as WalletLegacy::registerSubAddress builds them.
AccountKeys walletKeysFor(const Owner& owner, const RescueAddress& address) {
  if (address.form == RescueAddressForm::Main) {
    return owner.keys;
  }
  const auto derive = address.form == RescueAddressForm::SubaddressV1 ? Crypto::deriveSubAddressKeys
                                                                      : Crypto::deriveSubAddressKeysV2;
  const Crypto::SubAddressKeys derived = derive(owner.keys.viewSecretKey, owner.keys.address.spendPublicKey,
                                                &owner.keys.spendSecretKey, address.major, address.minor);
  AccountKeys keys = owner.keys;
  keys.address.spendPublicKey = derived.spendPublicKey;
  keys.spendSecretKey = derived.spendSecretKey;
  return keys;
}

TransactionDestinationEntry destinationOf(const Owner& owner, const RescueAddress& address) {
  TransactionDestinationEntry destination;
  destination.amount = 1;
  destination.addr = owner.keys.address;
  destination.isSubaddress = address.form == RescueAddressForm::SubaddressV2;
  if (address.form != RescueAddressForm::Main) {
    const auto derive = address.form == RescueAddressForm::SubaddressV1 ? Crypto::deriveSubAddressKeys
                                                                        : Crypto::deriveSubAddressKeysV2;
    const Crypto::SubAddressKeys derived =
        derive(owner.keys.viewSecretKey, owner.keys.address.spendPublicKey, nullptr, address.major, address.minor);
    destination.addr.spendPublicKey = derived.spendPublicKey;
    destination.addr.viewPublicKey = derived.viewPublicKey;
  }
  return destination;
}

// A payment as a sender's wallet builds it, who knows only the published addresses.
std::vector<RescuedNote> notesPaidTo(const std::vector<TransactionDestinationEntry>& destinations) {
  const Owner sender = owner25();
  const KeyPair txKeys = generateKeyPair();
  SubaddressOutputPlan plan;
  EXPECT_TRUE(planSubaddressOutputs(txKeys.secretKey, txKeys.publicKey, sender.keys.viewSecretKey,
                                    sender.keys.address.spendPublicKey, destinations, plan));
  std::vector<RescuedNote> notes;
  for (size_t i = 0; i < destinations.size(); ++i) {
    RescuedNote note;
    note.outputIndex = static_cast<uint32_t>(i);
    note.transactionKey = plan.txKeys.additionalPubKeys.empty() ? plan.mainTxPubKey : plan.txKeys.additionalPubKeys[i];
    EXPECT_TRUE(derivePlannedOutputKey(destinations[i], plan, i, note.outputKey));
    notes.push_back(note);
  }
  return notes;
}

RescuedNote notePaidTo(const Owner& owner, const RescueAddress& address) {
  const TransactionDestinationEntry elsewhere = destinationOf(owner25(), MAIN);
  return notesPaidTo({elsewhere, elsewhere, destinationOf(owner, address)})[2];
}

Crypto::KeyImage walletKeyImage(const Owner& owner, const RescueAddress& address, const RescuedNote& note) {
  KeyPair ephemeral;
  Crypto::KeyImage image;
  EXPECT_TRUE(generate_key_image_helper(walletKeysFor(owner, address), note.transactionKey, note.outputIndex, ephemeral,
                                        image));
  EXPECT_EQ(note.outputKey, ephemeral.publicKey);
  return image;
}

Crypto::SecretKey noteSecretOf(const Owner& owner, const RescueAddress& address, const RescuedNote& note) {
  KeyPair ephemeral;
  Crypto::KeyImage image;
  EXPECT_TRUE(generate_key_image_helper(walletKeysFor(owner, address), note.transactionKey, note.outputIndex, ephemeral,
                                        image));
  return ephemeral.secretKey;
}

VaultPublicKey vaultKey(uint8_t fill) {
  VaultPublicKey key;
  key.fill(fill);
  return key;
}

std::vector<std::vector<std::string>> readRows(const std::string& name) {
  std::ifstream file(std::string(RESCUE_DATA_DIR) + "/" + name);
  EXPECT_TRUE(file.is_open()) << name;
  std::vector<std::vector<std::string>> rows;
  std::string line;
  while (std::getline(file, line)) {
    std::stringstream stream(line);
    std::vector<std::string> columns;
    std::string column;
    while (std::getline(stream, column, '\t')) columns.push_back(column);
    rows.push_back(columns);
  }
  return rows;
}

TEST(RescueTicket, MatchesPythonReferenceVectors) {
  const auto rows = readRows("rescue_ticket_vectors.txt");
  ASSERT_EQ(12u, rows.size());
  for (const auto& row : rows) {
    ASSERT_EQ(5u, row.size());
    const RescueSecret secret = secretOf(static_cast<RescueSecretKind>(std::stoi(row[1])), bytesFromHex(row[2]));
    const Crypto::Hash ticket = rescueTicket(std::stoull(row[0], nullptr, 16), secret, bytesFromHex(row[3]));
    EXPECT_EQ(row[4], Common::podToHex(ticket));
  }
}

TEST(RescueTicket, EveryFieldChangesTheTicket) {
  const RescueSecret secret = secretOf(RescueSecretKind::CurveRoot26, vaultKey(1));
  std::set<std::string> tickets;
  const auto add = [&tickets](uint64_t networkId, const RescueSecret& s, const VaultPublicKey& vault) {
    tickets.insert(Common::podToHex(rescueTicket(networkId, s, vault)));
  };
  add(5, secret, vaultKey(2));
  for (size_t bit = 0; bit < 64; ++bit) add(5 ^ (uint64_t(1) << bit), secret, vaultKey(2));
  add(5, secretOf(RescueSecretKind::SpendKey25, secret.bytes), vaultKey(2));
  for (size_t i = 0; i < 32; ++i) {
    RescueSecret changedSecret = secret;
    changedSecret.bytes[i] ^= 1;
    add(5, changedSecret, vaultKey(2));
    VaultPublicKey changedVault = vaultKey(2);
    changedVault[i] ^= 1;
    add(5, secret, changedVault);
  }
  EXPECT_EQ(1u + 64u + 1u + 64u, tickets.size());
}

TEST(RescueClaim, GivesTheWalletsOwnKeyImageForEveryAddressForm) {
  for (const Owner& owner : {owner25(), owner26()}) {
    for (const RescueAddress& address : {MAIN, V1, V2}) {
      const RescuedNote note = notePaidTo(owner, address);
      const RescueCheck check = checkRescueClaim(owner.secret, note, address);
      ASSERT_EQ("None", nameOf(check.refusal));
      EXPECT_EQ(walletKeyImage(owner, address, note), check.keyImage);
    }
  }
}

TEST(RescueClaim, CoversTransactionsWithOneKeyPerOutput) {
  const Owner owner = owner26();
  const RescueAddress otherV2{RescueAddressForm::SubaddressV2, 0, 1};
  const std::vector<RescueAddress> addresses{V2, otherV2, MAIN, V1};
  std::vector<TransactionDestinationEntry> destinations;
  for (const RescueAddress& address : addresses) destinations.push_back(destinationOf(owner, address));
  const std::vector<RescuedNote> notes = notesPaidTo(destinations);
  ASSERT_NE(notes[0].transactionKey, notes[1].transactionKey);
  for (size_t i = 0; i < notes.size(); ++i) {
    const RescueCheck check = checkRescueClaim(owner.secret, notes[i], addresses[i]);
    ASSERT_EQ("None", nameOf(check.refusal)) << i;
    EXPECT_EQ(walletKeyImage(owner, addresses[i], notes[i]), check.keyImage);
  }
}

TEST(RescueClaim, CoversHeatNotesForEveryAddressForm) {
  for (const Owner& owner : {owner25(), owner26()}) {
    for (const RescueAddress& address : {MAIN, V1, V2}) {
      const TransactionDestinationEntry destination = destinationOf(owner, address);
      RescuedNote note;
      note.outputIndex = 4;
      OutputTxKey sent;
      ASSERT_TRUE(deriveOutputTxKey(generateKeyPair().secretKey, note.outputIndex, destination.addr,
                                    destination.isSubaddress, sent));
      note.transactionKey = sent.txPublicKey;
      ASSERT_TRUE(deriveCommitmentOutputKey(sent.derivation, note.outputIndex, destination.addr.spendPublicKey, note.outputKey));

      Crypto::KeyDerivation walletDerivation;
      ASSERT_TRUE(Crypto::generate_key_derivation(note.transactionKey, owner.keys.viewSecretKey, walletDerivation));
      CommitmentSpendKeys walletSpend;
      ASSERT_TRUE(resolveCommitmentSpendKeys(walletDerivation, note.outputIndex, note.outputKey,
                                             walletKeysFor(owner, address).spendSecretKey, walletSpend));

      const RescueCheck check = checkRescueClaim(owner.secret, note, address);
      ASSERT_EQ("None", nameOf(check.refusal));
      EXPECT_EQ(walletSpend.keyImage, check.keyImage);
    }
  }
}

TEST(RescueClaim, RefusesWhatDoesNotBelongToTheSecret) {
  for (const Owner& owner : {owner25(), owner26()}) {
    const RescuedNote note = notePaidTo(owner, V2);
    RescuedNote wrongOutput = note;
    ++wrongOutput.outputIndex;
    EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(owner.secret, wrongOutput, V2));
    RescuedNote wrongTransaction = note;
    wrongTransaction.transactionKey = generateKeyPair().publicKey;
    EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(owner.secret, wrongTransaction, V2));
    EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(owner.secret, note, MAIN));
    EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(owner.secret, note, V1));
    EXPECT_REFUSED(RescueRefusal::NoteNotOwned,
                   checkRescueClaim(owner.secret, note, RescueAddress{RescueAddressForm::SubaddressV2, 7, 3}));
    EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(owner.secret, notePaidTo(owner26(), V2), V2));
  }
}

TEST(RescueClaim, RefusesTheOtherSecretKind) {
  const Owner legacy = owner25();
  const Owner seeded = owner26();
  EXPECT_REFUSED(RescueRefusal::NoteNotOwned,
                 checkRescueClaim(secretOf(RescueSecretKind::CurveRoot26, legacy.secret.bytes), notePaidTo(legacy, MAIN), MAIN));
  const RescueCheck asSpendKey =
      checkRescueClaim(secretOf(RescueSecretKind::SpendKey25, seeded.secret.bytes), notePaidTo(seeded, MAIN), MAIN);
  EXPECT_NE("None", nameOf(asSpendKey.refusal));
  EXPECT_REFUSED(RescueRefusal::UnknownSecretKind,
                 checkRescueClaim(secretOf(static_cast<RescueSecretKind>(0), legacy.secret.bytes), notePaidTo(legacy, MAIN), MAIN));
  EXPECT_REFUSED(RescueRefusal::UnknownSecretKind,
                 checkRescueClaim(secretOf(static_cast<RescueSecretKind>(3), legacy.secret.bytes), notePaidTo(legacy, MAIN), MAIN));
}

TEST(RescueClaim, RefusesSecretsWithASecondSpelling) {
  const Owner owner = owner25();
  const RescuedNote note = notePaidTo(owner, MAIN);
  const std::array<uint8_t, 32> groupOrder =
      bytesFromHex("edd3f55c1a631258d69cf7a2def9de1400000000000000000000000000000010");
  RescueSecret respelled = owner.secret;
  unsigned carry = 0;
  for (size_t i = 0; i < respelled.bytes.size(); ++i) {
    carry += respelled.bytes[i] + groupOrder[i];
    respelled.bytes[i] = static_cast<uint8_t>(carry);
    carry >>= 8;
  }
  ASSERT_EQ(0u, carry);
  EXPECT_REFUSED(RescueRefusal::SecretNotUsable, checkRescueClaim(respelled, note, MAIN));
  EXPECT_REFUSED(RescueRefusal::SecretNotUsable, checkRescueClaim(secretOf(RescueSecretKind::SpendKey25, groupOrder), note, MAIN));
  EXPECT_REFUSED(RescueRefusal::SecretNotUsable, checkRescueClaim(secretOf(RescueSecretKind::SpendKey25, {}), note, MAIN));
}

TEST(RescueClaim, RefusesAddressesNoWalletHandsOut) {
  const Owner owner = owner26();
  const RescuedNote note = notePaidTo(owner, MAIN);
  for (const RescueAddress& address :
       {RescueAddress{RescueAddressForm::Main, 0, 1}, RescueAddress{RescueAddressForm::Main, 1, 0},
        RescueAddress{RescueAddressForm::SubaddressV1, 0, 0}, RescueAddress{RescueAddressForm::SubaddressV2, 0, 0},
        RescueAddress{static_cast<RescueAddressForm>(3), 1, 1}}) {
    EXPECT_REFUSED(RescueRefusal::AddressNotUsable, checkRescueClaim(owner.secret, note, address));
  }
}

Crypto::PublicKey keyFromHex(const std::string& hex) {
  Crypto::PublicKey key;
  EXPECT_TRUE(Common::podFromHex(hex, key));
  return key;
}

const char IDENTITY[] = "0100000000000000000000000000000000000000000000000000000000000000";
const char ORDER_FOUR[] = "0000000000000000000000000000000000000000000000000000000000000000";
const char OFF_CURVE[] = "0200000000000000000000000000000000000000000000000000000000000000";

Crypto::PublicKey plusOrderFourPoint(const Crypto::PublicKey& key) {
  ge_p3 point;
  ge_p3 torsion;
  const Crypto::PublicKey orderFour = keyFromHex(ORDER_FOUR);
  EXPECT_EQ(0, ge_frombytes_vartime(&point, key.data));
  EXPECT_EQ(0, ge_frombytes_vartime(&torsion, orderFour.data));
  ge_cached cached;
  ge_p3_to_cached(&cached, &torsion);
  ge_p1p1 sum;
  ge_add(&sum, &point, &cached);
  ge_p3 result;
  ge_p1p1_to_p3(&result, &sum);
  Crypto::PublicKey encoded;
  ge_p3_tobytes(encoded.data, &result);
  return encoded;
}

TEST(RescueClaim, RefusesOutputKeysOutsideTheGroup) {
  const Owner owner = owner26();
  const RescuedNote note = notePaidTo(owner, MAIN);
  for (const Crypto::PublicKey& key :
       {plusOrderFourPoint(note.outputKey), keyFromHex(IDENTITY), keyFromHex(ORDER_FOUR), keyFromHex(OFF_CURVE)}) {
    RescuedNote damaged = note;
    damaged.outputKey = key;
    EXPECT_REFUSED(RescueRefusal::OutputKeyOutsideGroup, checkRescueClaim(owner.secret, damaged, MAIN));
  }
}

TEST(RescueClaim, ASenderCannotMakeANoteUnrescuableThroughTheTransactionKey) {
  const Owner owner = owner26();
  RescuedNote note = notePaidTo(owner, MAIN);
  note.transactionKey = plusOrderFourPoint(note.transactionKey);
  const RescueCheck check = checkRescueClaim(owner.secret, note, MAIN);
  ASSERT_EQ("None", nameOf(check.refusal));
  EXPECT_EQ(walletKeyImage(owner, MAIN, note), check.keyImage);

  note.transactionKey = keyFromHex(OFF_CURVE);
  EXPECT_REFUSED(RescueRefusal::TransactionKeyInvalid, checkRescueClaim(owner.secret, note, MAIN));
}

// From here on the thief takes discrete logarithms: the test hands over the scalars.

Crypto::SecretKey spendKeyFittingTheNote(const Crypto::SecretKey& chosenView, const RescuedNote& note,
                                         const Crypto::SecretKey& noteSecret) {
  Crypto::KeyDerivation derivation;
  EXPECT_TRUE(Crypto::generate_key_derivation(note.transactionKey, chosenView, derivation));
  Crypto::PublicKey ignored;
  Crypto::EllipticCurveScalar offset;
  EXPECT_TRUE(Crypto::underive_public_key_and_get_scalar(derivation, note.outputIndex, note.outputKey, ignored, offset));
  Crypto::SecretKey spend;
  sc_sub(spend.data, noteSecret.data, offset.data);
  return spend;
}

TEST(RescueThief, ANotesOwnKeyIsNotEnough) {
  for (const Owner& owner : {owner25(), owner26()}) {
    const RescuedNote note = notePaidTo(owner, MAIN);
    const Crypto::SecretKey noteSecret = noteSecretOf(owner, MAIN, note);
    for (RescueSecretKind kind : {RescueSecretKind::SpendKey25, RescueSecretKind::CurveRoot26}) {
      EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(secretOf(kind, bytesOf(noteSecret)), note, MAIN));
    }
    for (int attempt = 0; attempt < 500; ++attempt) {
      const Crypto::SecretKey chosenView = generateKeyPair().secretKey;
      const Crypto::SecretKey fittingSpend = spendKeyFittingTheNote(chosenView, note, noteSecret);

      KeyPair forged;
      Crypto::KeyImage image;
      AccountKeys forgedAccount;
      forgedAccount.viewSecretKey = chosenView;
      forgedAccount.spendSecretKey = fittingSpend;
      ASSERT_TRUE(Crypto::secret_key_to_public_key(fittingSpend, forgedAccount.address.spendPublicKey));
      ASSERT_TRUE(generate_key_image_helper(forgedAccount, note.transactionKey, note.outputIndex, forged, image));
      ASSERT_EQ(note.outputKey, forged.publicKey) << "the pair must fit, or the test proves nothing";

      for (RescueSecretKind kind : {RescueSecretKind::SpendKey25, RescueSecretKind::CurveRoot26}) {
        EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(secretOf(kind, bytesOf(fittingSpend)), note, MAIN));
      }
    }
  }
}

TEST(RescueThief, BothCurveKeysOfA26WordWalletAreNotEnough) {
  const Owner owner = owner26();
  for (const RescueAddress& address : {MAIN, V1, V2}) {
    const RescuedNote note = notePaidTo(owner, address);
    for (const Crypto::SecretKey& known : {owner.keys.spendSecretKey, owner.keys.viewSecretKey}) {
      for (RescueSecretKind kind : {RescueSecretKind::SpendKey25, RescueSecretKind::CurveRoot26}) {
        EXPECT_REFUSED(RescueRefusal::NoteNotOwned, checkRescueClaim(secretOf(kind, bytesOf(known)), note, address));
      }
    }
  }
}

TEST(RescueThief, KnownLimitThe25WordSpendKeyClaimsAndOnlyTheEarlierTicketDecides) {
  const Owner owner = owner25();
  const RescuedNote note = notePaidTo(owner, MAIN);
  const RescueSecret stolen = secretOf(RescueSecretKind::SpendKey25, bytesOf(owner.keys.spendSecretKey));
  EXPECT_EQ("None", nameOf(checkRescueClaim(stolen, note, MAIN).refusal));

  const FiledTicket ownersTicket{{100, 5, 0}, vaultKey(1)};
  const FiledTicket thiefsLaterTicket{{101, 0, 0}, vaultKey(2)};
  const FiledTicket thiefsEarlierTicket{{99, 9, 9}, vaultKey(2)};
  EXPECT_EQ(vaultKey(1), earliestTicket({thiefsLaterTicket, ownersTicket})->vaultKey);
  EXPECT_EQ(vaultKey(2), earliestTicket({ownersTicket, thiefsEarlierTicket})->vaultKey);
}

TEST(RescueTicketOrder, TheEarliestPositionWinsInAnyInputOrder) {
  EXPECT_FALSE(earliestTicket({}).has_value());
  EXPECT_EQ(vaultKey(9), earliestTicket({{{7, 7, 7}, vaultKey(9)}})->vaultKey);

  std::vector<FiledTicket> tickets{{{10, 0, 0}, vaultKey(1)}, {{10, 0, 1}, vaultKey(2)}, {{10, 1, 0}, vaultKey(3)},
                                   {{11, 0, 0}, vaultKey(4)}, {{4000000000u, 0, 0}, vaultKey(5)}};
  while (!tickets.empty()) {
    const VaultPublicKey expected = tickets.front().vaultKey;
    std::vector<size_t> order(tickets.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    do {
      std::vector<FiledTicket> shuffled;
      for (size_t i : order) shuffled.push_back(tickets[i]);
      ASSERT_EQ(expected, earliestTicket(shuffled)->vaultKey);
    } while (std::next_permutation(order.begin(), order.end()));
    tickets.erase(tickets.begin());
  }
}

} // namespace
