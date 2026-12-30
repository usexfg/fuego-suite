// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// fuego-chainscan --verify-ring-signatures, against chains written in the node's own blocks.dat format.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

#define private public
#define protected public
#include "CryptoNoteCore/Blockchain.h"
#undef private
#undef protected

#include "gtest/gtest.h"

#include "ChainScan/LocalBlockSource.h"
#include "ChainScan/RingSignatureVerifier.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Logging/ConsoleLogger.h"
#include "crypto/crypto.h"

using namespace CryptoNote;

namespace {

namespace fs = std::filesystem;

constexpr uint64_t RING_AMOUNT = 1000;
constexpr uint64_t SPEND_FEE = 10;
constexpr size_t CHAIN_BLOCKS = 16;

const Crypto::KeyImage SMALL_ORDER_POINT = {{0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b,
                                             0x76, 0x0d, 0x10, 0x67, 0x0f, 0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39,
                                             0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03, 0x7a}};

void makeParentBlockSerializable(Block& block) {
  block.parentBlock.majorVersion = BLOCK_MAJOR_VERSION_1;
  block.parentBlock.minorVersion = 0;
  block.parentBlock.transactionCount = 1;
  block.parentBlock.baseTransaction.version = TRANSACTION_VERSION_1;
  TransactionExtraMergeMiningTag tag;
  tag.depth = 0;
  appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag);
}

struct OwnedCoinbase {
  Transaction tx;
  Crypto::PublicKey transactionPublicKey;
  Crypto::PublicKey outputKey;
};

class ChainBuilder {
public:
  ChainBuilder(const Currency& currency, size_t length = CHAIN_BLOCKS)
      : m_currency(currency), m_length(length), m_transactionsByBlock(length) {
    m_owner.generate();
    for (size_t height = 1; height < length; ++height) {
      m_coinbases.push_back(makeCoinbase(static_cast<uint32_t>(height)));
    }
  }

  Transaction honestSpend(size_t realBlock, const std::vector<size_t>& ringBlocks) const {
    TransactionSourceEntry source;
    source.amount = RING_AMOUNT;
    std::vector<size_t> members = ringBlocks;
    members.push_back(realBlock);
    std::sort(members.begin(), members.end());
    for (size_t block : members) {
      source.outputs.push_back({static_cast<uint32_t>(block - 1), coinbaseOf(block).outputKey});
    }
    source.realOutput = std::find(members.begin(), members.end(), realBlock) - members.begin();
    source.realTransactionPublicKey = coinbaseOf(realBlock).transactionPublicKey;
    source.realOutputIndexInTransaction = 0;

    Transaction tx;
    Crypto::SecretKey transactionSecret;
    Logging::ConsoleLogger logger(Logging::ERROR);
    const std::vector<TransactionDestinationEntry> destinations{
        TransactionDestinationEntry(RING_AMOUNT - SPEND_FEE, m_owner.getAccountKeys().address)};
    EXPECT_TRUE(constructTransaction(m_owner.getAccountKeys(), {source}, destinations, {}, tx, 0, logger, transactionSecret));
    return tx;
  }

  void place(size_t block, const Transaction& tx) { m_transactionsByBlock[block].push_back(tx); }

  static Transaction withoutSignatures(Transaction tx) {
    for (auto& inputSignatures : tx.signatures) {
      for (auto& signature : inputSignatures) {
        std::fill(std::begin(signature.data), std::end(signature.data), 0);
      }
    }
    return tx;
  }

  Crypto::Hash blockHash(size_t height) const { return m_hashes[height]; }

  std::set<size_t> brokenLink;
  std::set<size_t> wrongTransactionHash;
  std::set<size_t> unlistedTransaction;
  bool foreignGenesis = false;

