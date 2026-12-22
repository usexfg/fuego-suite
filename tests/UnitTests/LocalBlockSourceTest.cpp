// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// fuego-chainscan's reader of a node's blocks.dat, against files the node's own SwappedVector wrote.

#include <any>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <unistd.h>

#define private public
#define protected public
#include "CryptoNoteCore/Blockchain.h"
#undef private
#undef protected

#include "gtest/gtest.h"

#include "ChainScan/ChainScanFindings.h"
#include "ChainScan/LocalBlockSource.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Logging/ConsoleLogger.h"
#include "crypto/crypto.h"

using namespace CryptoNote;

namespace {

namespace fs = std::filesystem;

Crypto::PublicKey somePoint() {
  Crypto::PublicKey point;
  Crypto::SecretKey unused;
  Crypto::generate_keys(point, unused);
  return point;
}

void makeParentBlockSerializable(Block& block) {
  block.parentBlock.majorVersion = BLOCK_MAJOR_VERSION_1;
  block.parentBlock.minorVersion = 0;
  block.parentBlock.transactionCount = 1;
  block.parentBlock.baseTransaction.version = TRANSACTION_VERSION_1;
  TransactionExtraMergeMiningTag tag;
  tag.depth = 0;
  appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag);
}

Transaction coinbaseAt(uint32_t height) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_1;
  tx.inputs.push_back(BaseInput{height});
  TransactionOutput output;
  output.amount = 0;
  output.target = KeyOutput{somePoint()};
  tx.outputs.push_back(output);
  addTransactionPublicKeyToExtra(tx.extra, somePoint());
  return tx;
}

Transaction unbalancedSpend() {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_1;
  KeyInput input;
  input.amount = 10;
  input.outputIndexes.push_back(0);
  tx.inputs.push_back(input);
  tx.signatures.push_back(std::vector<Crypto::Signature>(1));
  TransactionOutput output;
  output.amount = 99;
  output.target = KeyOutput{somePoint()};
  tx.outputs.push_back(output);
  addTransactionPublicKeyToExtra(tx.extra, somePoint());
  return tx;
}

