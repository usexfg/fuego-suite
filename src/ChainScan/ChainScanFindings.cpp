// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "ChainScanFindings.h"

#include <algorithm>

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/HeatwaveRefusal.h"
#include "CryptoNoteCore/OutputTargets.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/TransactionExtra.h"

namespace CryptoNote {

namespace {

void addParsedSubaddressFields(const Transaction& tx, std::vector<ChainScanFinding>& findings) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) {
    return;
  }
  TransactionExtraAdditionalPubKeys additional;
  if (findTransactionExtraFieldByType(fields, additional)) {
    findings.push_back({ChainScanFindingKind::AdditionalPubKeys, std::to_string(additional.keys.size()) + " keys"});
  }
  TransactionExtraJanusBase janus;
  if (findTransactionExtraFieldByType(fields, janus)) {
    findings.push_back({ChainScanFindingKind::JanusBase, std::to_string(janus.keys.size()) + " keys"});
  }
}

void addCommitmentOutputs(const Transaction& tx, std::vector<ChainScanFinding>& findings) {
  for (size_t i = 0; i < tx.outputs.size(); ++i) {
    if (isTermKeyOutput(tx.outputs[i].target)) {
      findings.push_back({ChainScanFindingKind::CommitmentOutput, "output " + std::to_string(i)});
    }
  }
}

bool refusedWithInput(const TransactionInput& input) {
  Transaction probe;
  probe.inputs.push_back(input);
  return heatwaveTransactionRefusedBeforeV11(probe);
}

bool refusedWithOutput(const TransactionOutput& output) {
  Transaction probe;
  probe.outputs.push_back(output);
  return heatwaveTransactionRefusedBeforeV11(probe);
}

bool fieldIsRefusedBeforeV11(const TransactionExtraField& field) {
  return HeatwaveRefusalDetail::holdsAnyOf<
    TransactionExtraHeatCommitment, TransactionExtraBurnReceipt,
    TransactionExtraColdMigration, TransactionExtraLegacyBond, TransactionExtraLegacyBondClaim,
    TransactionExtraAmmSwap, TransactionExtraAmmAddLiquidity, TransactionExtraAmmRemoveLiquidity,
    TransactionExtraAmmCompound, TransactionExtraAmmClaim,
    TransactionExtraHeatMintAuth, TransactionExtraHeatSendAuth, TransactionExtraAmmSwapAuth,
    TransactionExtraLpAddAuth, TransactionExtraLpRemoveAuth,
    TransactionExtraOrderPlace, TransactionExtraOrderCancel,
    TransactionExtraMarketBuyAuth, TransactionExtraMarketSellAuth,
    TransactionExtraLimitDeposit, TransactionExtraLimitWithdraw,
    TransactionExtraAliasRelease, TransactionExtraAliasTransfer>(field);
}

bool extraRefusedByReleasedParser(const std::vector<uint8_t>& extra) {
  std::vector<TransactionExtraField> releasedFields;
  if (!parseTransactionExtraAt(extra, releasedFields, BLOCK_MAJOR_VERSION_10)) {
    return false;
  }
  return std::any_of(releasedFields.begin(), releasedFields.end(), fieldIsRefusedBeforeV11);
}

std::vector<std::string> heatwaveRefusalReasons(const Transaction& tx) {
  std::vector<std::string> reasons;
  for (size_t i = 0; i < tx.inputs.size(); ++i) {
    if (refusedWithInput(tx.inputs[i])) {
      reasons.push_back("input " + std::to_string(i));
    }
  }
  for (size_t i = 0; i < tx.outputs.size(); ++i) {
    if (refusedWithOutput(tx.outputs[i])) {
      reasons.push_back("output " + std::to_string(i));
    }
  }
  if (extraRefusedByReleasedParser(tx.extra)) {
    reasons.push_back("extra");
  }
  return reasons;
}

} // namespace

std::vector<ChainScanFinding> inspectHeatwaveRefusal(const Transaction& tx) {
  std::vector<ChainScanFinding> findings;
  for (const std::string& reason : heatwaveRefusalReasons(tx)) {
    findings.push_back({ChainScanFindingKind::RefusedBeforeV11, reason});
  }
  return findings;
}

std::vector<ChainScanFinding> inspectCoinbaseIsPlain(const Transaction& coinbase) {
  std::vector<ChainScanFinding> findings;
  for (size_t i = 0; i < coinbase.outputs.size(); ++i) {
    if (coinbase.outputs[i].target.type() != typeid(KeyOutput)) {
      findings.push_back({ChainScanFindingKind::CoinbaseNotPlain, "output " + std::to_string(i) + " is not a key output"});
    }
  }
  for (const std::string& reason : heatwaveRefusalReasons(coinbase)) {
    findings.push_back({ChainScanFindingKind::CoinbaseNotPlain, reason});
  }
  return findings;
}

std::vector<ChainScanFinding> inspectFirstTransactionBalance(const Currency& currency, const Transaction& tx,
                                                             uint32_t height) {
  std::vector<ChainScanFinding> findings;
  const uint64_t inputs = currency.getTransactionAllInputsAmount(tx, height);
  const uint64_t outputs = getOutputAmount(tx);
  if (inputs < outputs) {
    findings.push_back({ChainScanFindingKind::FirstTxUnbalanced,
                        "inputs " + std::to_string(inputs) + " outputs " + std::to_string(outputs)});
  }
  return findings;
}

std::vector<ChainScanFinding> inspectTransaction(const Transaction& tx, uint8_t blockMajorVersion,
                                                 bool janusBaseRequired, bool isCoinbase) {
  std::vector<ChainScanFinding> findings;
  addParsedSubaddressFields(tx, findings);
  addCommitmentOutputs(tx, findings);
  std::string reason;
  if (!isCoinbase && !validateSubaddressTxExtra(tx, blockMajorVersion, janusBaseRequired, &reason)) {
    findings.push_back({ChainScanFindingKind::RejectedByRules, reason});
  }
  return findings;
}

const char* findingName(ChainScanFindingKind kind) {
  switch (kind) {
    case ChainScanFindingKind::AdditionalPubKeys: return "0x06";
    case ChainScanFindingKind::JanusBase: return "0x09";
    case ChainScanFindingKind::CommitmentOutput: return "commitment-output";
    case ChainScanFindingKind::RejectedByRules: return "rejected";
    case ChainScanFindingKind::RefusedBeforeV11: return "refused-before-v11";
    case ChainScanFindingKind::CoinbaseNotPlain: return "coinbase-not-plain";
    case ChainScanFindingKind::FirstTxUnbalanced: return "first-tx-unbalanced";
  }
  return "unknown";
}

} // namespace CryptoNote
