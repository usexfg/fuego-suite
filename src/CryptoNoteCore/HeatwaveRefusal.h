#pragma once

#include <typeinfo>
#include <vector>

#include <boost/variant/get.hpp>

#include "CryptoNoteBasic.h"
#include "CryptoNoteConfig.h"
#include "TransactionExtra.h"

namespace CryptoNote {

namespace HeatwaveRefusalDetail {

template <typename... Refused>
bool holdsAnyOf(const TransactionExtraField& field) {
  return ((field.type() == typeid(Refused)) || ...);
}

inline bool extraCarriesHeatwaveField(const std::vector<uint8_t>& extra) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtraAt(extra, fields, BLOCK_MAJOR_VERSION_10)) {
    return false;
  }
  for (const TransactionExtraField& field : fields) {
    if (holdsAnyOf<
          TransactionExtraHeatCommitment, TransactionExtraBurnReceipt,
          TransactionExtraColdMigration, TransactionExtraLegacyBond, TransactionExtraLegacyBondClaim,
          TransactionExtraAmmSwap, TransactionExtraAmmAddLiquidity, TransactionExtraAmmRemoveLiquidity,
          TransactionExtraAmmCompound, TransactionExtraAmmClaim,
          TransactionExtraHeatMintAuth, TransactionExtraHeatSendAuth, TransactionExtraAmmSwapAuth,
          TransactionExtraLpAddAuth, TransactionExtraLpRemoveAuth,
          TransactionExtraOrderPlace, TransactionExtraOrderCancel,
          TransactionExtraMarketBuyAuth, TransactionExtraMarketSellAuth,
          TransactionExtraLimitDeposit, TransactionExtraLimitWithdraw,
          TransactionExtraAliasRelease, TransactionExtraAliasTransfer>(field)) {
      return true;
    }
  }
  return false;
}

inline bool inputIsHeatwave(const TransactionInput& input) {
  return input.type() == typeid(TransactionInputCommitmentSpend) ||
         input.type() == typeid(TransactionInputCommitmentTransfer) ||
         input.type() == typeid(TransactionInputUnified);
}

inline bool outputIsHeatwave(const TransactionOutput& output) {
  if (output.target.type() == typeid(MultisignatureOutput)) {
    return boost::get<MultisignatureOutput>(output.target).term == parameters::HEAT_TERM;
  }
  return output.target.type() == typeid(TransactionOutputCommitment) ||
         output.target.type() == typeid(TransactionOutputUnified) ||
         output.target.type() == typeid(TransactionOutputOrder);
}

}  // namespace HeatwaveRefusalDetail

inline bool heatwaveTransactionRefusedBeforeV11(const Transaction& tx) {
  for (const TransactionInput& input : tx.inputs) {
    if (HeatwaveRefusalDetail::inputIsHeatwave(input)) {
      return true;
    }
  }
  for (const TransactionOutput& output : tx.outputs) {
    if (HeatwaveRefusalDetail::outputIsHeatwave(output)) {
      return true;
    }
  }
  return HeatwaveRefusalDetail::extraCarriesHeatwaveField(tx.extra);
}

inline bool coinbaseIsPlainBeforeV11(const Transaction& coinbase) {
  for (const TransactionOutput& output : coinbase.outputs) {
    if (output.target.type() != typeid(KeyOutput)) {
      return false;
    }
  }
  return !heatwaveTransactionRefusedBeforeV11(coinbase);
}

}  // namespace CryptoNote
