// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include <boost/utility/value_init.hpp>

#include "gtest/gtest.h"

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/ITimeProvider.h"
#include "CryptoNoteCore/ITransactionValidator.h"
#include "CryptoNoteCore/TransactionPool.h"
#include "Logging/ConsoleLogger.h"
#include "crypto/crypto.h"

using namespace CryptoNote;

namespace {

// The next block's rules as a test sets them; the fee is the XFG surplus.
class NextBlockValidator : public ITransactionValidator {
public:
  uint8_t version = BLOCK_MAJOR_VERSION_11;
  uint64_t floor = 0;
  bool settles = true;

  bool checkTransactionInputs(const Transaction&, BlockInfo&) override { return true; }
  bool checkTransactionInputs(const Transaction&, BlockInfo&, BlockInfo&) override { return true; }
  bool haveSpentKeyImages(const Transaction&) override { return false; }
  bool checkTransactionSize(size_t) override { return true; }
  bool checkTransactionSettlement(const Transaction& tx, uint64_t& fee) override {
    uint64_t inputs = 0;
    get_inputs_money_amount(tx, inputs);
    fee = inputs - get_outs_money_amount(tx);
    return settles;
  }
  uint64_t nextBlockMinimumFee(size_t) override { return floor; }
  uint8_t nextBlockMajorVersion() override { return version; }
};

class FixedTimeProvider : public ITimeProvider {
public:
  time_t now() override { return 1700000000; }
};

KeyOutput freshKeyOutput() {
  KeyOutput target;
  Crypto::SecretKey unused;
  Crypto::generate_keys(target.key, unused);
  return target;
}

Transaction spend(const std::vector<uint64_t>& inputs, const std::vector<uint64_t>& outputs) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_1;
  for (uint64_t amount : inputs) {
    KeyInput in{};
    in.amount = amount;
    Crypto::SecretKey unused;
    Crypto::PublicKey image;
    Crypto::generate_keys(image, unused);
    in.keyImage = reinterpret_cast<const Crypto::KeyImage&>(image);
    tx.inputs.push_back(in);
  }
  for (uint64_t amount : outputs) {
    TransactionOutput out;
    out.amount = amount;
    out.target = freshKeyOutput();
    tx.outputs.push_back(out);
  }
  return tx;
}

class PoolNextBlockRules : public ::testing::Test {
protected:
  PoolNextBlockRules()
      : logger(Logging::ERROR), currency(CurrencyBuilder(logger).currency()), pool(currency, validator, clock, logger) {}

  tx_verification_context add(const Transaction& tx, bool keptByBlock) {
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    pool.add_tx(tx, tvc, keptByBlock, 0);
    return tvc;
  }

  size_t templateCount(uint8_t blockVersion) { return templateHashes(blockVersion).size(); }

  std::vector<Crypto::Hash> templateHashes(uint8_t blockVersion) {
    Block block{};
    block.majorVersion = blockVersion;
    size_t totalSize = 0;
    uint64_t fee = 0;
    uint32_t height = 0;
    EXPECT_TRUE(pool.fill_block_template(block, 100000, 1000000, 0, totalSize, fee, height));
    return block.transactionHashes;
  }

  const uint64_t C = parameters::COIN;
  Logging::ConsoleLogger logger;
  Currency currency;
  NextBlockValidator validator;
  FixedTimeProvider clock;
  tx_memory_pool pool;
};

} // namespace

TEST_F(PoolNextBlockRules, TemplateSkipsTransactionsBelowTheNextBlockFloor) {
  const uint64_t fee = currency.minimumFee();
  ASSERT_TRUE(add(spend({2 * C}, {2 * C - fee}), false).m_added_to_pool);
  validator.floor = fee + 1;
  EXPECT_EQ(0u, templateCount(BLOCK_MAJOR_VERSION_12));
  validator.floor = fee;
  EXPECT_EQ(1u, templateCount(BLOCK_MAJOR_VERSION_12));
}

