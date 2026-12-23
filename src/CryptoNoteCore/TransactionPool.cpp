// Copyright (c) 2017-2022 Fuego Developers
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

#include "TransactionPool.h"
#include "AliasIndex.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <set>
#include <vector>
#include <unordered_set>

#include <boost/filesystem.hpp>

#include "Common/int-util.h"
#include "Common/Util.h"
#include "crypto/hash.h"

#include "Serialization/SerializationTools.h"
#include "Serialization/BinarySerializationTools.h"

#include "CryptoNoteFormatUtils.h"
#include "CryptoNoteTools.h"
#include "CryptoNoteConfig.h"
#include "Transfers/TransfersContainer.h"
#include "IWallet.h"
#include "Blockchain.h"
#include "HeatwaveRefusal.h"
#include "TransactionExtra.h"
#include "AliasOwnerRule.h"
#include "SubaddressTx.h"

using namespace Logging;

#undef ERROR

namespace CryptoNote
{
  namespace
  {
    struct HashLess
    {
      bool operator()(const Crypto::Hash &a, const Crypto::Hash &b) const
      {
        return memcmp(a.data, b.data, sizeof(a.data)) < 0;
      }
    };

    // What a transaction's settlement tag touches that another transaction in
    // the same block could touch too.
    struct PoolTouch
    {
      bool movesReserves = false;
      bool hasDeposit = false;
      bool hasWithdraw = false;
      uint64_t mintHeat = 0;
      Crypto::Hash depositId{};
      Crypto::Hash withdrawId{};
      std::vector<std::string> aliasNames;
      std::vector<Crypto::Hash> aliasAddressHashes;
    };

    PoolTouch getPoolTouch(const Transaction &tx)
    {
      PoolTouch touch;
      std::vector<TransactionExtraField> fields;
      if (!parseTransactionExtra(tx.extra, fields))
      {
        return touch;
      }
      for (const auto &f : fields)
      {
        if (f.type() == typeid(TransactionExtraAmmSwapAuth) ||
            f.type() == typeid(TransactionExtraLpAddAuth) ||
            f.type() == typeid(TransactionExtraLpRemoveAuth))
        {
          touch.movesReserves = true;
        }
        else if (f.type() == typeid(TransactionExtraHeatMintAuth))
        {
          touch.mintHeat = boost::get<TransactionExtraHeatMintAuth>(f).heatMinted;
        }
        else if (f.type() == typeid(TransactionExtraLimitDeposit))
        {
          touch.hasDeposit = true;
          touch.depositId = boost::get<TransactionExtraLimitDeposit>(f).orderId;
        }
        else if (f.type() == typeid(TransactionExtraLimitWithdraw))
        {
          touch.hasWithdraw = true;
          touch.withdrawId = boost::get<TransactionExtraLimitWithdraw>(f).orderId;
        }
        else if (f.type() == typeid(TransactionExtraOrderCancel))
        {
          touch.hasWithdraw = true;
          touch.withdrawId = boost::get<TransactionExtraOrderCancel>(f).orderId;
        }
        else if (f.type() == typeid(TransactionExtraAliasRegistration))
        {
          const auto &registration = boost::get<TransactionExtraAliasRegistration>(f);
          touch.aliasNames.push_back(AliasIndex::canonicalName(registration.alias));
          touch.aliasAddressHashes.push_back(registration.addressHash);
        }
        else if (f.type() == typeid(TransactionExtraAliasTransfer))
        {
          const auto &transfer = boost::get<TransactionExtraAliasTransfer>(f);
          touch.aliasNames.push_back(AliasIndex::canonicalName(transfer.alias));
          touch.aliasAddressHashes.push_back(transfer.newAddressHash);
        }
        else if (f.type() == typeid(TransactionExtraAliasRelease))
        {
          touch.aliasNames.push_back(AliasIndex::canonicalName(boost::get<TransactionExtraAliasRelease>(f).alias));
        }
      }
      return touch;
    }
  }


  //---------------------------------------------------------------------------------
  // BlockTemplate
  //---------------------------------------------------------------------------------
  class BlockTemplate
  {
  public:
    bool addTransaction(const Crypto::Hash &txid, const Transaction &tx)
    {
      if (!canAdd(tx))
      {
        return false;
      }

      for (const auto &in : tx.inputs)
      {
        if (in.type() == typeid(KeyInput))
        {
          auto r = m_keyImages.insert(boost::get<KeyInput>(in).keyImage);
          (void)r; //just to make compiler to shut up
          assert(r.second);
        }
        else if (in.type() == typeid(TransactionInputCommitmentSpend))
        {
          auto r = m_keyImages.insert(boost::get<TransactionInputCommitmentSpend>(in).keyImage);
          (void)r;
          assert(r.second);
        }
        else if (in.type() == typeid(TransactionInputCommitmentTransfer))
        {
          auto r = m_keyImages.insert(boost::get<TransactionInputCommitmentTransfer>(in).keyImage);
          (void)r;
          assert(r.second);
        }
        else if (in.type() == typeid(TransactionInputSwapNoteRefund))
        {
          auto r = m_keyImages.insert(boost::get<TransactionInputSwapNoteRefund>(in).keyImage);
          (void)r;
          assert(r.second);
        }
        else if (in.type() == typeid(TransactionInputSwapEscrow))
        {
          auto r = m_keyImages.insert(boost::get<TransactionInputSwapEscrow>(in).keyImage);
          (void)r;
          assert(r.second);
        }
        else if (in.type() == typeid(MultisignatureInput))
        {
          const auto &msig = boost::get<MultisignatureInput>(in);
          auto r = m_usedOutputs.insert(std::make_pair(msig.amount, msig.outputIndex));
          (void)r; //just to make compiler to shut up
          assert(r.second);
        }
      }

      m_txHashes.push_back(txid);
      return true;
    }

    const std::vector<Crypto::Hash> &getTransactions() const
    {
      return m_txHashes;
    }

