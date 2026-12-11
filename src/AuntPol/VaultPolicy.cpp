// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include "VaultPolicy.h"
#include "VaultUtxoSet.h"
#include "CryptoNoteCore/TransactionExtra.h"

namespace CryptoNote {

bool VaultPolicy::isPermitted(
    const Transaction& tx,
    VaultPartition source,
    const VaultUtxoSet& utxoSet) {

    std::vector<TransactionExtraField> extraFields;
    if (!parseTransactionExtra(tx.extra, extraFields)) {
        return false;
    }

    bool hasAmmAdd  = false;
    bool hasAmmRem  = false;
    bool hasMintAuth = false;

    for (const auto& field : extraFields) {
        if (field.type() == typeid(TransactionExtraAmmAddLiquidity)) {
            hasAmmAdd = true;
        }
        if (field.type() == typeid(TransactionExtraAmmRemoveLiquidity)) {
            hasAmmRem = true;
        }
        if (field.type() == typeid(TransactionExtraHeatMintAuth)) {
            hasMintAuth = true;
        }
    }

    switch (source) {
        case VaultPartition::CD_APY_POOL: {
            // Permit only if at least one CommitmentSpend input declares nonzero
            // claimedInterest. Per-input amount caps are enforced by
            // checkCommitmentSpendInput() in Blockchain.cpp; this gate ensures
            // no unrelated transaction can drain the yield pool by presenting
            // a vault key image without an accompanying interest claim.
            for (const auto& input : tx.inputs) {
                if (input.type() == typeid(TransactionInputCommitmentSpend)) {
                    if (boost::get<TransactionInputCommitmentSpend>(input).claimedInterest > 0)
                        return true;
                }
            }
            return false;
        }

        case VaultPartition::LP_RESERVE:
            return hasAmmAdd || hasAmmRem;

        case VaultPartition::GENERAL_RESERVE:
            return hasMintAuth;

        case VaultPartition::PWR:
            return false;

        case VaultPartition::BONUS_VAULT:
            // No spend mechanism defined yet; explicitly reject to avoid
            // silently routing to the default-deny case if new enum values are added.
            return false;

        default:
            return false;
    }
}

} // namespace CryptoNote
