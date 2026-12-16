// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// fuego-chainscan's three Heatwave findings on hand-built blocks.

#include <algorithm>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "ChainScan/ChainScanFindings.h"
#include "ChainScan/ChainScanner.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Logging/ConsoleLogger.h"
#include "crypto/crypto.h"

using namespace CryptoNote;

namespace {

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

TransactionOutput keyOutput(uint64_t amount) {
  TransactionOutput output;
  output.amount = amount;
  output.target = KeyOutput{somePoint()};
  return output;
}

Transaction spend(uint64_t inputAmount, const std::vector<uint64_t>& outputAmounts) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_1;
  KeyInput input;
  input.amount = inputAmount;
  input.outputIndexes.push_back(0);
  tx.inputs.push_back(input);
  tx.signatures.push_back(std::vector<Crypto::Signature>(1));
  for (uint64_t amount : outputAmounts) {
    tx.outputs.push_back(keyOutput(amount));
  }
  addTransactionPublicKeyToExtra(tx.extra, somePoint());
  return tx;
}

Transaction coinbase(uint32_t height) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_1;
  tx.inputs.push_back(BaseInput{height});
  tx.outputs.push_back(keyOutput(0));
  addTransactionPublicKeyToExtra(tx.extra, somePoint());
  return tx;
}

std::vector<uint8_t> extraWith(const TransactionExtraField& field) {
  std::vector<uint8_t> extra;
  addTransactionPublicKeyToExtra(extra, somePoint());
  std::vector<uint8_t> written;
  writeTransactionExtra(written, {field});
  extra.insert(extra.end(), written.begin(), written.end());
  return extra;
}

Transaction withHeatCommitment(Transaction tx) {
  tx.extra = extraWith(TransactionExtraHeatCommitment{});
  return tx;
}

Transaction withCommitmentOutput(Transaction tx) {
  TransactionOutput output;
  output.target = TransactionOutputCommitment{};
  tx.outputs.push_back(output);
  return tx;
}

Transaction withCommitmentInput(Transaction tx) {
  tx.inputs.push_back(TransactionInputCommitmentSpend{});
  tx.signatures.push_back({});
  return tx;
}

class OneShotChain : public IBlockSource {
public:
  explicit OneShotChain(const Currency& currency) {
    const Block genesis = currency.genesisBlock();
    append(genesis, {});
  }

  void add(uint8_t majorVersion, const Transaction& base, const std::vector<Transaction>& txs) {
    Block block{};
    block.majorVersion = majorVersion;
    makeParentBlockSerializable(block);
    block.timestamp = m_blocks.size();
    block.previousBlockHash = m_hashes.back();
    block.baseTransaction = base;
    for (const Transaction& tx : txs) {
      block.transactionHashes.push_back(getObjectHash(tx));
    }
    append(block, txs);
  }

  BlockBatch blocksFrom(const Crypto::Hash& knownHash) override {
    const auto known = std::find(m_hashes.begin(), m_hashes.end(), knownHash);
    BlockBatch batch;
    batch.startHeight = known == m_hashes.end() ? 0 : known - m_hashes.begin();
    batch.chainHeight = m_blocks.size();
    batch.blocks.assign(m_blocks.begin() + batch.startHeight, m_blocks.end());
    return batch;
  }

  Crypto::Hash hashAt(uint32_t height) override { return m_hashes.at(height); }

private:
  void append(const Block& block, const std::vector<Transaction>& txs) {
    block_complete_entry entry;
    entry.block = Common::asString(toBinaryArray(block));
    for (const Transaction& tx : txs) {
      entry.txs.push_back(Common::asString(toBinaryArray(tx)));
    }
    m_blocks.push_back(entry);
    m_hashes.push_back(get_block_hash(block));
  }

  std::vector<block_complete_entry> m_blocks;
  std::vector<Crypto::Hash> m_hashes;
};

struct Reported {
  uint32_t height;
  ChainScanFindingKind kind;
  std::string detail;
};

class ChainScanHeatwave : public ::testing::Test {
protected:
  ChainScanHeatwave()
      : logger(Logging::ERROR), currency(CurrencyBuilder(logger).testnet(true).currency()), chain(currency) {}

  ScanTotals scan() {
    reported.clear();
    return scanChain(chain, currency, ScanRange{},
                     [this](uint32_t height, const Crypto::Hash&, const ChainScanFinding& finding) {
                       reported.push_back({height, finding.kind, finding.detail});
                     },
                     [](const std::string&) {});
  }

  std::vector<Reported> of(ChainScanFindingKind kind) const {
    std::vector<Reported> matching;
    std::copy_if(reported.begin(), reported.end(), std::back_inserter(matching),
                 [kind](const Reported& entry) { return entry.kind == kind; });
    return matching;
  }

  Logging::ConsoleLogger logger;
  Currency currency;
  OneShotChain chain;
  std::vector<Reported> reported;
};

}  // namespace

TEST_F(ChainScanHeatwave, OrdinaryV10BlockHasNoHeatwaveFindings) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {spend(100, {60, 40}), spend(50, {50})});
  const ScanTotals totals = scan();
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::RefusedBeforeV11), 0u);
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::CoinbaseNotPlain), 0u);
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::FirstTxUnbalanced), 0u);
}