  void write(const fs::path& directory) {
    SwappedVector<Blockchain::BlockEntry> stored;
    ASSERT_TRUE(stored.open((directory / m_currency.blocksFileName()).string(),
                            (directory / m_currency.blockIndexesFileName()).string(), 4));
    Crypto::Hash previous = m_currency.genesisBlockHash();
    m_hashes.clear();
    for (size_t height = 0; height < m_length; ++height) {
      Blockchain::BlockEntry entry;
      entry.bl = height == 0 ? m_currency.genesisBlock() : Block{};
      if (height == 0 && foreignGenesis) {
        entry.bl.timestamp += 1;
      }
      if (height > 0) {
        entry.bl.majorVersion = BLOCK_MAJOR_VERSION_10;
        makeParentBlockSerializable(entry.bl);
        entry.bl.timestamp = height;
        entry.bl.previousBlockHash = previous;
        if (brokenLink.count(height) != 0) {
          entry.bl.previousBlockHash.data[0] ^= 1;
        }
        entry.bl.baseTransaction = coinbaseOf(height).tx;
        for (const Transaction& tx : m_transactionsByBlock[height]) {
          Blockchain::TransactionEntry transaction;
          transaction.tx = tx;
          transaction.m_global_output_indexes.assign(tx.outputs.size(), 0);
          entry.transactions.push_back(transaction);
          entry.bl.transactionHashes.push_back(getObjectHash(tx));
        }
        if (wrongTransactionHash.count(height) != 0) {
          entry.bl.transactionHashes.front().data[0] ^= 1;
        }
        if (unlistedTransaction.count(height) != 0) {
          entry.bl.transactionHashes.pop_back();
        }
        previous = get_block_hash(entry.bl);
      }
      Blockchain::TransactionEntry coinbaseEntry;
      coinbaseEntry.tx = entry.bl.baseTransaction;
      coinbaseEntry.m_global_output_indexes.assign(coinbaseEntry.tx.outputs.size(), 0);
      entry.transactions.insert(entry.transactions.begin(), coinbaseEntry);
      entry.height = static_cast<uint32_t>(height);
      entry.block_cumulative_size = 1;
      entry.cumulative_difficulty = height + 1;
      entry.already_generated_coins = height;
      m_hashes.push_back(get_block_hash(entry.bl));
      stored.push_back(entry);
    }
    stored.close();
  }

private:
  const OwnedCoinbase& coinbaseOf(size_t height) const { return m_coinbases[height - 1]; }

  OwnedCoinbase makeCoinbase(uint32_t height) const {
    OwnedCoinbase coinbase;
    Crypto::SecretKey transactionSecret;
    Crypto::generate_keys(coinbase.transactionPublicKey, transactionSecret);
    Crypto::KeyDerivation derivation;
    EXPECT_TRUE(Crypto::generate_key_derivation(m_owner.getAccountKeys().address.viewPublicKey, transactionSecret, derivation));
    EXPECT_TRUE(Crypto::derive_public_key(derivation, 0, m_owner.getAccountKeys().address.spendPublicKey, coinbase.outputKey));
    coinbase.tx.version = TRANSACTION_VERSION_1;
    coinbase.tx.unlockTime = 0;
    coinbase.tx.inputs.push_back(BaseInput{height});
    TransactionOutput output;
    output.amount = RING_AMOUNT;
    output.target = KeyOutput{coinbase.outputKey};
    coinbase.tx.outputs.push_back(output);
    addTransactionPublicKeyToExtra(coinbase.tx.extra, coinbase.transactionPublicKey);
    return coinbase;
  }

  const Currency& m_currency;
  size_t m_length;
  AccountBase m_owner;
  std::vector<OwnedCoinbase> m_coinbases;
  std::vector<std::vector<Transaction>> m_transactionsByBlock;
  std::vector<Crypto::Hash> m_hashes;
};

