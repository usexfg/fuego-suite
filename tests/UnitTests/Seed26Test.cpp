// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

#include "gtest/gtest.h"

#include "Common/StringTools.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/Currency.h"
#include "INode.h"
#include "Logging/ConsoleLogger.h"
#include "Mnemonics/electrum-words.cpp"
#include "NullNode.h"
#include "System/Dispatcher.h"
#include "Common/FileMappedVector.h"
#include "Wallet/Seed26.h"
#include "Wallet/WalletRecordCrypto.h"
#include "Wallet/WalletErrors.h"
#include "Wallet/WalletGreen.h"
#include "WalletLegacy/WalletLegacy.h"
#include "WalletLegacy/WalletLegacySerializer.h"
#include "WalletLegacy/WalletUserTransactionsCache.h"

using namespace CryptoNote;

namespace {

struct Row {
  std::vector<std::string> columns;
};

std::vector<Row> readRows(const std::string& name) {
  std::ifstream file(std::string(SEED26_DATA_DIR) + "/" + name);
  EXPECT_TRUE(file.is_open()) << name;
  std::vector<Row> rows;
  std::string line;
  while (std::getline(file, line)) {
    if (line.empty()) continue;
    Row row;
    std::stringstream stream(line);
    std::string column;
    while (std::getline(stream, column, '\t')) row.columns.push_back(column);
    rows.push_back(row);
  }
  return rows;
}

std::string spaced(std::string hyphenated) {
  std::replace(hyphenated.begin(), hyphenated.end(), '-', ' ');
  return hyphenated;
}

Seed26::SecretSeed seedFromHex(const std::string& hex) {
  Seed26::SecretSeed seed;
  std::string bytes = Common::asString(Common::fromHex(hex));
  std::copy(bytes.begin(), bytes.end(), seed.data());
  return seed;
}

std::string hexOf(const void* data, size_t size) {
  return Common::toHex(data, size);
}

Seed26::DecodeError decodeError(const std::string& name) {
  using E = Seed26::DecodeError;
  if (name == "UnknownVersionWord") return E::UnknownVersionWord;
  if (name == "EntropyOutOfRange") return E::EntropyOutOfRange;
  if (name == "BadChecksum") return E::BadChecksum;
  if (name == "WrongWordCount") return E::WrongWordCount;
  if (name == "UnknownWord") return E::UnknownWord;
  return E::None;
}

TEST(Seed26Format, WordListFitsTwentyFourWords) {
  const std::vector<uint8_t> maxSeed(Seed26::SEED_BYTES, 0xFF);
  Seed26::SecretSeed seed;
  std::copy(maxSeed.begin(), maxSeed.end(), seed.data());
  const Seed26::DecodeResult decoded = Seed26::decodePhrase(Seed26::encodePhrase(seed));
  EXPECT_EQ(Seed26::DecodeError::None, decoded.error);
  EXPECT_TRUE(decoded.seed == seed);
}

TEST(Seed26Format, MatchesPythonReferenceVectors) {
  const std::vector<Row> rows = readRows("seed26_vectors.txt");
  ASSERT_GE(rows.size(), 6u);
  for (const Row& row : rows) {
    ASSERT_EQ(7u, row.columns.size());
    const Seed26::SecretSeed seed = seedFromHex(row.columns[0]);
    EXPECT_EQ(spaced(row.columns[1]), Seed26::encodePhrase(seed));

    const Seed26::DecodeResult decoded = Seed26::decodePhrase(spaced(row.columns[1]));
    ASSERT_EQ(Seed26::DecodeError::None, decoded.error);
    EXPECT_TRUE(decoded.seed == seed);

    Seed26::DerivedKeys keys;
    ASSERT_TRUE(Seed26::deriveKeys(seed, keys));
    EXPECT_EQ(row.columns[2], hexOf(keys.spendSecretKey.data, 32));
    EXPECT_EQ(row.columns[3], hexOf(keys.spendPublicKey.data, 32));
    EXPECT_EQ(row.columns[4], hexOf(keys.viewSecretKey.data, 32));
    EXPECT_EQ(row.columns[5], hexOf(keys.viewPublicKey.data, 32));
    EXPECT_EQ(row.columns[6], hexOf(Seed26::deriveCurveRoot(seed).data(), Crypto::CURVE_ROOT_SIZE));
  }
}

TEST(Seed26Format, RoundTripsRandomSeeds) {
  std::set<std::string> phrases;
  for (int i = 0; i < 300; ++i) {
    const Seed26::SecretSeed seed = Seed26::generateSeed();
    const std::string phrase = Seed26::encodePhrase(seed);
    phrases.insert(phrase);
    const Seed26::DecodeResult decoded = Seed26::decodePhrase(phrase);
    ASSERT_EQ(Seed26::DecodeError::None, decoded.error);
    ASSERT_TRUE(decoded.seed == seed);
  }
  EXPECT_EQ(300u, phrases.size());
}

TEST(Seed26Format, RejectsMalformedPhrases) {
  const std::vector<Row> rows = readRows("seed26_rejects.txt");
  ASSERT_GE(rows.size(), 11u);
  for (const Row& row : rows) {
    ASSERT_EQ(2u, row.columns.size());
    const Seed26::DecodeResult decoded = Seed26::decodePhrase(spaced(row.columns[1]));
    EXPECT_EQ(decodeError(row.columns[0]), decoded.error) << row.columns[0];
    EXPECT_NE(Seed26::DecodeError::None, decoded.error);
  }
}

TEST(Seed26Format, ErrorMessagesAreDistinct) {
  std::set<std::string> messages;
  for (auto error : {Seed26::DecodeError::WrongWordCount, Seed26::DecodeError::UnknownWord, Seed26::DecodeError::UnknownVersionWord,
                     Seed26::DecodeError::BadChecksum, Seed26::DecodeError::EntropyOutOfRange}) {
    messages.insert(Seed26::describe(error));
  }
  EXPECT_EQ(5u, messages.size());
}

TEST(Seed26Keys, ViewKeyIsNotDerivedFromSpendKey) {
  for (const Row& row : readRows("seed26_vectors.txt")) {
    Seed26::DerivedKeys keys;
    ASSERT_TRUE(Seed26::deriveKeys(seedFromHex(row.columns[0]), keys));
    EXPECT_NE(hexOf(keys.spendSecretKey.data, 32), hexOf(keys.viewSecretKey.data, 32));

    Crypto::SecretKey spend = keys.spendSecretKey;
    Crypto::SecretKey legacyView;
    Crypto::PublicKey legacyViewPublic;
    AccountBase::generateViewFromSpend(spend, legacyView, legacyViewPublic);
    EXPECT_NE(hexOf(legacyView.data, 32), hexOf(keys.viewSecretKey.data, 32));
    EXPECT_NE(hexOf(legacyViewPublic.data, 32), hexOf(keys.viewPublicKey.data, 32));
  }
}

TEST(Seed26Keys, CurveRootAloneGivesTheCurveKeysAndNothingElse) {
  static_assert(!std::is_constructible<Seed26::SecretSeed, Crypto::CurveRoot>::value, "a published root is not a seed");
  static_assert(!std::is_constructible<Crypto::CurveRoot, Seed26::SecretSeed>::value, "a seed is not a root to publish");
  for (const Row& row : readRows("seed26_vectors.txt")) {
    const Seed26::SecretSeed seed = seedFromHex(row.columns[0]);
    const Crypto::CurveRoot root = Seed26::deriveCurveRoot(seed);
    Seed26::DerivedKeys walletKeys;
    Crypto::CurveKeys rootKeys;
    ASSERT_TRUE(Seed26::deriveKeys(seed, walletKeys));
    ASSERT_TRUE(Crypto::deriveCurveKeys(root, rootKeys));
    EXPECT_EQ(walletKeys.spendSecretKey, rootKeys.spendSecretKey);
    EXPECT_EQ(walletKeys.viewSecretKey, rootKeys.viewSecretKey);

    std::array<uint8_t, 32> seedBytes;
    std::copy(seed.data(), seed.data() + seedBytes.size(), seedBytes.begin());
    Crypto::CurveKeys keysOfTheSeedItself;
    ASSERT_TRUE(Crypto::deriveCurveKeys(Crypto::CurveRoot(seedBytes), keysOfTheSeedItself));
    EXPECT_NE(row.columns[0], hexOf(root.data(), Crypto::CURVE_ROOT_SIZE));
    EXPECT_NE(walletKeys.spendSecretKey, keysOfTheSeedItself.spendSecretKey);
    EXPECT_NE(walletKeys.viewSecretKey, keysOfTheSeedItself.viewSecretKey);
  }
}

TEST(Seed26Keys, DifferentSeedsGiveDifferentKeys) {
  Seed26::DerivedKeys a;
  Seed26::DerivedKeys b;
  ASSERT_TRUE(Seed26::deriveKeys(Seed26::generateSeed(), a));
  ASSERT_TRUE(Seed26::deriveKeys(Seed26::generateSeed(), b));
  EXPECT_NE(hexOf(a.spendSecretKey.data, 32), hexOf(b.spendSecretKey.data, 32));
  EXPECT_NE(hexOf(a.viewSecretKey.data, 32), hexOf(b.viewSecretKey.data, 32));
}

TEST(Seed26Legacy, TwentyFiveWordPathAndViewDerivationAreUnchanged) {
  for (const Row& row : readRows("legacy25_vectors.txt")) {
    const std::string phrase = spaced(row.columns[1]);
    EXPECT_FALSE(Seed26::isSeed26Phrase(phrase));

    Crypto::SecretKey spend;
    std::string bytes = Common::asString(Common::fromHex(row.columns[0]));
    std::copy(bytes.begin(), bytes.end(), spend.data);

    std::string words;
    ASSERT_TRUE(crypto::ElectrumWords::bytes_to_words(spend, words, "English"));
    EXPECT_EQ(phrase, words);

    Crypto::SecretKey restored;
    std::string language;
    ASSERT_TRUE(crypto::ElectrumWords::words_to_bytes(phrase, restored, language));
    EXPECT_EQ(row.columns[0], hexOf(restored.data, 32));

    Crypto::SecretKey view;
    Crypto::PublicKey viewPublic;
    AccountBase::generateViewFromSpend(spend, view, viewPublic);
    EXPECT_EQ(row.columns[2], hexOf(view.data, 32));
    EXPECT_EQ(row.columns[3], hexOf(viewPublic.data, 32));
  }
}

class Seed26WalletFiles : public ::testing::Test {
protected:
  Seed26WalletFiles()
      : logger(Logging::ERROR),
        currency(CurrencyBuilder(logger).currency()),
        path(::testing::TempDir() + "seed26_wallet_test.wallet") {
    std::remove(path.c_str());
  }
  ~Seed26WalletFiles() override { std::remove(path.c_str()); }