  private:
    bool canAdd(const Transaction &tx)
    {
      for (const auto &in : tx.inputs)
      {
        if (in.type() == typeid(KeyInput))
        {
          if (m_keyImages.count(boost::get<KeyInput>(in).keyImage))
          {
            return false;
          }
        }
        else if (in.type() == typeid(TransactionInputCommitmentSpend))
        {
          if (m_keyImages.count(boost::get<TransactionInputCommitmentSpend>(in).keyImage))
          {
            return false;
          }
        }
        else if (in.type() == typeid(TransactionInputCommitmentTransfer))
        {
          if (m_keyImages.count(boost::get<TransactionInputCommitmentTransfer>(in).keyImage))
          {
            return false;
          }
        }
        else if (in.type() == typeid(TransactionInputSwapNoteRefund))
        {
          if (m_keyImages.count(boost::get<TransactionInputSwapNoteRefund>(in).keyImage))
          {
            return false;
          }
        }
        else if (in.type() == typeid(TransactionInputSwapEscrow))
        {
          if (m_keyImages.count(boost::get<TransactionInputSwapEscrow>(in).keyImage))
          {
            return false;
          }
        }
        else if (in.type() == typeid(MultisignatureInput))
        {
          const auto &msig = boost::get<MultisignatureInput>(in);
          if (m_usedOutputs.count(std::make_pair(msig.amount, msig.outputIndex)))
          {
            return false;
          }
        }
      }
      return true;
    }

    std::unordered_set<Crypto::KeyImage> m_keyImages;
    std::set<std::pair<uint64_t, uint64_t>> m_usedOutputs;
    std::vector<Crypto::Hash> m_txHashes;
  };

  using CryptoNote::BlockInfo;

  //---------------------------------------------------------------------------------
  tx_memory_pool::tx_memory_pool(
      const CryptoNote::Currency &currency,
      CryptoNote::ITransactionValidator &validator,
      CryptoNote::ITimeProvider &timeProvider,
      Logging::ILogger &log) : m_currency(currency),
                               m_validator(validator),
                               m_timeProvider(timeProvider),
                               m_txCheckInterval(60, timeProvider),
                               m_fee_index(boost::get<1>(m_transactions)),
                               logger(log, "txpool")
  {
  }

  bool tx_memory_pool::add_tx(const Transaction &tx, /*const Crypto::Hash& tx_prefix_hash,*/ const Crypto::Hash &id, size_t blobSize, tx_verification_context &tvc, bool keptByBlock, uint32_t height, uint8_t containingBlockMajorVersion)
  {
    const uint8_t newestKnownMajorVersion = std::max(containingBlockMajorVersion, m_validator.nextBlockMajorVersion());
    const bool judgedByItsBlock = keptByBlock && newestKnownMajorVersion >= BLOCK_MAJOR_VERSION_11;
    const bool judgedAsRelease11013 = keptByBlock && !judgedByItsBlock;

    if (!check_inputs_types_supported(tx))
    {
      tvc.m_verification_failed = true;
      return false;
    }

    // DoS hardening — relay-time caps. keptByBlock=true bypasses these because
    // the tx was already accepted into a block (we'd be re-adding during reorg);
    // rejecting it now would corrupt mempool recovery.
    if (!keptByBlock) {
      // 1) Cap tx.extra: anything that isn't a natural protocol field (tx public
      //    key, payment ID, MM tag, HEAT/AMM/DIGM commitments) is bloat the
      //    chain has to carry forever. 4 KB is 4x headroom over real use.
      if (tx.extra.size() > parameters::MAX_TX_EXTRA_SIZE) {
        logger(WARNING, BRIGHT_YELLOW) << "tx " << id << " rejected: extra field "
          << tx.extra.size() << " > " << parameters::MAX_TX_EXTRA_SIZE << " bytes";
        tvc.m_verification_failed = true;
        return false;
      }

      // 2) Cap total mempool bytes. Without this, a low-fee flood exhausts daemon
      //    RAM. blobSize is summed across all pooled txs; reject if adding this
      //    one would exceed MEMPOOL_SIZE_LIMIT.
      size_t current_pool_bytes = 0;
      for (const auto& item : m_transactions) {
        current_pool_bytes += item.blobSize;
      }
      if (current_pool_bytes + blobSize > parameters::MEMPOOL_SIZE_LIMIT) {
        logger(WARNING, BRIGHT_YELLOW) << "tx " << id << " rejected: mempool full ("
          << (current_pool_bytes + blobSize) << " > " << parameters::MEMPOOL_SIZE_LIMIT
          << " bytes; pool has " << m_transactions.size() << " txs)";
        tvc.m_verification_failed = true;
        return false;
      }
    }

    bool isWithdrawalTransaction = false;

    for (const auto &in : tx.inputs)
    {
      const auto &inputType = in.type();
      if (inputType == typeid(MultisignatureInput))
      {
        isWithdrawalTransaction = true;
      }
    }

    // The fee this transaction adds to the coinbase, by the next block's rules
    // (Blockchain::checkTransactionSettlement). v11+ checks its settlement
    // against the tip and takes the XFG surplus; before v11 it is inputs minus
    // outputs. Admitting outputs above inputs for mint and swap tags let the
    // fee underflow into the block template's coinbase.
    // From v11 a transaction of a received block is judged by pushBlock under
    // that block's own version. Below v11 it gets the verdict 1.10.13 gives it:
    // outputs may not exceed inputs and the flat fee floor holds. Only the
    // relay-only Heatwave tag refusal is skipped, because 1.10.13 reads those
    // extras as unknown and accepts the block.
    uint64_t fee = 0;
    bool settlesInNextBlock = true;
    if (judgedAsRelease11013)
    {
      const uint64_t inputsAmount = m_currency.getTransactionAllInputsAmount(tx, height);
      const uint64_t outputsAmount = get_outs_money_amount(tx);
      if (outputsAmount > inputsAmount)
      {
        logger(WARNING, BRIGHT_YELLOW) << "Transaction, with id " << id << " uses more money then it has: uses "
                                       << m_currency.formatAmount(outputsAmount) << ", has " << m_currency.formatAmount(inputsAmount);
        tvc.m_verification_failed = true;
        return false;
      }
      fee = inputsAmount - outputsAmount;
    }
    else
    {
      settlesInNextBlock = m_validator.checkTransactionSettlement(tx, fee);
      if (!settlesInNextBlock)
      {
        if (!judgedByItsBlock)
        {
          logger(WARNING, BRIGHT_YELLOW) << "Transaction " << id
                                         << " rejected: outputs exceed inputs or its settlement is invalid";
          tvc.m_verification_failed = true;
          return false;
        }
        fee = 0;
        tvc.m_verification_impossible = true;
      }
    }

    std::vector<TransactionExtraField> txExtraFields;
    parseTransactionExtraAt(tx.extra, txExtraFields, judgedAsRelease11013 ? BLOCK_MAJOR_VERSION_10 : m_validator.nextBlockMajorVersion());
    TransactionExtraTTL ttl;
    if (!findTransactionExtraFieldByType(txExtraFields, ttl))
    {
      ttl.ttl = 0;
    }

    bool isFusionTransaction = settlesInNextBlock && fee == 0 &&
                               m_currency.isFusionTransaction(tx, blobSize, judgedAsRelease11013 ? BLOCK_MAJOR_VERSION_10 : m_validator.nextBlockMajorVersion());

    if (ttl.ttl != 0 && !keptByBlock)
    {
      uint64_t now = static_cast<uint64_t>(time(nullptr));
      if (ttl.ttl <= now)
      {
        logger(WARNING, BRIGHT_YELLOW) << "Transaction TTL has already expired: tx = " << id << ", ttl = " << ttl.ttl;
        tvc.m_verification_failed = true;
        return false;
      }
      else if (ttl.ttl - now > m_currency.mempoolTxLiveTime() + m_currency.blockFutureTimeLimit())
      {
        logger(WARNING, BRIGHT_YELLOW) << "Transaction TTL is out of range: tx = " << id << ", ttl = " << ttl.ttl;
        tvc.m_verification_failed = true;
        return false;
      }

      if (fee != 0)
      {
        logger(WARNING, BRIGHT_YELLOW) << "Transaction with TTL has non-zero fee: tx = " << id << ", fee = " << m_currency.formatAmount(fee);
        tvc.m_verification_failed = true;
        return false;
      }
    }

    // Check minimum fee based on current block version
    // For mempool transactions, use the latest version rules
    const uint64_t minimumFee = judgedAsRelease11013
        ? m_currency.minimumFee()
        : std::max(m_currency.minimumFee(), m_validator.nextBlockMinimumFee(tx.outputs.size()));
    if (!judgedByItsBlock && !isFusionTransaction && fee < minimumFee) {
      logger(DEBUGGING) << "transaction fee is not enough: " << m_currency.formatAmount(fee) <<
        ", minimum fee: " << m_currency.formatAmount(minimumFee);
      tvc.m_verification_failed = true;
      tvc.m_tx_fee_too_small = true;
      return false;
    }

    // No block template can take a transaction over this limit.
    size_t medianSize = 0;
    size_t maxCumulativeSize = 0;
    if (!keptByBlock && m_validator.templateSizes(medianSize, maxCumulativeSize) &&
        blobSize > templateSizeLimit(fee, medianSize, maxCumulativeSize, m_currency.minerTxBlobReservedSize()))
    {
      logger(WARNING, BRIGHT_YELLOW) << "tx " << id << " too big for a block template, rejected";
      tvc.m_verification_failed = true;
      return false;
    }

    //check key images for transaction if it is not kept by block
    if (!keptByBlock)
    {
      std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
      if (haveSpentInputs(tx))
      {
        logger(WARNING) << "Transaction with id= " << id << " used already spent inputs";
        tvc.m_verification_failed = true;
        return false;
      }
    }

    BlockInfo maxUsedBlock;

    // check inputs
    bool inputsValid = m_validator.checkTransactionInputs(tx, maxUsedBlock);

    if (!inputsValid)
    {
      if (!keptByBlock)
      {
        logger(WARNING, BRIGHT_YELLOW) << "tx used wrong inputs, rejected";
        tvc.m_verification_failed = true;
        return false;
      }

      maxUsedBlock.clear();
      tvc.m_verification_impossible = true;
    }

    if (!keptByBlock)
    {
      bool sizeValid = m_validator.checkTransactionSize(blobSize);
      if (!sizeValid)
      {
        logger(WARNING, BRIGHT_YELLOW) << "tx too big, rejected";
        tvc.m_verification_failed = true;
        return false;
      }
    }

    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);