class RingSignatureVerifierTest : public ::testing::Test {
protected:
  RingSignatureVerifierTest()
      : logger(Logging::ERROR), currency(CurrencyBuilder(logger).testnet(true).currency()), chain(currency) {
    directory = fs::temp_directory_path() / ("chainscan-rings-" + std::to_string(::getpid()) + "-" +
                                              ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(directory);
    fs::create_directories(directory);
  }
  ~RingSignatureVerifierTest() override { fs::remove_all(directory); }

  std::vector<RingFailure> verify(unsigned threads = 2, uint32_t from = 0, uint32_t to = UINT32_MAX,
                                  VerifyTotals* totalsOut = nullptr, std::vector<std::string>* progress = nullptr) {
    freshDirectory();
    chain.write(directory);
    LocalBlockSource source(directory.string(), currency);
    std::vector<RingFailure> failures;
    std::mutex reporterMutex;
    const VerifyTotals totals = verifyRingSignatures(
        source, currency, VerifyOptions{from, to, threads},
        [&](const RingFailure& failure) {
          std::lock_guard<std::mutex> lock(reporterMutex);
          failures.push_back(failure);
        },
        [&](const std::string& message) {
          if (progress != nullptr) {
            progress->push_back(message);
          }
        });
    if (totalsOut != nullptr) {
      *totalsOut = totals;
    }
    std::sort(failures.begin(), failures.end(), [](const RingFailure& a, const RingFailure& b) {
      return std::make_pair(a.height, a.inputIndex) < std::make_pair(b.height, b.inputIndex);
    });
    return failures;
  }

  void freshDirectory() {
    fs::remove_all(directory);
    fs::create_directories(directory);
  }

  struct CliRun {
    int status;
    std::string out;
    std::string err;
  };

  CliRun scanWrittenDirectory(const VerifyOptions& options) {
    std::ostringstream out;
    std::ostringstream err;
    const int status = runRingSignatureVerification(directory.string(), currency, options, out, err);
    return CliRun{status, out.str(), err.str()};
  }

  CliRun scanChain(const VerifyOptions& options = VerifyOptions{0, UINT32_MAX, 2}) {
    freshDirectory();
    chain.write(directory);
    return scanWrittenDirectory(options);
  }

  Logging::ConsoleLogger logger;
  Currency currency;
  ChainBuilder chain;
  fs::path directory;
};

}  // namespace

TEST_F(RingSignatureVerifierTest, HonestChainHasNoFailures) {
  chain.place(8, chain.honestSpend(3, {2, 4, 5}));
  chain.place(10, chain.honestSpend(6, {1, 7}));
  VerifyTotals totals;
  for (unsigned threads : {1u, 4u}) {
    EXPECT_TRUE(verify(threads, 0, UINT32_MAX, &totals).empty());
    EXPECT_EQ(totals.keyInputs, 2u);
    EXPECT_EQ(totals.blocks, CHAIN_BLOCKS);
    EXPECT_EQ(totals.failureCount(), 0u);
  }
}

TEST_F(RingSignatureVerifierTest, TheCensusCountsInTheSameRun) {
  freshDirectory();
  chain.write(directory);
  VerifyOptions options{0, UINT32_MAX, 2};
  EXPECT_EQ(std::string::npos, scanWrittenDirectory(options).out.find("census"));
  options.census = true;
  const CliRun run = scanWrittenDirectory(options);
  EXPECT_EQ(EXIT_CLEAN, run.status);
  EXPECT_NE(std::string::npos, run.out.find("census amount=1000 total=15 mature=15 "));
  EXPECT_NE(std::string::npos, run.out.find("census-short amount=1000 mature=15 shortfall=49\n"));
}

TEST_F(RingSignatureVerifierTest, SpendWithoutSignaturesIsReportedWithItsLocation) {
  const Transaction forged = ChainBuilder::withoutSignatures(chain.honestSpend(3, {2, 4, 5}));
  chain.place(8, chain.honestSpend(6, {1, 7}));
  chain.place(11, forged);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::RingSignatureInvalid);
  EXPECT_EQ(failures[0].height, 11u);
  EXPECT_EQ(failures[0].blockHash, chain.blockHash(11));
  EXPECT_EQ(failures[0].txHash, getObjectHash(forged));
  EXPECT_EQ(failures[0].inputIndex, 0u);
}