  std::string readFile() {
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  }

  void writeFile(const std::string& content) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(content.data(), content.size());
  }

  System::Dispatcher dispatcher;
  Logging::ConsoleLogger logger;
  Currency currency;
  NullNode node;
  std::string path;
  const std::string password = "seed26-test-password";
};

TEST_F(Seed26WalletFiles, NewSeedWalletRoundTripsAsVersion11) {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  Seed26::DerivedKeys keys;
  ASSERT_TRUE(Seed26::deriveKeys(seed, keys));
  std::string address;
  {
    WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
    address = green.initializeWithSeed26(path, password, seed);
    wallet.save();
    wallet.shutdown();
  }
  EXPECT_EQ(11, static_cast<uint8_t>(readFile()[0]));

  WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
  wallet.load(path, password);
  std::string phrase;
  ASSERT_TRUE(green.seed26Phrase(phrase));
  EXPECT_EQ(Seed26::encodePhrase(seed), phrase);
  ASSERT_EQ(1u, wallet.getAddressCount());
  EXPECT_EQ(address, wallet.getAddress(0));
  EXPECT_EQ(hexOf(keys.viewSecretKey.data, 32), hexOf(wallet.getViewKey().secretKey.data, 32));
  EXPECT_EQ(hexOf(keys.spendSecretKey.data, 32), hexOf(wallet.getAddressSpendKey(0).secretKey.data, 32));
  wallet.shutdown();
}