TEST_F(PoolNextBlockRules, RelayedTransactionsMustPayTheNextBlockFloor) {
  const uint64_t fee = currency.minimumFee();
  validator.floor = fee + 1;
  const tx_verification_context tvc = add(spend({2 * C}, {2 * C - fee}), false);
  EXPECT_FALSE(tvc.m_added_to_pool);
  EXPECT_TRUE(tvc.m_tx_fee_too_small);
}

// A received block's transactions are judged by pushBlock under that block's
// version. A branch forking below the upgrade height carries v11 transactions
// the next v12 block would refuse; refusing them here would refuse the branch.
TEST_F(PoolNextBlockRules, TransactionsOfAReceivedBlockSkipTheNextBlockRules) {
  validator.version = BLOCK_MAJOR_VERSION_12;
  validator.floor = 20 * parameters::MINIMUM_FEE_PER_OUTPUT_V12;
  const Transaction wide = spend({20 * C + currency.minimumFee()}, std::vector<uint64_t>(20, C));
  ASSERT_FALSE(add(wide, false).m_added_to_pool);
  const tx_verification_context kept = add(wide, true);
  EXPECT_TRUE(kept.m_added_to_pool);
  EXPECT_FALSE(kept.m_verification_failed);

  validator.settles = false;
  const Transaction unsettled = spend({3 * C}, {C});
  ASSERT_FALSE(add(unsettled, false).m_added_to_pool);
  const tx_verification_context keptUnsettled = add(unsettled, true);
  EXPECT_TRUE(keptUnsettled.m_added_to_pool);
  EXPECT_TRUE(keptUnsettled.m_verification_impossible);
  EXPECT_FALSE(keptUnsettled.m_should_be_relayed);
  EXPECT_EQ(0u, templateCount(BLOCK_MAJOR_VERSION_12)) << "the template re-checks settlement";
}

// Before v12 the pool judges a received block's transactions as it always did.
TEST_F(PoolNextBlockRules, TransactionsOfAReceivedBlockFaceTheNextBlockRulesBeforeV12) {
  validator.version = BLOCK_MAJOR_VERSION_11;
  const tx_verification_context freeOfFee = add(spend({3 * C}, {3 * C}), true);
  EXPECT_FALSE(freeOfFee.m_added_to_pool);
  EXPECT_TRUE(freeOfFee.m_tx_fee_too_small);

  validator.settles = false;
  const tx_verification_context unsettled = add(spend({3 * C}, {C}), true);
  EXPECT_FALSE(unsettled.m_added_to_pool);
  EXPECT_TRUE(unsettled.m_verification_failed);
  EXPECT_FALSE(unsettled.m_verification_impossible);
}

// 14 inputs of 1 XFG: the digit split is {4, 10}, the note split {1, 3, 10}.
TEST_F(PoolNextBlockRules, AFusionFollowsTheNextBlockVersion) {
  const std::vector<uint64_t> fourteenOnes(parameters::FUSION_TX_MIN_INPUT_COUNT + 2, C);
  const Transaction noteFusion = spend(fourteenOnes, {C, 3 * C, 10 * C});
  const Transaction digitFusion = spend(fourteenOnes, {4 * C, 10 * C});

  validator.version = BLOCK_MAJOR_VERSION_11;
  EXPECT_FALSE(add(noteFusion, false).m_added_to_pool);
  EXPECT_TRUE(add(digitFusion, false).m_added_to_pool);

  validator.version = BLOCK_MAJOR_VERSION_12;
  validator.floor = currency.minimumFee();
  EXPECT_TRUE(add(noteFusion, false).m_added_to_pool);
  const std::vector<Crypto::Hash> templated = templateHashes(BLOCK_MAJOR_VERSION_12);
  ASSERT_EQ(1u, templated.size());
  EXPECT_EQ(getObjectHash(noteFusion), templated.front()) << "the digit fusion pays no v12 floor";
}