std::string readAll(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

class LocalBlockSourceTest : public ::testing::Test {
protected:
  LocalBlockSourceTest()
      : logger(Logging::ERROR), currency(CurrencyBuilder(logger).testnet(true).currency()) {
    directory = fs::temp_directory_path() / ("chainscan-local-" + std::to_string(::getpid()) + "-" +
                                              ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(directory);
    fs::create_directories(directory);
  }
  ~LocalBlockSourceTest() override { fs::remove_all(directory); }

  void writeChain(size_t blocks) {
    SwappedVector<Blockchain::BlockEntry> stored;
    ASSERT_TRUE(stored.open((directory / currency.blocksFileName()).string(),
                            (directory / currency.blockIndexesFileName()).string(), 4));
    Crypto::Hash previous = currency.genesisBlockHash();
    for (size_t height = 0; height < blocks; ++height) {
      Blockchain::BlockEntry entry;
      entry.bl = height == 0 ? currency.genesisBlock() : Block{};
      if (height > 0) {
        entry.bl.majorVersion = BLOCK_MAJOR_VERSION_10;
        makeParentBlockSerializable(entry.bl);
        entry.bl.timestamp = height;
        entry.bl.previousBlockHash = previous;
        entry.bl.baseTransaction = coinbaseAt(static_cast<uint32_t>(height));
        previous = get_block_hash(entry.bl);
      }
      entry.height = static_cast<uint32_t>(height);
      entry.block_cumulative_size = 1;
      entry.cumulative_difficulty = height + 1;
      entry.already_generated_coins = height;
      Blockchain::TransactionEntry coinbaseEntry;
      coinbaseEntry.tx = entry.bl.baseTransaction;
      coinbaseEntry.m_global_output_indexes = {static_cast<uint32_t>(height)};
      entry.transactions.push_back(coinbaseEntry);
      if (height == 2) {
        Blockchain::TransactionEntry transaction;
        transaction.tx = unbalancedSpend();
        transaction.m_global_output_indexes = {7};
        entry.transactions.push_back(transaction);
        entry.bl.transactionHashes.push_back(getObjectHash(transaction.tx));
      }
      hashes.push_back(get_block_hash(entry.bl));
      stored.push_back(entry);
    }
    stored.close();
  }

  Logging::ConsoleLogger logger;
  Currency currency;
  fs::path directory;
  std::vector<Crypto::Hash> hashes;
};

}  // namespace

TEST_F(LocalBlockSourceTest, ReadsTheBlocksTheNodeStored) {
  writeChain(5);
  LocalBlockSource source(directory.string(), currency);
  EXPECT_EQ(source.blockCount(), 5u);
  for (uint32_t height = 0; height < 5; ++height) {
    EXPECT_EQ(source.hashAt(height), hashes[height]);
  }
  const BlockBatch batch = source.blocksFrom(hashes[1]);
  EXPECT_EQ(batch.startHeight, 1u);
  EXPECT_EQ(batch.chainHeight, 5u);
  ASSERT_EQ(batch.blocks.size(), 4u);
  EXPECT_EQ(batch.blocks[1].txs.size(), 1u);
}

TEST_F(LocalBlockSourceTest, TheCoinbaseEntryOfAStoredBlockIsNotHandedOutAsARegularTransaction) {
  writeChain(5);
  LocalBlockSource source(directory.string(), currency);
  const BlockBatch batch = source.blocksFrom(currency.genesisBlockHash());
  ASSERT_EQ(batch.blocks.size(), 5u);
  for (size_t height = 0; height < batch.blocks.size(); ++height) {
    EXPECT_EQ(batch.blocks[height].txs.size(), height == 2 ? 1u : 0u);
  }
}

TEST_F(LocalBlockSourceTest, ScansAStoredChainAndFindsTheUnbalancedFirstTransaction) {
  writeChain(5);
  LocalBlockSource source(directory.string(), currency);
  std::vector<uint32_t> heights;
  const ScanTotals totals =
      scanChain(source, currency, ScanRange{},
                [&heights](uint32_t height, const Crypto::Hash&, const ChainScanFinding& finding) {
                  if (finding.kind == ChainScanFindingKind::FirstTxUnbalanced) heights.push_back(height);
                },
                [](const std::string&) {});
  EXPECT_EQ(totals.blocks, 5u);
  EXPECT_EQ(heights, (std::vector<uint32_t>{2}));
}

TEST_F(LocalBlockSourceTest, ScansMoreBlocksThanOneBatch) {
  writeChain(250);
  LocalBlockSource source(directory.string(), currency);
  const ScanTotals totals = scanChain(source, currency, ScanRange{}, [](uint32_t, const Crypto::Hash&, const ChainScanFinding&) {},
                                      [](const std::string&) {});
  EXPECT_EQ(totals.blocks, 250u);
}

TEST_F(LocalBlockSourceTest, MissingFilesAreAnErrorAndCreateNothing) {
  EXPECT_THROW(LocalBlockSource(directory.string(), currency), std::runtime_error);
  EXPECT_TRUE(fs::is_empty(directory));
}

TEST_F(LocalBlockSourceTest, OpeningAndScanningLeavesBothFilesUntouched) {
  writeChain(5);
  const std::string items = readAll(directory / currency.blocksFileName());
  const std::string indexes = readAll(directory / currency.blockIndexesFileName());
  {
    LocalBlockSource source(directory.string(), currency);
    scanChain(source, currency, ScanRange{}, [](uint32_t, const Crypto::Hash&, const ChainScanFinding&) {},
              [](const std::string&) {});
  }
  EXPECT_EQ(readAll(directory / currency.blocksFileName()), items);
  EXPECT_EQ(readAll(directory / currency.blockIndexesFileName()), indexes);
}

TEST_F(LocalBlockSourceTest, TruncatedItemsFileIsRefusedNotRepaired) {
  writeChain(5);
  const fs::path items = directory / currency.blocksFileName();
  fs::resize_file(items, fs::file_size(items) - 5);
  const uintmax_t size = fs::file_size(items);
  EXPECT_THROW(LocalBlockSource(directory.string(), currency), std::runtime_error);
  EXPECT_EQ(fs::file_size(items), size);
}

TEST_F(LocalBlockSourceTest, ReadOnlyFilesAreReadable) {
  writeChain(3);
  fs::permissions(directory / currency.blocksFileName(), fs::perms::owner_read, fs::perm_options::replace);
  fs::permissions(directory / currency.blockIndexesFileName(), fs::perms::owner_read, fs::perm_options::replace);
  LocalBlockSource source(directory.string(), currency);
  EXPECT_EQ(source.blockCount(), 3u);
}