TEST_F(Seed26WalletFiles, SeedSurvivesResave) {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  {
    WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
    green.initializeWithSeed26(path, password, seed);
    wallet.save();
    wallet.save(WalletSaveLevel::SAVE_ALL);
    wallet.shutdown();
  }
  EXPECT_EQ(11, static_cast<uint8_t>(readFile()[0]));
  WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
  wallet.load(path, password);
  std::string phrase;
  ASSERT_TRUE(green.seed26Phrase(phrase));
  EXPECT_EQ(Seed26::encodePhrase(seed), phrase);
  wallet.shutdown();
}

TEST_F(Seed26WalletFiles, LegacyWalletIsNeitherRewrittenNorGivenASeed) {
  {
    WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
    wallet.initialize(path, password);
    wallet.createAddress();
    wallet.save();
    wallet.shutdown();
  }
  const std::string before = readFile();
  EXPECT_EQ(10, static_cast<uint8_t>(before[0]));

  {
    WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
    wallet.load(path, password);
    std::string phrase;
    EXPECT_FALSE(green.seed26Phrase(phrase));
    wallet.shutdown();
  }
  EXPECT_EQ(before, readFile());

  {
    WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
    wallet.load(path, password);
    wallet.save();
    wallet.shutdown();
  }
  EXPECT_EQ(10, static_cast<uint8_t>(readFile()[0]));
}

