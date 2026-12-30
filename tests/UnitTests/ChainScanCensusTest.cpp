// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <sstream>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "ChainScan/ChainScanner.h"
#include "Common/StringTools.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Logging/ConsoleLogger.h"
#include "crypto/crypto.h"

using namespace CryptoNote;

namespace {

constexpr uint64_t SMALLEST = 1000;
constexpr uint64_t NEXT = 3000;
constexpr uint32_t TIP = 130;
// The last height whose outputs are 60 deep in the block after TIP.
constexpr uint32_t DEEP = TIP + 1 - 60;

Crypto::PublicKey validKey() {
  Crypto::PublicKey key;
  Crypto::SecretKey unused;
  Crypto::generate_keys(key, unused);
  return key;
}

Crypto::PublicKey offCurveKey() {
  Crypto::PublicKey key = validKey();
  while (Crypto::check_key(key)) {
    ++key.data[0];
  }
  return key;
}

Transaction payment(uint64_t amount, size_t outputs, uint64_t unlockTime = 0, bool offCurve = false) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_1;
  tx.unlockTime = unlockTime;
  KeyInput input;
  input.amount = amount;
  input.outputIndexes.push_back(0);
  tx.inputs.push_back(input);
  tx.signatures.push_back(std::vector<Crypto::Signature>(1));
  for (size_t i = 0; i < outputs; ++i) {
    tx.outputs.push_back({amount, KeyOutput{offCurve ? offCurveKey() : validKey()}});
  }
  return tx;
}

class GeneratedChain : public IBlockSource {
public:
  explicit GeneratedChain(const Currency& currency) : m_currency(currency), m_transactions(TIP + 1) {}

  void place(uint32_t height, const Transaction& tx) { m_transactions.at(height).push_back(tx); }

  // The whole chain from genesis, then only the tip, as a node answers the next request.
  BlockBatch blocksFrom(const Crypto::Hash& knownHash) override {
    BlockBatch batch;
    batch.chainHeight = TIP + 1;
    batch.startHeight = knownHash == m_currency.genesisBlockHash() ? 0 : TIP;
    for (uint32_t height = static_cast<uint32_t>(batch.startHeight); height <= TIP; ++height) {
      Block block = height == 0 ? m_currency.genesisBlock() : Block{};
      if (height != 0) {
        block.majorVersion = BLOCK_MAJOR_VERSION_1;
        block.minorVersion = 0;
        block.nonce = 0;
        block.timestamp = height;
        block.baseTransaction.version = TRANSACTION_VERSION_1;
        block.baseTransaction.unlockTime = height + 60;
        block.baseTransaction.inputs.push_back(BaseInput{height});
        block.baseTransaction.outputs.push_back({NEXT, KeyOutput{validKey()}});
      }
      block_complete_entry entry;
      entry.block = Common::asString(toBinaryArray(block));
      for (const Transaction& tx : m_transactions[height]) {
        entry.txs.push_back(Common::asString(toBinaryArray(tx)));
      }
      batch.blocks.push_back(entry);
    }
    return batch;
  }

  Crypto::Hash hashAt(uint32_t) override { return m_currency.genesisBlockHash(); }

private:
  const Currency& m_currency;
  std::vector<std::vector<Transaction>> m_transactions;
};

class ChainScanCensusTest : public ::testing::Test {
protected:
  ChainScanCensusTest() : currency(CurrencyBuilder(logger).currency()), chain(currency), census(currency, TIP) {}

  NoteCount countOf(uint64_t amount) {
    scanChain(chain, currency, ScanRange{}, [](uint32_t, const Crypto::Hash&, const ChainScanFinding&) {},
              [](const std::string&) {}, &census);
    return census.notes().at(amount);
  }

  std::string printed() {
    std::ostringstream out;
    census.print(out);
    return out.str();
  }

  Logging::ConsoleLogger logger{Logging::ERROR};
  Currency currency;
  GeneratedChain chain;
  OutputCensus census;
};

TEST_F(ChainScanCensusTest, AnOutputIsMatureSixtyBlocksDeep) {
  chain.place(DEEP, payment(SMALLEST, 3));
  chain.place(DEEP + 1, payment(SMALLEST, 2));
  const NoteCount count = countOf(SMALLEST);
  EXPECT_EQ(5u, count.total);
  EXPECT_EQ(3u, count.mature);
  EXPECT_EQ(2u, count.immature);
}

TEST_F(ChainScanCensusTest, ACoinbaseOutputMaturesAtItsUnlockHeight) {
  const NoteCount count = countOf(NEXT);
  EXPECT_EQ(TIP, count.total);
  EXPECT_EQ(DEEP, count.mature);
  EXPECT_EQ(60u - 1, count.immature);
  EXPECT_EQ(0u, count.heightLocked);
}

TEST_F(ChainScanCensusTest, AHeightLockNotReachedIsExcluded) {
  chain.place(1, payment(SMALLEST, 1, TIP + 1));
  chain.place(1, payment(SMALLEST, 2, TIP + 2));
  const NoteCount count = countOf(SMALLEST);
  EXPECT_EQ(1u, count.mature);
  EXPECT_EQ(2u, count.heightLocked);
}

TEST_F(ChainScanCensusTest, ATimestampLockNeverCounts) {
  chain.place(1, payment(SMALLEST, 2, currency.maxBlockHeight()));
  const NoteCount count = countOf(SMALLEST);
  EXPECT_EQ(2u, count.total);
  EXPECT_EQ(2u, count.timeLocked);
  EXPECT_EQ(0u, count.mature);
}

TEST_F(ChainScanCensusTest, AnOffCurveKeyNeverCounts) {
  chain.place(1, payment(SMALLEST, 2, 0, true));
  chain.place(1, payment(SMALLEST, 1));
  const NoteCount count = countOf(SMALLEST);
  EXPECT_EQ(3u, count.total);
  EXPECT_EQ(2u, count.offCurve);
  EXPECT_EQ(1u, count.mature);
}

TEST_F(ChainScanCensusTest, AmountsThatAreNotNotesAreLeftOut) {
  const uint64_t genesisOutputs = currency.genesisBlock().baseTransaction.outputs.size();
  chain.place(1, payment(2000, 4));
  countOf(SMALLEST);
  EXPECT_EQ(15u, census.notes().size());
  EXPECT_EQ(0u, census.notes().count(2000));
  EXPECT_EQ(4u + genesisOutputs, census.notANote());
}

TEST_F(ChainScanCensusTest, EveryAmountBelowSixtyFourMatureOutputsIsListedWithItsShortfall) {
  chain.place(1, payment(SMALLEST, 63));
  chain.place(1, payment(10000, 64));
  countOf(SMALLEST);
  const std::string text = printed();
  EXPECT_NE(std::string::npos, text.find("census-short amount=1000 mature=63 shortfall=1\n"));
  EXPECT_NE(std::string::npos, text.find("census-short amount=30000 mature=0 shortfall=64\n"));
  EXPECT_EQ(std::string::npos, text.find("census-short amount=10000 "));
  EXPECT_EQ(std::string::npos, text.find("census-short amount=3000 "));
  EXPECT_LT(text.find("census amount=1000 "), text.find("census amount=3000 "));
}

TEST(ChainScanCensus, TheNoteAmountsAreTheElevenTableAmounts) {
  const std::vector<uint64_t> expected = {
      10000000000, 3000000000, 1000000000, 300000000, 100000000, 30000000, 10000000, 3000000,
      1000000,     300000,     100000,     30000,     10000,     3000,     1000};
  EXPECT_EQ(expected, parameters::XFG_NOTE_DENOMINATIONS);
}

} // namespace