TEST_F(RingSignatureVerifierTest, SpendWithGarbageSignaturesIsReported) {
  Transaction tx = chain.honestSpend(3, {2, 4, 5});
  for (auto& signature : tx.signatures[0]) {
    Crypto::SecretKey secret;
    Crypto::PublicKey unused;
    Crypto::generate_keys(unused, secret);
    std::copy(std::begin(secret.data), std::end(secret.data), std::begin(signature.data));
    std::copy(std::begin(secret.data), std::end(secret.data), std::begin(signature.data) + 32);
  }
  chain.place(9, tx);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::RingSignatureInvalid);
  EXPECT_EQ(failures[0].height, 9u);
}

TEST_F(RingSignatureVerifierTest, SignedTransactionAlteredAfterSigningIsReported) {
  Transaction tx = chain.honestSpend(3, {2, 4, 5});
  tx.outputs[0].amount -= 1;
  chain.place(9, tx);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::RingSignatureInvalid);
}

TEST_F(RingSignatureVerifierTest, EveryInputOfATransactionIsChecked) {
  const Transaction first = chain.honestSpend(3, {2, 4});
  const Transaction second = chain.honestSpend(6, {5, 7});
  Transaction combined = first;
  combined.inputs.push_back(second.inputs[0]);
  combined.signatures.push_back(ChainBuilder::withoutSignatures(second).signatures[0]);
  chain.place(12, combined);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 2u);
  EXPECT_EQ(failures[0].inputIndex, 0u);
  EXPECT_EQ(failures[1].inputIndex, 1u);
  EXPECT_EQ(failures[1].kind, RingFailureKind::RingSignatureInvalid);
}

TEST_F(RingSignatureVerifierTest, RingMemberBeyondTheStoredOutputsIsUnresolved) {
  Transaction tx = chain.honestSpend(3, {2, 4});
  boost::get<KeyInput>(tx.inputs[0]).outputIndexes.push_back(500);
  tx.signatures[0].emplace_back();
  chain.place(9, tx);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::MemberUnresolved);
  EXPECT_EQ(failures[0].height, 9u);
}

TEST_F(RingSignatureVerifierTest, RingMemberCreatedAfterTheSpendIsUnresolved) {
  chain.place(6, chain.honestSpend(3, {2, 12}));
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::MemberUnresolved);
  EXPECT_EQ(failures[0].height, 6u);
}

TEST_F(RingSignatureVerifierTest, RingOfAnAmountNoOutputHasIsUnresolved) {
  Transaction tx = chain.honestSpend(3, {2, 4});
  boost::get<KeyInput>(tx.inputs[0]).amount = 77;
  chain.place(9, tx);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::MemberUnresolved);
}

TEST_F(RingSignatureVerifierTest, KeyImageOutsideTheGroupIsInvalid) {
  Transaction tx = chain.honestSpend(3, {2, 4});
  boost::get<KeyInput>(tx.inputs[0]).keyImage = SMALL_ORDER_POINT;
  chain.place(9, tx);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::KeyImageInvalid);
}