TEST_F(Seed26WalletFiles, FileFromANewerFormatIsRefused) {
  {
    WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
    green.initializeWithSeed26(path, password, Seed26::generateSeed());
    wallet.save();
    wallet.shutdown();
  }
  std::string content = readFile();
  content[0] = 12;
  writeFile(content);

  WalletGreen green(dispatcher, currency, node, logger);
    IWallet& wallet = green;
  try {
    wallet.load(path, password);
    FAIL() << "a version 12 file must be refused";
  } catch (const std::system_error& error) {
    EXPECT_EQ(make_error_code(CryptoNote::error::WRONG_VERSION), error.code());
  }
}

TEST_F(Seed26WalletFiles, RestoredContainerStartsAtTimestampZeroAndNewOneDoesNot) {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  Crypto::cn_context context;
  Crypto::chacha8_key key;
  Crypto::generate_chacha8_key(context, password, key);

  auto timestamps = [&](bool restoring) {
    {
      WalletGreen green(dispatcher, currency, node, logger);
      IWallet& wallet = green;
      green.initializeWithSeed26(path, password, seed, restoring);
      wallet.save();
      wallet.shutdown();
    }
    Common::FileMappedVector<EncryptedAddressRecord> records(path, Common::FileMappedVectorOpenMode::OPEN, sizeof(ContainerStoragePrefix));
    const ContainerStoragePrefix* prefix = reinterpret_cast<const ContainerStoragePrefix*>(records.prefix());
    const uint64_t viewStamp = openKeyPair(prefix->encryptedViewKeys, key, prefix->version).creationTimestamp;
    const uint64_t addressStamp = openAddress(records[0], key).keys.creationTimestamp;
    return std::make_pair(viewStamp, addressStamp);
  };

  const auto restored = timestamps(true);
  EXPECT_EQ(0u, restored.first);
  EXPECT_EQ(0u, restored.second);
  std::remove(path.c_str());
  const auto created = timestamps(false);
  EXPECT_NE(0u, created.first);
  EXPECT_NE(0u, created.second);
}