    if (!keptByBlock && m_recentlyDeletedTransactions.find(id) != m_recentlyDeletedTransactions.end())
    {
      logger(DEBUGGING) << "Trying to add recently deleted transaction. Ignore: " << id;
      tvc.m_verification_failed = false;
      tvc.m_should_be_relayed = false;
      tvc.m_added_to_pool = false;
      return true;
    }

    // add to pool
    {
      TransactionDetails txd;

      txd.id = id;
      txd.blobSize = blobSize;
      txd.tx = tx;
      txd.fee = fee;
      txd.keptByBlock = keptByBlock;
      txd.receiveTime = m_timeProvider.now();

      txd.maxUsedBlock = maxUsedBlock;
      txd.lastFailedBlock.clear();
      // Admission judged the outputs by the next block's rules, keys included.
      if (!keptByBlock && inputsValid && m_validator.nextBlockMajorVersion() >= BLOCK_MAJOR_VERSION_11)
      {
        txd.keysArePrimeOrder = true;
      }

      auto txd_p = m_transactions.insert(std::move(txd));
      if (!(txd_p.second))
      {
        logger(WARNING, BRIGHT_YELLOW) << " Transaction already exists at inserting in memory pool";
        return false;
      }
      m_paymentIdIndex.add(txd.tx);
      m_timestampIndex.add(txd.receiveTime, txd.id);

      if (ttl.ttl != 0)
      {
        m_ttlIndex.emplace(std::make_pair(id, ttl.ttl));
      }

      logger(DEBUGGING) << "Transaction " << txd.id << " added to pool";
    }

    if (height >= parameters::UPGRADE_HEIGHT_V8) {
      tvc.m_added_to_pool = true;
      tvc.m_should_be_relayed = inputsValid && settlesInNextBlock &&
                                (fee >= minimumFee || isFusionTransaction || isWithdrawalTransaction || ttl.ttl != 0);
      tvc.m_verification_failed = true;
    } else {
      tvc.m_added_to_pool = true;
      tvc.m_should_be_relayed = inputsValid && settlesInNextBlock && (fee > 0 || isFusionTransaction || ttl.ttl != 0);
      tvc.m_verification_failed = true;
    }

    if (!addTransactionInputs(id, tx, keptByBlock))
      return false;