TEST_F(RingSignatureVerifierTest, SecondSpendOfAKeyImageIsReusedAndOnlyThatOne) {
  chain.place(7, chain.honestSpend(3, {2, 4}));
  const Transaction again = chain.honestSpend(3, {1, 5});
  chain.place(10, again);
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::KeyImageReused);
  EXPECT_EQ(failures[0].height, 10u);
  EXPECT_EQ(failures[0].txHash, getObjectHash(again));
  EXPECT_NE(failures[0].detail.find("height 7"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, ResumeFromAHeightSkipsEarlierBlocksButKeepsTheirKeyImages) {
  chain.place(5, chain.honestSpend(2, {1, 3}));
  chain.place(6, chain.honestSpend(2, {1, 4}));
  chain.place(7, ChainBuilder::withoutSignatures(chain.honestSpend(3, {2, 4})));
  chain.place(11, ChainBuilder::withoutSignatures(chain.honestSpend(6, {1, 5})));
  chain.place(13, chain.honestSpend(3, {1, 5}));
  VerifyTotals totals;
  const std::vector<RingFailure> failures = verify(2, 10, UINT32_MAX, &totals);
  ASSERT_EQ(failures.size(), 2u);
  EXPECT_EQ(failures[0].height, 11u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::RingSignatureInvalid);
  EXPECT_EQ(failures[1].height, 13u);
  EXPECT_EQ(failures[1].kind, RingFailureKind::KeyImageReused);
  EXPECT_EQ(totals.blocks, CHAIN_BLOCKS - 10);
}

TEST_F(RingSignatureVerifierTest, UpperBoundExcludesLaterBlocks) {
  chain.place(7, ChainBuilder::withoutSignatures(chain.honestSpend(3, {2, 4})));
  chain.place(13, ChainBuilder::withoutSignatures(chain.honestSpend(6, {1, 5})));
  const std::vector<RingFailure> failures = verify(2, 0, 9);
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].height, 7u);
}