class Seed26LegacyFiles : public ::testing::Test {
protected:
  std::string serialize(AccountBase& account, Seed26::SeedSlot* slot) {
    WalletUserTransactionsCache cache;
    WalletLegacySerializer serializer(account, cache);
    serializer.attachSeedSlot(slot);
    std::stringstream stream;
    serializer.serialize(stream, "pw", false, "");
    return stream.str();
  }

  bool load(const std::string& file, AccountBase& account, Seed26::SeedSlot* slot) {
    WalletUserTransactionsCache cache;
    WalletLegacySerializer serializer(account, cache);
    serializer.attachSeedSlot(slot);
    std::stringstream stream(file);
    std::string cacheOut;
    serializer.deserialize(stream, "pw", cacheOut);
    return true;
  }

  AccountBase seedAccount(const Seed26::SecretSeed& seed) {
    Seed26::DerivedKeys derived;
    EXPECT_TRUE(Seed26::deriveKeys(seed, derived));
    AccountKeys keys;
    keys.address.spendPublicKey = derived.spendPublicKey;
    keys.address.viewPublicKey = derived.viewPublicKey;
    keys.spendSecretKey = derived.spendSecretKey;
    keys.viewSecretKey = derived.viewSecretKey;
    AccountBase account;
    account.setAccountKeys(keys);
    account.set_createtime(1);
    return account;
  }

  static uint32_t versionOf(const std::string& file) { return static_cast<uint8_t>(file[0]); }
};

TEST_F(Seed26LegacyFiles, SeedWalletRoundTripsAsVersion3) {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  AccountBase account = seedAccount(seed);
  Seed26::SeedSlot slot;
  slot.present = true;
  slot.seed = seed;
  const std::string file = serialize(account, &slot);
  EXPECT_EQ(3u, versionOf(file));

  AccountBase loaded;
  Seed26::SeedSlot loadedSlot;
  ASSERT_TRUE(load(file, loaded, &loadedSlot));
  EXPECT_TRUE(loadedSlot.present);
  EXPECT_TRUE(loadedSlot.seed == seed);
  EXPECT_EQ(hexOf(account.getAccountKeys().spendSecretKey.data, 32), hexOf(loaded.getAccountKeys().spendSecretKey.data, 32));
}

TEST_F(Seed26LegacyFiles, SeedFileOpensWithATombstoneKeysRecordThatAnOldLoaderRejects) {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  AccountBase account = seedAccount(seed);
  Seed26::SeedSlot slot;
  slot.present = true;
  slot.seed = seed;
  const std::string file = serialize(account, &slot);

  const uint8_t* cursor = reinterpret_cast<const uint8_t*>(file.data());
  ASSERT_EQ(3, cursor[0]);
  Crypto::chacha8_iv iv;
  std::memcpy(&iv, cursor + 1, sizeof(iv));
  size_t offset = 1 + sizeof(iv);
  size_t length = 0;
  unsigned shift = 0;
  while (true) {
    const uint8_t byte = cursor[offset++];
    length |= static_cast<size_t>(byte & 0x7F) << shift;
    shift += 7;
    if ((byte & 0x80) == 0) break;
  }
  ASSERT_EQ(file.size(), offset + length);

  Crypto::cn_context context;
  Crypto::chacha8_key key;
  Crypto::generate_chacha8_key(context, "pw", key);
  std::string plain(length, '\0');
  Crypto::chacha8(cursor + offset, length, key, iv, &plain[0]);

  const std::string zeros(32, '\0');
  const std::string ones(32, '\xFF');
  ASSERT_GT(plain.size(), 129u);
  EXPECT_EQ('\0', plain[0]);
  EXPECT_EQ(zeros, plain.substr(1, 32));
  EXPECT_EQ(zeros, plain.substr(33, 32));
  EXPECT_EQ(ones, plain.substr(65, 32));
  EXPECT_EQ(zeros, plain.substr(97, 32));
  EXPECT_NE(zeros, plain.substr(130, 32));
}

