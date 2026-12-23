// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <optional>

#include "CryptoNoteBasic.h"
#include "LegacySpendCap.h"

namespace CryptoNote {

  struct BlockInfo {
    uint32_t height;
    Crypto::Hash id;

    BlockInfo() {
      clear();
    }

    void clear() {
      height = 0;
      id = CryptoNote::NULL_HASH;
    }

    bool empty() const {
      return id == CryptoNote::NULL_HASH;
    }
  };

  class ITransactionValidator {
  public:
    virtual ~ITransactionValidator() {}

    virtual bool checkTransactionInputs(const CryptoNote::Transaction& tx, BlockInfo& maxUsedBlock) = 0;
    virtual bool checkTransactionInputs(const CryptoNote::Transaction& tx, BlockInfo& maxUsedBlock, BlockInfo& lastFailed) = 0;
    virtual bool haveSpentKeyImages(const CryptoNote::Transaction& tx) = 0;
    virtual bool checkTransactionSize(size_t blobSize) = 0;
    // Checks tx against the rules of the next block and returns the fee it
    // adds to the coinbase. v11+: the settlement rule — HEAT and LP balance
    // exactly and the fee is the XFG surplus. Earlier: inputs minus outputs,
    // false when outputs exceed inputs.
    virtual bool checkTransactionSettlement(const CryptoNote::Transaction& tx, uint64_t& fee) = 0;
    // HEAT the next block may mint in total; block templates stop adding
    // mints once it is reached.
    virtual uint64_t blockMintCapHeat() { return UINT64_MAX; }
    // Minimum fee the next block requires of a non-fusion transaction with
    // `outputCount` outputs (none before v11); the pool's own floor applies
    // when it is higher.
    virtual uint64_t nextBlockMinimumFee(size_t outputCount) { return 0; }
    // Major version of the next block, whose rules a fusion must follow.
    virtual uint8_t nextBlockMajorVersion() { return BLOCK_MAJOR_VERSION_1; }
    // True when the chain is loaded at v11 or later and an alias tag of tx can
    // no longer apply to it (its alias or owner went to a confirmed claim).
    virtual bool aliasTagsCannotApply(const CryptoNote::Transaction& tx) { return false; }
    // Output rules of the block being built: a tx admitted under an earlier
    // version, or through keptByBlock, can fail them at the template height.
    // `keysArePrimeOrder` is the caller's cache for the transaction's key check,
    // which no height or version changes.
    virtual bool outputsValidForBlock(const CryptoNote::Transaction& tx, uint32_t height, uint8_t blockMajorVersion,
                                      std::optional<bool>& keysArePrimeOrder) { return true; }
    // The median block size and the size cap the next block template works
    // with. False when there is no chain to take them from.
    virtual bool templateSizes(size_t& medianSize, size_t& maxCumulativeSize) { return false; }
    // False once the next block's ring minimum refuses a ring of tx.
    virtual bool ringsStillMeetMinimum(const CryptoNote::Transaction& tx) { return true; }
    // From v11 a ring index holds at most as many spent key images as it has
    // outputs a ring can spend. True when tx still fits the next block beside
    // the chain and `pending`, the spends of transactions the block template
    // already took.
    virtual bool legacySpendFitsBesides(const CryptoNote::Transaction& tx, const SpendTally& pending) { return true; }
    virtual void tallyLegacySpends(const CryptoNote::Transaction& tx, SpendTally& pending) {}
  };

}
