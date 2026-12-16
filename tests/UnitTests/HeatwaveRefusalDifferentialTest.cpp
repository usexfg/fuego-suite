// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// The predicate on this tree against the copy released in 1.10.13.

#include <random>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include "ChainScan/ChainScanFindings.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/HeatwaveRefusal.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "ReleasedHeatwaveRefusal.h"

using namespace CryptoNote;

namespace {

template <typename... Fields>
std::vector<TransactionExtraField> oneOfEach() {
  return {Fields{}...};
}

std::vector<TransactionExtraField> everyExtraField() {
  return oneOfEach<
    TransactionExtraPadding, TransactionExtraPublicKey, TransactionExtraAdditionalPubKeys, TransactionExtraJanusBase,
    TransactionExtraNonce, TransactionExtraMergeMiningTag, tx_extra_message, TransactionExtraTTL,
    TransactionExtraMinerBasketVote, TransactionExtraMinerParadioVote, TransactionExtraAliasRegistration,
    TransactionExtraAliasRelease, TransactionExtraAliasTransfer, TransactionExtraHeatCommitment,
    TransactionExtraBurnReceipt, TransactionExtraCdBonusClaim, TransactionExtraAmmSwap,
    TransactionExtraAmmAddLiquidity, TransactionExtraAmmRemoveLiquidity, TransactionExtraAmmCompound,
    TransactionExtraAmmClaim, TransactionExtraHeatMintAuth, TransactionExtraHeatSendAuth,
    TransactionExtraAmmSwapAuth, TransactionExtraLpAddAuth, TransactionExtraLpRemoveAuth,
    TransactionExtraOrderPlace, TransactionExtraOrderCancel, TransactionExtraMarketBuyAuth,
    TransactionExtraMarketSellAuth, TransactionExtraLimitDeposit, TransactionExtraLimitWithdraw,
    TransactionExtraTreasuryFund, TransactionExtraCdCreationFee, TransactionExtraRemintBurn, TransactionExtraHeatDust,
    TransactionExtraColdMigration, TransactionExtraLegacyBond, TransactionExtraLegacyBondClaim>();
}

std::vector<TransactionInput> everyInput() {
  return {BaseInput{}, KeyInput{}, MultisignatureInput{}, TransactionInputCommitmentSpend{},
          TransactionInputCommitmentTransfer{}, TransactionInputUnified{}, TransactionInputSwapEscrow{}};
}

std::vector<TransactionOutputTarget> everyOutputTarget() {
  std::vector<TransactionOutputTarget> targets = {KeyOutput{}, TransactionOutputCommitment{},
                                                  TransactionOutputUnified{}, TransactionOutputOrder{},
                                                  TransactionOutputSwapEscrow{}};
  for (uint32_t term : {0u, 1u, parameters::HEAT_TERM - 1, parameters::HEAT_TERM, parameters::DEPOSIT_TERM_LP,
                        parameters::HEAT_TERM / 2}) {
    MultisignatureOutput multisignature;
    multisignature.requiredSignatureCount = 1;
    multisignature.term = term;
    targets.push_back(multisignature);
  }
  return targets;
}

std::vector<uint8_t> extraOf(const std::vector<TransactionExtraField>& fields) {
  std::vector<uint8_t> extra;
  writeTransactionExtra(extra, fields);
  return extra;
}

Transaction withExtra(const std::vector<uint8_t>& extra) {
  Transaction tx;
  tx.extra = extra;
  return tx;
}

bool releasedRefuses(const Transaction& tx) { return Released_1_10_13::transactionRefused(tx); }
bool currentRefuses(const Transaction& tx) { return heatwaveTransactionRefusedBeforeV11(tx); }
bool scanRefuses(const Transaction& tx) { return !inspectHeatwaveRefusal(tx).empty(); }

bool releasedAcceptsCoinbase(const Transaction& tx) { return Released_1_10_13::coinbaseIsPlain(tx); }
bool scanAcceptsCoinbase(const Transaction& tx) { return inspectCoinbaseIsPlain(tx).empty(); }

bool releasedParses(const std::vector<uint8_t>& extra) {
  std::vector<TransactionExtraField> fields;
  return parseTransactionExtraAt(extra, fields, BLOCK_MAJOR_VERSION_10);
}

Transaction randomTransaction(std::mt19937_64& rng, bool& extraIsUnmodified) {
  const auto inputs = everyInput();
  const auto targets = everyOutputTarget();
  const auto fields = everyExtraField();
  Transaction tx;
  for (size_t i = rng() % 3; i > 0; --i) {
    tx.inputs.push_back(inputs[rng() % inputs.size()]);
  }
  for (size_t i = rng() % 4; i > 0; --i) {
    TransactionOutput output;
    output.target = targets[rng() % targets.size()];
    tx.outputs.push_back(output);
  }
  std::vector<TransactionExtraField> chosen;
  for (size_t i = rng() % 4; i > 0; --i) {
    chosen.push_back(fields[rng() % fields.size()]);
  }
  tx.extra = extraOf(chosen);
  const uint64_t damage = rng() % 4;
  extraIsUnmodified = damage == 3;
  switch (damage) {
    case 0:
      if (!tx.extra.empty()) tx.extra[rng() % tx.extra.size()] ^= static_cast<uint8_t>(1 + rng() % 255);
      break;
    case 1:
      if (!tx.extra.empty()) tx.extra.resize(rng() % tx.extra.size());
      break;
    case 2:
      for (size_t i = rng() % 12; i > 0; --i) tx.extra.push_back(static_cast<uint8_t>(rng()));
      break;
    default:
      break;
  }
  return tx;
}

}  // namespace