TEST_F(ChainScanHeatwave, RefusedExtraIsReportedWithItsReason) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {withHeatCommitment(spend(100, {100}))});
  const ScanTotals totals = scan();
  const auto found = of(ChainScanFindingKind::RefusedBeforeV11);
  ASSERT_EQ(found.size(), 1u);
  EXPECT_EQ(found[0].height, 1u);
  EXPECT_EQ(found[0].detail, "extra");
  EXPECT_EQ(totals.findings.at(ChainScanFindingKind::RefusedBeforeV11), 1u);
}

TEST_F(ChainScanHeatwave, RefusedOutputAndInputNameTheirIndex) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1),
            {withCommitmentInput(withCommitmentOutput(spend(100, {60, 40})))});
  scan();
  const auto found = of(ChainScanFindingKind::RefusedBeforeV11);
  ASSERT_EQ(found.size(), 2u);
  EXPECT_EQ(found[0].detail, "input 1");
  EXPECT_EQ(found[1].detail, "output 2");
}

TEST_F(ChainScanHeatwave, HeatTermMultisignatureOutputIsRefusedAndOtherTermsAreNot) {
  Transaction heat = spend(100, {100});
  MultisignatureOutput heatTerm;
  heatTerm.requiredSignatureCount = 1;
  heatTerm.term = parameters::HEAT_TERM;
  heat.outputs.push_back(TransactionOutput{0, heatTerm});
  Transaction legacy = spend(100, {100});
  MultisignatureOutput legacyTerm;
  legacyTerm.requiredSignatureCount = 1;
  legacyTerm.term = 5;
  legacy.outputs.push_back(TransactionOutput{0, legacyTerm});
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {legacy, heat});
  scan();
  const auto found = of(ChainScanFindingKind::RefusedBeforeV11);
  ASSERT_EQ(found.size(), 1u);
  EXPECT_EQ(found[0].detail, "output 1");
}

TEST_F(ChainScanHeatwave, RefusedTransactionInAV11BlockIsNotAFinding) {
  chain.add(BLOCK_MAJOR_VERSION_11, coinbase(1), {withHeatCommitment(spend(100, {100}))});
  const ScanTotals totals = scan();
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::RefusedBeforeV11), 0u);
}

TEST_F(ChainScanHeatwave, CoinbaseWithANonKeyOutputIsNotPlain) {
  chain.add(BLOCK_MAJOR_VERSION_10, withCommitmentOutput(coinbase(1)), {});
  scan();
  const auto found = of(ChainScanFindingKind::CoinbaseNotPlain);
  ASSERT_GE(found.size(), 1u);
  EXPECT_EQ(found[0].height, 1u);
}

TEST_F(ChainScanHeatwave, CoinbaseCarryingARefusedExtraIsNotPlain) {
  Transaction base = coinbase(1);
  base.extra = extraWith(TransactionExtraHeatCommitment{});
  chain.add(BLOCK_MAJOR_VERSION_10, base, {});
  scan();
  const auto found = of(ChainScanFindingKind::CoinbaseNotPlain);
  ASSERT_EQ(found.size(), 1u);
  EXPECT_EQ(found[0].detail, "extra");
}

TEST_F(ChainScanHeatwave, PlainCoinbaseAndV11CoinbaseAreNotFindings) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {});
  chain.add(BLOCK_MAJOR_VERSION_11, withCommitmentOutput(coinbase(2)), {});
  const ScanTotals totals = scan();
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::CoinbaseNotPlain), 0u);
}

TEST_F(ChainScanHeatwave, FirstTransactionSpendingLessThanItCreatesIsReported) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {spend(10, {60, 40}), spend(100, {100})});
  const ScanTotals totals = scan();
  const auto found = of(ChainScanFindingKind::FirstTxUnbalanced);
  ASSERT_EQ(found.size(), 1u);
  EXPECT_EQ(found[0].detail, "inputs 10 outputs 100");
  EXPECT_EQ(totals.findings.at(ChainScanFindingKind::FirstTxUnbalanced), 1u);
}

TEST_F(ChainScanHeatwave, OnlyTheFirstTransactionIsBalanceChecked) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {spend(100, {100}), spend(10, {100})});
  const ScanTotals totals = scan();
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::FirstTxUnbalanced), 0u);
}

TEST_F(ChainScanHeatwave, FeePayingFirstTransactionIsBalanced) {
  chain.add(BLOCK_MAJOR_VERSION_10, coinbase(1), {spend(100, {99})});
  const ScanTotals totals = scan();
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::FirstTxUnbalanced), 0u);
}

TEST_F(ChainScanHeatwave, UnbalancedFirstTransactionInAV11BlockIsNotAFinding) {
  chain.add(BLOCK_MAJOR_VERSION_11, coinbase(1), {spend(10, {100})});
  const ScanTotals totals = scan();
  EXPECT_EQ(totals.findings.count(ChainScanFindingKind::FirstTxUnbalanced), 0u);
}
