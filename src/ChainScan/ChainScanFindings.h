// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "CryptoNote.h"
#include "CryptoNoteCore/Currency.h"

namespace CryptoNote {

enum class ChainScanFindingKind {
  AdditionalPubKeys,   // a parsed 0x06 field
  JanusBase,           // a parsed 0x09 field
  CommitmentOutput,    // a TransactionOutputCommitment or TransactionOutputNote output
  RejectedByRules,     // validateSubaddressTxExtra refuses the tx at its block
  RefusedBeforeV11,    // a regular tx heatwaveTransactionRefusedBeforeV11 refuses
  CoinbaseNotPlain,    // a coinbase coinbaseIsPlainBeforeV11 rejects
  FirstTxUnbalanced,   // the first regular tx of a block spends less than it creates
};

struct ChainScanFinding {
  ChainScanFindingKind kind;
  std::string detail;
};

// Everything a node built from this tree would object to, or that F5 would
// strand, in one transaction of a block at the given version and height.
std::vector<ChainScanFinding> inspectTransaction(const Transaction& tx, uint8_t blockMajorVersion,
                                                 bool janusBaseRequired, bool isCoinbase);

std::vector<ChainScanFinding> inspectHeatwaveRefusal(const Transaction& tx);
std::vector<ChainScanFinding> inspectCoinbaseIsPlain(const Transaction& coinbase);
std::vector<ChainScanFinding> inspectFirstTransactionBalance(const Currency& currency, const Transaction& tx,
                                                             uint32_t height);

const char* findingName(ChainScanFindingKind kind);

} // namespace CryptoNote