TEST_F(Seed26LegacyFiles, AFileWithoutTheTombstoneIsRefused) {
  const Seed26::SecretSeed seed = Seed26::generateSeed();
  AccountBase account = seedAccount(seed);
  Seed26::SeedSlot slot;
  slot.present = true;
  slot.seed = seed;
  std::string file = serialize(account, &slot);
  Crypto::cn_context context;
  Crypto::chacha8_key key;
  Crypto::generate_chacha8_key(context, "pw", key);
  Crypto::chacha8_iv iv;
  std::memcpy(&iv, file.data() + 1, sizeof(iv));
  const size_t dataOffset = 1 + sizeof(iv) + 2;
  ASSERT_EQ(0x80, static_cast<uint8_t>(file[1 + sizeof(iv)]) & 0x80);
  std::string plain(file.size() - dataOffset, '\0');
  Crypto::chacha8(file.data() + dataOffset, plain.size(), key, iv, &plain[0]);
  plain[65] = '\0';
  Crypto::chacha8(plain.data(), plain.size(), key, iv, &file[dataOffset]);

  AccountBase loaded;
  Seed26::SeedSlot loadedSlot;
  EXPECT_THROW(load(file, loaded, &loadedSlot), std::system_error);
}

TEST_F(Seed26LegacyFiles, LegacyAccountStaysVersion2AfterLoadAndSave) {
  AccountBase account;
  account.generate();
  Seed26::SeedSlot emptySlot;
  const std::string file = serialize(account, &emptySlot);
  EXPECT_EQ(2u, versionOf(file));

  AccountBase loaded;
  Seed26::SeedSlot loadedSlot;
  ASSERT_TRUE(load(file, loaded, &loadedSlot));
  EXPECT_FALSE(loadedSlot.present);
  EXPECT_EQ(2u, versionOf(serialize(loaded, &loadedSlot)));
}

TEST_F(Seed26LegacyFiles, FileFromANewerFormatIsRefused) {
  AccountBase account;
  account.generate();
  std::string file = serialize(account, nullptr);
  file[0] = 4;
  AccountBase loaded;
  EXPECT_THROW(load(file, loaded, nullptr), std::system_error);
}

TEST_F(Seed26LegacyFiles, SeedThatDoesNotMatchTheWalletKeysIsDropped) {
  AccountBase account = seedAccount(Seed26::generateSeed());
  Seed26::SeedSlot slot;
  slot.present = true;
  slot.seed = Seed26::generateSeed();
  const std::string file = serialize(account, &slot);

  AccountBase loaded;
  Seed26::SeedSlot loadedSlot;
  ASSERT_TRUE(load(file, loaded, &loadedSlot));
  EXPECT_FALSE(loadedSlot.present);
}

TEST(Seed26LegacyWalletObject, SeedIsClearedWhenTheWalletIsReused) {
  Logging::ConsoleLogger logger(Logging::ERROR);
  Currency currency(CurrencyBuilder(logger).currency());
  NullNode node;
  WalletLegacy wallet(currency, node, logger);
  std::string phrase;

  wallet.initWithSeed26(Seed26::generateSeed(), "pw", false);
  EXPECT_TRUE(wallet.seed26Phrase(phrase));
  wallet.shutdown();
  EXPECT_FALSE(wallet.seed26Phrase(phrase));

  wallet.initWithSeed26(Seed26::generateSeed(), "pw", false);
  wallet.shutdown();
  wallet.initAndGenerate("pw");
  EXPECT_FALSE(wallet.seed26Phrase(phrase));
  wallet.shutdown();

  wallet.initWithSeed26(Seed26::generateSeed(), "pw", false);
  wallet.shutdown();
  AccountKeys keys;
  AccountBase generated;
  generated.generate();
  wallet.initWithKeys(generated.getAccountKeys(), "pw");
  EXPECT_FALSE(wallet.seed26Phrase(phrase));
  wallet.shutdown();
}

}