TEST_F(RingSignatureVerifierTest, ProgressNamesTheHeightToResumeFrom) {
  chain.place(8, chain.honestSpend(3, {2, 4}));
  std::vector<std::string> progress;
  verify(2, 0, UINT32_MAX, nullptr, &progress);
  ASSERT_FALSE(progress.empty());
  EXPECT_NE(progress.back().find("verified " + std::to_string(CHAIN_BLOCKS) + " of " + std::to_string(CHAIN_BLOCKS)), std::string::npos);
  EXPECT_NE(progress.back().find("resume with --from"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, FromBeyondTheChainIsAnError) {
  freshDirectory();
  chain.write(directory);
  LocalBlockSource source(directory.string(), currency);
  EXPECT_THROW(verifyRingSignatures(source, currency, VerifyOptions{CHAIN_BLOCKS + 5, UINT32_MAX, 1},
                                    [](const RingFailure&) {}, [](const std::string&) {}),
               std::runtime_error);
}

TEST_F(RingSignatureVerifierTest, ExitStatusIsZeroForAnHonestChainAndOneForAForgedSpend) {
  chain.place(8, chain.honestSpend(3, {2, 4}));
  freshDirectory();
  chain.write(directory);
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(runRingSignatureVerification(directory.string(), currency, VerifyOptions{0, UINT32_MAX, 2}, out, err), 0);
  EXPECT_NE(out.str().find("key_inputs=1"), std::string::npos);

  freshDirectory();
  chain.place(9, ChainBuilder::withoutSignatures(chain.honestSpend(6, {1, 5})));
  chain.write(directory);
  std::ostringstream forgedOut;
  EXPECT_EQ(runRingSignatureVerification(directory.string(), currency, VerifyOptions{0, UINT32_MAX, 2}, forgedOut, err), 1);
  EXPECT_NE(forgedOut.str().find("height=9 block=" + Common::podToHex(chain.blockHash(9))), std::string::npos);
  EXPECT_NE(forgedOut.str().find("failure=ring-signature-invalid"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, MissingDataDirectoryIsStatusTwo) {
  std::ostringstream out;
  std::ostringstream err;
  EXPECT_EQ(runRingSignatureVerification((directory / "absent").string(), currency, VerifyOptions{}, out, err), 2);
  EXPECT_NE(err.str().find("ring signature verification failed"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, RingMemberCreatedInTheSpendingBlockIsUnresolved) {
  chain.place(6, chain.honestSpend(3, {2, 6}));
  const std::vector<RingFailure> failures = verify();
  ASSERT_EQ(failures.size(), 1u);
  EXPECT_EQ(failures[0].kind, RingFailureKind::MemberUnresolved);
  EXPECT_EQ(failures[0].height, 6u);
}

TEST_F(RingSignatureVerifierTest, BlockThatDoesNotFollowItsPredecessorEndsTheRunAndNamesTheHeight) {
  chain.brokenLink.insert(9);
  const CliRun run = scanChain();
  EXPECT_EQ(run.status, 2);
  EXPECT_NE(run.err.find("height 9:"), std::string::npos) << run.err;
  EXPECT_NE(run.err.find("previousBlockHash"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, FirstStoredBlockMustBeTheGenesisBlockOfTheNetwork) {
  chain.foreignGenesis = true;
  const CliRun run = scanChain();
  EXPECT_EQ(run.status, 2);
  EXPECT_NE(run.err.find("height 0:"), std::string::npos) << run.err;
  EXPECT_NE(run.err.find("genesis"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, StoredTransactionThatIsNotTheOneTheBlockListsEndsTheRun) {
  chain.place(8, chain.honestSpend(3, {2, 4}));
  chain.wrongTransactionHash.insert(8);
  const CliRun run = scanChain();
  EXPECT_EQ(run.status, 2);
  EXPECT_NE(run.err.find("height 8:"), std::string::npos) << run.err;
}

TEST_F(RingSignatureVerifierTest, StoredTransactionCountThatDiffersFromTheBlockListEndsTheRun) {
  chain.place(8, chain.honestSpend(3, {2, 4}));
  chain.unlistedTransaction.insert(8);
  const CliRun run = scanChain();
  EXPECT_EQ(run.status, 2);
  EXPECT_NE(run.err.find("height 8:"), std::string::npos) << run.err;
  EXPECT_NE(run.err.find("lists 0 transactions but blocks.dat stores 1"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, CheckpointThatDisagreesWithTheStoredBlockEndsTheRunAndNamesTheHeight) {
  freshDirectory();
  chain.write(directory);
  Crypto::Hash wrong = chain.blockHash(12);
  wrong.data[5] ^= 1;
  VerifyOptions options{0, UINT32_MAX, 2};
  options.checkpoints.push_back(ExpectedBlockHash{12, wrong});
  const CliRun run = scanWrittenDirectory(options);
  EXPECT_EQ(run.status, 2);
  EXPECT_NE(run.err.find("height 12:"), std::string::npos) << run.err;
  EXPECT_NE(run.err.find("checkpoint"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, MatchingCheckpointsAreCountedOnTheTotalsLine) {
  freshDirectory();
  chain.write(directory);
  VerifyOptions options{0, UINT32_MAX, 2};
  options.checkpoints.push_back(ExpectedBlockHash{4, chain.blockHash(4)});
  options.checkpoints.push_back(ExpectedBlockHash{12, chain.blockHash(12)});
  const CliRun run = scanWrittenDirectory(options);
  EXPECT_EQ(run.status, 0) << run.err;
  EXPECT_NE(run.out.find("checkpoints_matched=2"), std::string::npos) << run.out;
}

TEST_F(RingSignatureVerifierTest, TotalsLineNamesTheTipHeightAndHash) {
  const CliRun run = scanChain();
  EXPECT_EQ(run.status, 0);
  EXPECT_NE(run.out.find("tip_height=" + std::to_string(CHAIN_BLOCKS - 1) + " tip_hash=" +
                         Common::podToHex(chain.blockHash(CHAIN_BLOCKS - 1))),
            std::string::npos)
      << run.out;
  EXPECT_EQ(run.out.find("partial"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, ScanOfPartOfTheChainIsMarkedPartialAndNeverExitsZero) {
  chain.place(8, chain.honestSpend(3, {2, 4}));
  const CliRun from = scanChain(VerifyOptions{5, UINT32_MAX, 2});
  EXPECT_EQ(from.status, 3);
  EXPECT_NE(from.out.find(" partial range_checked=5-15 stored_range=0-15"), std::string::npos) << from.out;
  EXPECT_NE(from.err.find("heights 0 to 4"), std::string::npos);
  EXPECT_NE(from.err.find("not checked in this run"), std::string::npos);

  const CliRun to = scanChain(VerifyOptions{0, 9, 2});
  EXPECT_EQ(to.status, 3);
  EXPECT_NE(to.out.find("tip_height=15 tip_hash=" + Common::podToHex(chain.blockHash(15))), std::string::npos) << to.out;
  EXPECT_NE(to.out.find(" partial range_checked=0-9 stored_range=0-15"), std::string::npos) << to.out;

  const CliRun whole = scanChain(VerifyOptions{0, CHAIN_BLOCKS - 1, 2});
  EXPECT_EQ(whole.status, 0);
}

TEST_F(RingSignatureVerifierTest, PartialScanThatFindsAFailureExitsOne) {
  chain.place(8, ChainBuilder::withoutSignatures(chain.honestSpend(3, {2, 4})));
  const CliRun run = scanChain(VerifyOptions{5, UINT32_MAX, 2});
  EXPECT_EQ(run.status, 1);
  EXPECT_NE(run.out.find("partial"), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, BytesAfterTheLastIndexedBlockAreReportedWithTheirCount) {
  freshDirectory();
  chain.write(directory);
  {
    std::ofstream blocks(directory / currency.blocksFileName(), std::ios::binary | std::ios::app);
    blocks << std::string(100, 'x');
  }
  const CliRun run = scanWrittenDirectory(VerifyOptions{0, UINT32_MAX, 2});
  EXPECT_EQ(run.status, 0) << run.err;
  EXPECT_NE(run.err.find("warning: blocks.dat holds 100 bytes after the last block"), std::string::npos) << run.err;
}

TEST_F(RingSignatureVerifierTest, BlocksLeftBehindByAPopAreAWarningNotAFailure) {
  freshDirectory();
  chain.write(directory);
  {
    SwappedVector<Blockchain::BlockEntry> stored;
    ASSERT_TRUE(stored.open((directory / currency.blocksFileName()).string(),
                            (directory / currency.blockIndexesFileName()).string(), 4));
    stored.pop_back();
    stored.close();
  }
  const CliRun run = scanWrittenDirectory(VerifyOptions{0, UINT32_MAX, 2});
  EXPECT_EQ(run.status, 0) << run.err;
  EXPECT_NE(run.err.find("warning: blocks.dat holds "), std::string::npos) << run.err;
  EXPECT_NE(run.out.find("tip_height=" + std::to_string(CHAIN_BLOCKS - 2)), std::string::npos);
}

TEST_F(RingSignatureVerifierTest, MainnetScanIsHeldToTheBuiltInCheckpointsAndATestnetScanIsNot) {
  const uint32_t firstCheckpoint = CHECKPOINTS.begin()->height;
  const Currency mainnet = CurrencyBuilder(logger).testnet(false).currency();
  for (const Currency* network : {&mainnet, static_cast<const Currency*>(&currency)}) {
    freshDirectory();
    ChainBuilder longChain(*network, firstCheckpoint + 1);
    longChain.write(directory);
    std::ostringstream out;
    std::ostringstream err;
    const int status = runRingSignatureVerification(directory.string(), *network, VerifyOptions{0, UINT32_MAX, 2}, out, err);
    if (network == &mainnet) {
      EXPECT_EQ(status, 2);
      EXPECT_NE(err.str().find("height " + std::to_string(firstCheckpoint) + ":"), std::string::npos) << err.str();
      EXPECT_NE(err.str().find("checkpoint"), std::string::npos);
    } else {
      EXPECT_EQ(status, 0) << err.str();
    }
  }
}