    tvc.m_verification_failed = false;
    //succeed
    return true;
  }

  //---------------------------------------------------------------------------------
  bool tx_memory_pool::add_tx(const Transaction &tx, tx_verification_context &tvc, bool keeped_by_block, uint32_t height, uint8_t containingBlockMajorVersion)
  {
    Crypto::Hash h = NULL_HASH;
    size_t blobSize = 0;
    getObjectHash(tx, h, blobSize);
    return add_tx(tx, h, blobSize, tvc, keeped_by_block, height, containingBlockMajorVersion);
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::take_tx(const Crypto::Hash &id, Transaction &tx, size_t &blobSize, uint64_t &fee)
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    auto it = m_transactions.find(id);
    if (it == m_transactions.end())
    {
      return false;
    }

    auto &txd = *it;

    tx = txd.tx;
    blobSize = txd.blobSize;
    fee = txd.fee;

    removeTransaction(it);
    return true;
  }

  bool tx_memory_pool::getTransaction(const Crypto::Hash &id, Transaction &tx)
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    auto it = m_transactions.find(id);
    if (it == m_transactions.end())
    {
      return false;
    }

    auto &txd = *it;
    tx = txd.tx;

    return true;
  }

  //---------------------------------------------------------------------------------
  size_t tx_memory_pool::get_transactions_count() const
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    return m_transactions.size();
  }
  //---------------------------------------------------------------------------------
  void tx_memory_pool::get_transactions(std::list<Transaction> &txs) const
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    for (const auto &tx_vt : m_transactions)
    {
      txs.push_back(tx_vt.tx);
    }
  }
  //---------------------------------------------------------------------------------
  void tx_memory_pool::get_difference(const std::vector<Crypto::Hash> &known_tx_ids, std::vector<Crypto::Hash> &new_tx_ids, std::vector<Crypto::Hash> &deleted_tx_ids) const
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    std::unordered_set<Crypto::Hash> ready_tx_ids;
    for (const auto &tx : m_transactions)
    {
      TransactionCheckInfo checkInfo(tx);
      if (is_transaction_ready_to_go(tx.tx, checkInfo))
      {
        ready_tx_ids.insert(tx.id);
      }
    }

    std::unordered_set<Crypto::Hash> known_set(known_tx_ids.begin(), known_tx_ids.end());
    for (auto it = ready_tx_ids.begin(), e = ready_tx_ids.end(); it != e;)
    {
      auto known_it = known_set.find(*it);
      if (known_it != known_set.end())
      {
        known_set.erase(known_it);
        it = ready_tx_ids.erase(it);
      }
      else
      {
        ++it;
      }
    }

    new_tx_ids.assign(ready_tx_ids.begin(), ready_tx_ids.end());
    deleted_tx_ids.assign(known_set.begin(), known_set.end());
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::on_blockchain_inc(uint64_t new_block_height, const Crypto::Hash &top_block_id)
  {
    return true;
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::on_blockchain_dec(uint64_t new_block_height, const Crypto::Hash &top_block_id)
  {
    return true;
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::have_tx(const Crypto::Hash &id) const
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    if (m_transactions.count(id))
    {
      return true;
    }

    return false;
  }
  //---------------------------------------------------------------------------------
  void tx_memory_pool::lock() const
  {
    m_transactions_lock.lock();
  }
  //---------------------------------------------------------------------------------
  void tx_memory_pool::unlock() const
  {
    m_transactions_lock.unlock();
  }

  std::unique_lock<std::recursive_mutex> tx_memory_pool::obtainGuard() const
  {
    return std::unique_lock<std::recursive_mutex>(m_transactions_lock);
  }

  //---------------------------------------------------------------------------------
  bool tx_memory_pool::is_transaction_ready_to_go(const Transaction &tx, TransactionCheckInfo &txd) const
  {

    if (!m_validator.checkTransactionInputs(tx, txd.maxUsedBlock, txd.lastFailedBlock))
    {
      return false;
    }

    //if we here, transaction seems valid, but, anyway, check for key_images collisions with blockchain, just to be sure
    if (m_validator.haveSpentKeyImages(tx))
    {
      return false;
    }

    //transaction is ok.
    return true;
  }
  //---------------------------------------------------------------------------------
  std::string tx_memory_pool::print_pool(bool short_format) const
  {
    std::stringstream ss;
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    for (const auto &txd : m_fee_index)
    {
      ss << "id: " << txd.id << std::endl;

      if (!short_format)
      {
        ss << storeToJson(txd.tx) << std::endl;
      }

      ss << "blobSize: " << txd.blobSize << std::endl
         << "fee: " << m_currency.formatAmount(txd.fee) << std::endl
         << "received: " << std::ctime(&txd.receiveTime);

      auto ttlIt = m_ttlIndex.find(txd.id);
      if (ttlIt != m_ttlIndex.end())
      {
        // ctime() returns string that ends with new line
        ss << "TTL: " << std::ctime(reinterpret_cast<const time_t *>(&ttlIt->second));
      }

      ss << std::endl;
    }

    return ss.str();
  }
  //---------------------------------------------------------------------------------
  void tx_memory_pool::dropTransactionsWithSmallRings()
  {
    bool somethingRemoved = false;
    {
      std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
      for (auto it = m_transactions.begin(); it != m_transactions.end();)
      {
        if (!it->keptByBlock && !m_validator.ringsStillMeetMinimum(it->tx))
        {
          logger(INFO) << "Tx " << it->id << " removed from tx pool: a ring of it is below the ring minimum now";
          it = removeTransaction(it);
          somethingRemoved = true;
        }
        else
        {
          ++it;
        }
      }
    }
    if (somethingRemoved)
    {
      m_observerManager.notify(&ITxPoolObserver::txDeletedFromPool);
    }
  }
  //---------------------------------------------------------------------------------
  size_t tx_memory_pool::templateSizeLimit(uint64_t fee, size_t medianSize, size_t maxCumulativeSize, size_t coinbaseReserve)
  {
    if (fee == 0)
    {
      return medianSize;
    }
    return std::min((125 * medianSize) / 100 - coinbaseReserve, maxCumulativeSize);
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::fill_block_template(
      Block &bl,
      size_t median_size,
      size_t maxCumulativeSize,
      uint64_t already_generated_coins,
      size_t &total_size,
      uint64_t &fee,
      uint32_t &height)
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    total_size = 0;
    fee = 0;
    BlockTemplate blockTemplate;

    bool reservesMoved = false;
    uint64_t mintCapHeatLeft = m_validator.blockMintCapHeat();
    std::set<Crypto::Hash, HashLess> depositIds, withdrawIds, aliasAddressHashes;
    std::set<std::string> aliasNames;
    SpendTally spendsInTemplate;
    auto claimsAliasTakenInTemplate = [&](const PoolTouch &touch) {
      return std::any_of(touch.aliasNames.begin(), touch.aliasNames.end(),
                         [&](const std::string &name) { return aliasNames.count(name) > 0; }) ||
             std::any_of(touch.aliasAddressHashes.begin(), touch.aliasAddressHashes.end(),
                         [&](const Crypto::Hash &hash) { return aliasAddressHashes.count(hash) > 0; });
    };
    struct SettledCandidate
    {
      const TransactionDetails *details;
      uint64_t fee;
    };
    std::vector<SettledCandidate> candidates;
    for (const auto &txd : m_fee_index)
    {
      if (m_ttlIndex.count(txd.id) > 0)
      {
        continue;
      }

      // Re-check against the current tip: v11 settlement reads pool and order
      // state that moves every block, and the fee must be the one pushBlock
      // will count for this transaction.
      uint64_t settledFee = 0;
      if (!m_validator.checkTransactionSettlement(txd.tx, settledFee))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " no longer settles and will not be included in the block template";
        continue;
      }
      candidates.push_back({&txd, settledFee});
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const SettledCandidate &lhs, const SettledCandidate &rhs) {
      return outranks(*lhs.details, lhs.fee, *rhs.details, rhs.fee);
    });

    for (const SettledCandidate &candidate : candidates)
    {
      const TransactionDetails &txd = *candidate.details;
      const uint64_t txFee = candidate.fee;
      // Admitted before the v11 fork, a transaction may pay less than the
      // per-output floor the template's block enforces.
      if (txFee < m_validator.nextBlockMinimumFee(txd.tx.outputs.size()) &&
          !(txFee == 0 && m_currency.isFusionTransaction(txd.tx, txd.blobSize, bl.majorVersion)))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " pays less than the next block's minimum fee and will not be included in the block template";
        continue;
      }
      // Size limits first.
      const size_t blockSizeLimit =
          templateSizeLimit(txFee, median_size, maxCumulativeSize, m_currency.minerTxBlobReservedSize());
      if (blockSizeLimit < total_size + txd.blobSize)
      {
        continue;
      }
      // A tx admitted inside the F8 grace window may lack the janus base the
      // template's height now requires.
      if (!validateSubaddressTxExtra(txd.tx, bl.majorVersion, m_currency.janusBaseRequiredAtHeight(height), nullptr))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " no longer meets the subaddress extra rules and will not be included in the block template";
        continue;
      }
      if (!m_validator.outputsValidForBlock(txd.tx, height, bl.majorVersion, txd.keysArePrimeOrder))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " no longer meets the output rules and will not be included in the block template";
        continue;
      }
      if (m_currency.heatwaveRefusalActive(height, bl.majorVersion) && heatwaveTransactionRefusedBeforeV11(txd.tx))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " carries a Heatwave item refused below v11 and will not be included in the block template";
        continue;
      }
      if (!validateAliasOwners(txd.tx, bl.majorVersion, m_currency, nullptr))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " no longer meets the alias owner rule and will not be included in the block template";
        continue;
      }
      // Each candidate is checked against the tip alone, so the template keeps
      // candidates from depending on each other: one transaction that moves
      // the reserves (swap, LP add or remove) — a second would be priced
      // against reserves the first already moved — and each order id placed or
      // withdrawn once.
      const PoolTouch touch = getPoolTouch(txd.tx);
      if ((touch.movesReserves && reservesMoved) || touch.mintHeat > mintCapHeatLeft ||
          (touch.hasDeposit && (depositIds.count(touch.depositId) ||
                                depositIds.size() >= parameters::LIMIT_DEPOSITS_MAX_PER_BLOCK)) ||
          (touch.hasWithdraw && withdrawIds.count(touch.withdrawId)) || claimsAliasTakenInTemplate(touch))
      {
        continue;
      }

      // Admitted against the tip alone, two transactions spending the last
      // ring-spendable outputs of one index cannot both enter the block.
      if (!m_validator.legacySpendFitsBesides(txd.tx, spendsInTemplate))
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " would exceed the legacy spend cap beside the template's other spends and will not be included";
        continue;
      }

      TransactionCheckInfo checkInfo(txd);
      bool ready = is_transaction_ready_to_go(txd.tx, checkInfo);

      if (ready && blockTemplate.addTransaction(txd.id, txd.tx))
      {
        total_size += txd.blobSize;
        fee += txFee;
        m_validator.tallyLegacySpends(txd.tx, spendsInTemplate);
        reservesMoved = reservesMoved || touch.movesReserves;
        mintCapHeatLeft -= touch.mintHeat;
        if (touch.hasDeposit) depositIds.insert(touch.depositId);
        if (touch.hasWithdraw) withdrawIds.insert(touch.withdrawId);
        aliasNames.insert(touch.aliasNames.begin(), touch.aliasNames.end());
        aliasAddressHashes.insert(touch.aliasAddressHashes.begin(), touch.aliasAddressHashes.end());
        logger(DEBUGGING) << "Transaction " << txd.id << " included in the block template";
      }
      else
      {
        logger(DEBUGGING) << "Transaction " << txd.id << " was not included in the block template";
      }
    }

    bl.transactionHashes = blockTemplate.getTransactions();
    return true;
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::init(const std::string &config_folder)
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);

    m_config_folder = config_folder;
    std::string state_file_path = config_folder + "/" + m_currency.txPoolFileName();
    boost::system::error_code ec;
    if (!boost::filesystem::exists(state_file_path, ec))
    {
      return true;
    }

    if (!loadFromBinaryFile(*this, state_file_path))
    {
      logger(ERROR) << "Failed to load memory pool from file " << state_file_path;

      m_transactions.clear();
      m_spent_key_images.clear();
      m_spentOutputs.clear();

      m_paymentIdIndex.clear();
      m_timestampIndex.clear();
      m_ttlIndex.clear();
    }
    else
    {
      buildIndices();
    }

    removeExpiredTransactions();

    // Ignore deserialization error
    return true;
  }
  //---------------------------------------------------------------------------------
  bool tx_memory_pool::deinit()
  {
    if (!Tools::create_directories_if_necessary(m_config_folder))
    {
      logger(INFO) << "Failed to create data directory: " << m_config_folder;
      return false;
    }

    std::string state_file_path = m_config_folder + "/" + m_currency.txPoolFileName();

    if (!storeToBinaryFile(*this, state_file_path))
    {
      logger(INFO) << "Failed to serialize memory pool to file " << state_file_path;
    }

    m_paymentIdIndex.clear();
    m_timestampIndex.clear();
    m_ttlIndex.clear();

    return true;
  }

