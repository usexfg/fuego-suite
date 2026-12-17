// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// The 1.10.13 predicate, verbatim, compiled alone under distinct symbol names. Its parser and the
// field types it tests are the vendored 1.10.13 ones, so it cannot be merged with this tree's.

#include "CryptoNoteBasic.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Release11013TransactionExtra.h"

#define HeatwaveRefusalDetail Released_1_10_13_Detail
#define heatwaveTransactionRefusedBeforeV11 released_1_10_13_transactionRefused
#define coinbaseIsPlainBeforeV11 released_1_10_13_coinbaseIsPlain
#define parseTransactionExtra Release11013::parseTransactionExtra
#define TransactionExtraField Release11013::TransactionExtraField
#define TransactionExtraHeatCommitment Release11013::TransactionExtraHeatCommitment
#define TransactionExtraBurnReceipt Release11013::TransactionExtraBurnReceipt
#define TransactionExtraColdMigration Release11013::TransactionExtraColdMigration
#define TransactionExtraLegacyBond Release11013::TransactionExtraLegacyBond
#define TransactionExtraLegacyBondClaim Release11013::TransactionExtraLegacyBondClaim
#define TransactionExtraAmmSwap Release11013::TransactionExtraAmmSwap
#define TransactionExtraAmmAddLiquidity Release11013::TransactionExtraAmmAddLiquidity
#define TransactionExtraAmmRemoveLiquidity Release11013::TransactionExtraAmmRemoveLiquidity
#define TransactionExtraAmmCompound Release11013::TransactionExtraAmmCompound
#define TransactionExtraAmmClaim Release11013::TransactionExtraAmmClaim
#define TransactionExtraHeatMintAuth Release11013::TransactionExtraHeatMintAuth
#define TransactionExtraHeatSendAuth Release11013::TransactionExtraHeatSendAuth
#define TransactionExtraAmmSwapAuth Release11013::TransactionExtraAmmSwapAuth
#define TransactionExtraLpAddAuth Release11013::TransactionExtraLpAddAuth
#define TransactionExtraLpRemoveAuth Release11013::TransactionExtraLpRemoveAuth
#define TransactionExtraOrderPlace Release11013::TransactionExtraOrderPlace
#define TransactionExtraOrderCancel Release11013::TransactionExtraOrderCancel
#define TransactionExtraMarketBuyAuth Release11013::TransactionExtraMarketBuyAuth
#define TransactionExtraMarketSellAuth Release11013::TransactionExtraMarketSellAuth
#define TransactionExtraLimitDeposit Release11013::TransactionExtraLimitDeposit
#define TransactionExtraLimitWithdraw Release11013::TransactionExtraLimitWithdraw
#define TransactionExtraAliasRelease Release11013::TransactionExtraAliasRelease
#define TransactionExtraAliasTransfer Release11013::TransactionExtraAliasTransfer
#include "fixtures/HeatwaveRefusal_1_10_13.h"
#undef parseTransactionExtra
#undef TransactionExtraField
#undef TransactionExtraHeatCommitment
#undef TransactionExtraBurnReceipt
#undef TransactionExtraColdMigration
#undef TransactionExtraLegacyBond
#undef TransactionExtraLegacyBondClaim
#undef TransactionExtraAmmSwap
#undef TransactionExtraAmmAddLiquidity
#undef TransactionExtraAmmRemoveLiquidity
#undef TransactionExtraAmmCompound
#undef TransactionExtraAmmClaim
#undef TransactionExtraHeatMintAuth
#undef TransactionExtraHeatSendAuth
#undef TransactionExtraAmmSwapAuth
#undef TransactionExtraLpAddAuth
#undef TransactionExtraLpRemoveAuth
#undef TransactionExtraOrderPlace
#undef TransactionExtraOrderCancel
#undef TransactionExtraMarketBuyAuth
#undef TransactionExtraMarketSellAuth
#undef TransactionExtraLimitDeposit
#undef TransactionExtraLimitWithdraw
#undef TransactionExtraAliasRelease
#undef TransactionExtraAliasTransfer
#undef HeatwaveRefusalDetail
#undef heatwaveTransactionRefusedBeforeV11
#undef coinbaseIsPlainBeforeV11

#include "ReleasedHeatwaveRefusal.h"

namespace CryptoNote {
namespace Released_1_10_13 {

bool transactionRefused(const Transaction& tx) { return released_1_10_13_transactionRefused(tx); }
bool coinbaseIsPlain(const Transaction& coinbase) { return released_1_10_13_coinbaseIsPlain(coinbase); }

}  // namespace Released_1_10_13
}  // namespace CryptoNote