TEST(HeatwaveRefusalDifferential, EveryExtraFieldAloneAgrees) {
  size_t refused = 0;
  for (const TransactionExtraField& field : everyExtraField()) {
    const Transaction tx = withExtra(extraOf({field}));
    EXPECT_EQ(releasedRefuses(tx), scanRefuses(tx)) << field.type().name();
    if (releasedParses(tx.extra)) {
      EXPECT_EQ(releasedRefuses(tx), currentRefuses(tx)) << field.type().name();
    }
    refused += releasedRefuses(tx) ? 1 : 0;
  }
  EXPECT_GT(refused, 0u);
}

TEST(HeatwaveRefusalDifferential, EveryInputAndOutputAgrees) {
  size_t refused = 0;
  for (const TransactionInput& input : everyInput()) {
    Transaction tx;
    tx.inputs.push_back(input);
    EXPECT_EQ(releasedRefuses(tx), currentRefuses(tx));
    EXPECT_EQ(releasedRefuses(tx), scanRefuses(tx));
    refused += releasedRefuses(tx) ? 1 : 0;
  }
  for (const TransactionOutputTarget& target : everyOutputTarget()) {
    Transaction tx;
    TransactionOutput output;
    output.target = target;
    tx.outputs.push_back(output);
    EXPECT_EQ(releasedRefuses(tx), currentRefuses(tx));
    EXPECT_EQ(releasedRefuses(tx), scanRefuses(tx));
    EXPECT_EQ(releasedAcceptsCoinbase(tx), coinbaseIsPlainBeforeV11(tx));
    EXPECT_EQ(releasedAcceptsCoinbase(tx), scanAcceptsCoinbase(tx));
    refused += releasedRefuses(tx) ? 1 : 0;
  }
  EXPECT_EQ(refused, 7u);
}

TEST(HeatwaveRefusalDifferential, SeededRandomTransactionsAgree) {
  std::mt19937_64 rng(0x46554547ULL);
  size_t refused = 0;
  size_t clean = 0;
  for (size_t round = 0; round < 40000; ++round) {
    bool extraIsUnmodified = false;
    const Transaction tx = randomTransaction(rng, extraIsUnmodified);
    const bool released = releasedRefuses(tx);
    ASSERT_EQ(released, scanRefuses(tx)) << "round " << round;
    ASSERT_EQ(releasedAcceptsCoinbase(tx), scanAcceptsCoinbase(tx)) << "round " << round;
    if (extraIsUnmodified && releasedParses(tx.extra)) {
      ASSERT_EQ(released, currentRefuses(tx)) << "round " << round;
    }
    refused += released ? 1 : 0;
    clean += released ? 0 : 1;
  }
  EXPECT_GT(refused, 4000u);
  EXPECT_GT(clean, 4000u);
}

TEST(HeatwaveRefusalDifferential, ExtrasOnlyTheCurrentParserReadAreNotFindings) {
  std::mt19937_64 rng(7);
  size_t divergent = 0;
  for (size_t round = 0; round < 40000; ++round) {
    bool extraIsUnmodified = false;
    const Transaction tx = randomTransaction(rng, extraIsUnmodified);
    if (releasedParses(tx.extra) || !currentRefuses(tx)) {
      continue;
    }
    bool inputsOrOutputsRefused = false;
    for (const auto& input : tx.inputs) {
      inputsOrOutputsRefused = inputsOrOutputsRefused || HeatwaveRefusalDetail::inputIsHeatwave(input);
    }
    for (const auto& output : tx.outputs) {
      inputsOrOutputsRefused = inputsOrOutputsRefused || HeatwaveRefusalDetail::outputIsHeatwave(output);
    }
    if (!inputsOrOutputsRefused) {
      ++divergent;
      EXPECT_FALSE(scanRefuses(tx)) << "round " << round;
      EXPECT_FALSE(releasedRefuses(tx)) << "round " << round;
    }
  }
  EXPECT_GT(divergent, 0u);
}