#define CURRENT_MEMPOOL_ARCHIVE_VER 1

  void serialize(CryptoNote::tx_memory_pool::TransactionDetails &td, ISerializer &s)
  {
    s(td.id, "id");
    s(td.blobSize, "blobSize");
    s(td.fee, "fee");
    s(td.tx, "tx");
    s(td.maxUsedBlock.height, "maxUsedBlock.height");
    s(td.maxUsedBlock.id, "maxUsedBlock.id");
    s(td.lastFailedBlock.height, "lastFailedBlock.height");
    s(td.lastFailedBlock.id, "lastFailedBlock.id");
    s(td.keptByBlock, "keptByBlock");
    s(reinterpret_cast<uint64_t &>(td.receiveTime), "receiveTime");
  }

  //---------------------------------------------------------------------------------
  void tx_memory_pool::serialize(ISerializer &s)
  {
    uint8_t version = CURRENT_MEMPOOL_ARCHIVE_VER;

    s(version, "version");

    if (version != CURRENT_MEMPOOL_ARCHIVE_VER)
    {
      return;
    }

    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);

    if (s.type() == ISerializer::INPUT)
    {
      m_transactions.clear();
      readSequence<TransactionDetails>(std::inserter(m_transactions, m_transactions.end()), "transactions", s);
    }
    else
    {
      writeSequence<TransactionDetails>(m_transactions.begin(), m_transactions.end(), "transactions", s);
    }

    KV_MEMBER(m_spent_key_images);
    KV_MEMBER(m_spentOutputs);
    KV_MEMBER(m_recentlyDeletedTransactions);
  }

  //---------------------------------------------------------------------------------
  void tx_memory_pool::on_idle()
  {
    m_txCheckInterval.call([this]() { return removeExpiredTransactions(); });
  }

  //---------------------------------------------------------------------------------
  bool tx_memory_pool::removeExpiredTransactions()
  {
    bool somethingRemoved = false;
    {
      std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);

      uint64_t now = m_timeProvider.now();

      for (auto it = m_recentlyDeletedTransactions.begin(); it != m_recentlyDeletedTransactions.end();)
      {
        uint64_t elapsedTimeSinceDeletion = now - it->second;
        if (elapsedTimeSinceDeletion > m_currency.numberOfPeriodsToForgetTxDeletedFromPool() * m_currency.mempoolTxLiveTime())
        {
          it = m_recentlyDeletedTransactions.erase(it);
        }
        else
        {
          ++it;
        }
      }

      for (auto it = m_transactions.begin(); it != m_transactions.end();)
      {
        uint64_t txAge = now - it->receiveTime;
        bool remove = txAge > (it->keptByBlock ? m_currency.mempoolTxFromAltBlockLiveTime() : m_currency.mempoolTxLiveTime());

        auto ttlIt = m_ttlIndex.find(it->id);
        bool ttlExpired = (ttlIt != m_ttlIndex.end() && ttlIt->second <= now);
        const bool aliasTagLost = !remove && !ttlExpired && aliasTagNoLongerApplies(*it);

        if (remove || ttlExpired || aliasTagLost)
        {
          if (aliasTagLost)
          {
            logger(INFO) << "Tx " << it->id << " removed from tx pool: its alias tag can no longer apply";
          }
          else if (ttlExpired)
          {
            logger(INFO) << "Tx " << it->id << " removed from tx pool due to expired TTL, TTL : " << ttlIt->second;
          }
          else
          {
            logger(INFO) << "Tx " << it->id << " removed from tx pool due to outdated, age: " << txAge;
          }

          // A reorg can undo the claim that beat an alias tag, so its transaction
          // may be relayed again.
          if (!aliasTagLost)
          {
            m_recentlyDeletedTransactions.emplace(it->id, now);
          }
          it = removeTransaction(it);
          somethingRemoved = true;
        }
        else
        {
          ++it;
        }
      }
    }

    if (somethingRemoved)
    {
      m_observerManager.notify(&ITxPoolObserver::txDeletedFromPool);
    }

    return true;
  }

  // An alias tag that lost its name or owner to a confirmed claim never applies
  // again on this chain, so its transaction would hold its inputs until it ages
  // out. A transaction a popped block returned may apply again; it stays.
  bool tx_memory_pool::aliasTagNoLongerApplies(const TransactionDetails &txd) const
  {
    if (txd.keptByBlock)
    {
      return false;
    }
    const PoolTouch touch = getPoolTouch(txd.tx);
    if (touch.aliasNames.empty() && touch.aliasAddressHashes.empty())
    {
      return false;
    }
    return m_validator.aliasTagsCannotApply(txd.tx);
  }

  tx_memory_pool::tx_container_t::iterator tx_memory_pool::removeTransaction(tx_memory_pool::tx_container_t::iterator i)
  {
    removeTransactionInputs(i->id, i->tx, i->keptByBlock);
    m_paymentIdIndex.remove(i->tx);
    m_timestampIndex.remove(i->receiveTime, i->id);
    m_ttlIndex.erase(i->id);
    return m_transactions.erase(i);
  }

  bool tx_memory_pool::removeTransactionInputs(const Crypto::Hash &tx_id, const Transaction &tx, bool keptByBlock)
  {
    for (const auto &in : tx.inputs)
    {
      if (in.type() == typeid(KeyInput))
      {
        const auto &txin = boost::get<KeyInput>(in);
        auto it = m_spent_key_images.find(txin.keyImage);
        if (!(it != m_spent_key_images.end()))
        {
          logger(ERROR, BRIGHT_RED) << "failed to find transaction input in key images. img=" << txin.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        std::unordered_set<Crypto::Hash> &key_image_set = it->second;
        if (!(!key_image_set.empty()))
        {
          logger(ERROR, BRIGHT_RED) << "empty key_image set, img=" << txin.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }

        auto it_in_set = key_image_set.find(tx_id);
        if (!(it_in_set != key_image_set.end()))
        {
          logger(ERROR, BRIGHT_RED) << "transaction id not found in key_image set, img=" << txin.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        key_image_set.erase(it_in_set);
        if (key_image_set.empty())
        {
          //it is now empty hash container for this key_image
          m_spent_key_images.erase(it);
        }
      }
      else if (in.type() == typeid(MultisignatureInput))
      {
        if (!keptByBlock)
        {
          const auto &msig = boost::get<MultisignatureInput>(in);
          auto output = GlobalOutput(msig.amount, msig.outputIndex);
          assert(m_spentOutputs.count(output));
          m_spentOutputs.erase(output);
        }
      }
      else if (in.type() == typeid(TransactionInputCommitmentSpend))
      {
        const auto &cin = boost::get<TransactionInputCommitmentSpend>(in);
        auto it = m_spent_key_images.find(cin.keyImage);
        if (!(it != m_spent_key_images.end()))
        {
          logger(ERROR, BRIGHT_RED) << "failed to find commitment spend input in key images. img=" << cin.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        std::unordered_set<Crypto::Hash> &key_image_set = it->second;
        if (!(!key_image_set.empty()))
        {
          logger(ERROR, BRIGHT_RED) << "empty key_image set (commitment spend), img=" << cin.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        auto it_in_set = key_image_set.find(tx_id);
        if (!(it_in_set != key_image_set.end()))
        {
          logger(ERROR, BRIGHT_RED) << "transaction id not found in key_image set (commitment spend), img=" << cin.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        key_image_set.erase(it_in_set);
        if (key_image_set.empty())
        {
          m_spent_key_images.erase(it);
        }
      }
      else if (in.type() == typeid(TransactionInputCommitmentTransfer))
      {
        const auto &xfer = boost::get<TransactionInputCommitmentTransfer>(in);
        auto it = m_spent_key_images.find(xfer.keyImage);
        if (!(it != m_spent_key_images.end()))
        {
          logger(ERROR, BRIGHT_RED) << "failed to find commitment transfer input in key images. img=" << xfer.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        std::unordered_set<Crypto::Hash> &key_image_set = it->second;
        if (!(!key_image_set.empty()))
        {
          logger(ERROR, BRIGHT_RED) << "empty key_image set (commitment transfer), img=" << xfer.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        auto it_in_set = key_image_set.find(tx_id);
        if (!(it_in_set != key_image_set.end()))
        {
          logger(ERROR, BRIGHT_RED) << "transaction id not found in key_image set (commitment transfer), img=" << xfer.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        key_image_set.erase(it_in_set);
        if (key_image_set.empty())
        {
          m_spent_key_images.erase(it);
        }
      }
      else if (in.type() == typeid(TransactionInputSwapNoteRefund))
      {
        const auto &refund = boost::get<TransactionInputSwapNoteRefund>(in);
        auto it = m_spent_key_images.find(refund.keyImage);
        if (it == m_spent_key_images.end() || it->second.erase(tx_id) != 1)
        {
          logger(ERROR, BRIGHT_RED) << "failed to find swap note refund input in key images. img=" << refund.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        if (it->second.empty())
        {
          m_spent_key_images.erase(it);
        }
      }
      else if (in.type() == typeid(TransactionInputSwapEscrow))
      {
        const auto &escrowSpend = boost::get<TransactionInputSwapEscrow>(in);
        auto it = m_spent_key_images.find(escrowSpend.keyImage);
        if (it == m_spent_key_images.end() || it->second.erase(tx_id) != 1)
        {
          logger(ERROR, BRIGHT_RED) << "failed to find swap escrow input in key images. img=" << escrowSpend.keyImage << std::endl
                                    << "transaction id = " << tx_id;
          return false;
        }
        if (it->second.empty())
        {
          m_spent_key_images.erase(it);
        }
      }
    }

    return true;
  }

  //---------------------------------------------------------------------------------
  bool tx_memory_pool::addTransactionInputs(const Crypto::Hash &id, const Transaction &tx, bool keptByBlock)
  {
    // should not fail
    for (const auto &in : tx.inputs)
    {
      if (in.type() == typeid(KeyInput))
      {
        const auto &txin = boost::get<KeyInput>(in);
        std::unordered_set<Crypto::Hash> &kei_image_set = m_spent_key_images[txin.keyImage];
        if (!(keptByBlock || kei_image_set.size() == 0))
        {
          logger(ERROR, BRIGHT_RED)
              << "internal error: keptByBlock=" << keptByBlock
              << ",  kei_image_set.size()=" << kei_image_set.size() << ENDL
              << "txin.keyImage=" << txin.keyImage << ENDL << "tx_id=" << id;
          return false;
        }
        auto ins_res = kei_image_set.insert(id);
        if (!(ins_res.second))
        {
          logger(ERROR, BRIGHT_RED) << "internal error: try to insert duplicate iterator in key_image set";
          return false;
        }
      }
      else if (in.type() == typeid(MultisignatureInput))
      {
        if (!keptByBlock)
        {
          const auto &msig = boost::get<MultisignatureInput>(in);
          auto r = m_spentOutputs.insert(GlobalOutput(msig.amount, msig.outputIndex));
          (void)r;
          assert(r.second);
        }
      }
      else if (in.type() == typeid(TransactionInputCommitmentSpend))
      {
        const auto &cin = boost::get<TransactionInputCommitmentSpend>(in);
        std::unordered_set<Crypto::Hash> &kei_image_set = m_spent_key_images[cin.keyImage];
        if (!(keptByBlock || kei_image_set.size() == 0))
        {
          logger(ERROR, BRIGHT_RED)
              << "internal error: keptByBlock=" << keptByBlock
              << ",  kei_image_set.size()=" << kei_image_set.size() << ENDL
              << "cin.keyImage=" << cin.keyImage << ENDL << "tx_id=" << id;
          return false;
        }
        auto ins_res = kei_image_set.insert(id);
        if (!(ins_res.second))
        {
          logger(ERROR, BRIGHT_RED) << "internal error: try to insert duplicate iterator in key_image set";
          return false;
        }
      }
      else if (in.type() == typeid(TransactionInputCommitmentTransfer))
      {
        const auto &xfer = boost::get<TransactionInputCommitmentTransfer>(in);
        std::unordered_set<Crypto::Hash> &kei_image_set = m_spent_key_images[xfer.keyImage];
        if (!(keptByBlock || kei_image_set.size() == 0))
        {
          logger(ERROR, BRIGHT_RED)
              << "internal error: keptByBlock=" << keptByBlock
              << ",  kei_image_set.size()=" << kei_image_set.size() << ENDL
              << "xfer.keyImage=" << xfer.keyImage << ENDL << "tx_id=" << id;
          return false;
        }
        auto ins_res = kei_image_set.insert(id);
        if (!(ins_res.second))
        {
          logger(ERROR, BRIGHT_RED) << "internal error: try to insert duplicate iterator in key_image set";
          return false;
        }
      }
      else if (in.type() == typeid(TransactionInputSwapNoteRefund))
      {
        const auto &refund = boost::get<TransactionInputSwapNoteRefund>(in);
        std::unordered_set<Crypto::Hash> &kei_image_set = m_spent_key_images[refund.keyImage];
        if (!(keptByBlock || kei_image_set.size() == 0))
        {
          logger(ERROR, BRIGHT_RED)
              << "internal error: keptByBlock=" << keptByBlock
              << ",  kei_image_set.size()=" << kei_image_set.size() << ENDL
              << "refund.keyImage=" << refund.keyImage << ENDL << "tx_id=" << id;
          return false;
        }
        auto ins_res = kei_image_set.insert(id);
        if (!(ins_res.second))
        {
          logger(ERROR, BRIGHT_RED) << "internal error: try to insert duplicate iterator in key_image set";
          return false;
        }
      }
      else if (in.type() == typeid(TransactionInputSwapEscrow))
      {
        const auto &escrowSpend = boost::get<TransactionInputSwapEscrow>(in);
        std::unordered_set<Crypto::Hash> &kei_image_set = m_spent_key_images[escrowSpend.keyImage];
        if (!(keptByBlock || kei_image_set.size() == 0))
        {
          logger(ERROR, BRIGHT_RED)
              << "internal error: keptByBlock=" << keptByBlock
              << ",  kei_image_set.size()=" << kei_image_set.size() << ENDL
              << "escrowSpend.keyImage=" << escrowSpend.keyImage << ENDL << "tx_id=" << id;
          return false;
        }
        auto ins_res = kei_image_set.insert(id);
        if (!(ins_res.second))
        {
          logger(ERROR, BRIGHT_RED) << "internal error: try to insert duplicate iterator in key_image set";
          return false;
        }
      }
    }

    return true;
  }

  //---------------------------------------------------------------------------------
  bool tx_memory_pool::haveSpentInputs(const Transaction &tx) const
  {
    for (const auto &in : tx.inputs)
    {
      if (in.type() == typeid(KeyInput))
      {
        const auto &tokey_in = boost::get<KeyInput>(in);
        if (m_spent_key_images.count(tokey_in.keyImage))
        {
          return true;
        }
      }
      else if (in.type() == typeid(MultisignatureInput))
      {
        const auto &msig = boost::get<MultisignatureInput>(in);
        if (m_spentOutputs.count(GlobalOutput(msig.amount, msig.outputIndex)))
        {
          return true;
        }
      }
      else if (in.type() == typeid(TransactionInputCommitmentSpend))
      {
        const auto &cin = boost::get<TransactionInputCommitmentSpend>(in);
        if (m_spent_key_images.count(cin.keyImage))
        {
          return true;
        }
      }
      else if (in.type() == typeid(TransactionInputCommitmentTransfer))
      {
        const auto &xfer = boost::get<TransactionInputCommitmentTransfer>(in);
        if (m_spent_key_images.count(xfer.keyImage))
        {
          return true;
        }
      }
      else if (in.type() == typeid(TransactionInputSwapNoteRefund))
      {
        if (m_spent_key_images.count(boost::get<TransactionInputSwapNoteRefund>(in).keyImage))
        {
          return true;
        }
      }
      else if (in.type() == typeid(TransactionInputSwapEscrow))
      {
        if (m_spent_key_images.count(boost::get<TransactionInputSwapEscrow>(in).keyImage))
        {
          return true;
        }
      }
    }
    return false;
  }

  bool tx_memory_pool::addObserver(ITxPoolObserver *observer)
  {
    return m_observerManager.add(observer);
  }

  bool tx_memory_pool::removeObserver(ITxPoolObserver *observer)
  {
    return m_observerManager.remove(observer);
  }

  void tx_memory_pool::buildIndices()
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    for (auto it = m_transactions.begin(); it != m_transactions.end(); it++)
    {
      m_paymentIdIndex.add(it->tx);
      m_timestampIndex.add(it->receiveTime, it->id);

      std::vector<TransactionExtraField> txExtraFields;
      parseTransactionExtra(it->tx.extra, txExtraFields);
      TransactionExtraTTL ttl;
      if (findTransactionExtraFieldByType(txExtraFields, ttl))
      {
        if (ttl.ttl != 0)
        {
          m_ttlIndex.emplace(std::make_pair(it->id, ttl.ttl));
        }
      }
    }
  }

  bool tx_memory_pool::getTransactionIdsByPaymentId(const Crypto::Hash &paymentId, std::vector<Crypto::Hash> &transactionIds)
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    return m_paymentIdIndex.find(paymentId, transactionIds);
  }

  bool tx_memory_pool::getTransactionIdsByTimestamp(uint64_t timestampBegin, uint64_t timestampEnd, uint32_t transactionsNumberLimit, std::vector<Crypto::Hash> &hashes, uint64_t &transactionsNumberWithinTimestamps)
  {
    std::lock_guard<std::recursive_mutex> lock(m_transactions_lock);
    return m_timestampIndex.find(timestampBegin, timestampEnd, transactionsNumberLimit, hashes, transactionsNumberWithinTimestamps);
  }
} // namespace CryptoNote
