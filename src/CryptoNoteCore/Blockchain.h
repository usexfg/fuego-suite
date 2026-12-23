// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2014-2017 XDN developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
//
// This file is part of Fuego.
//
// Fuego is free & open source software distributed in the hope
// that it will be useful, but WITHOUT ANY WARRANTY; without even
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You may redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>

#pragma once

#include "Common/Int128.h"

#include <atomic>
#include <functional>
#include <cstring>
#include <deque>
#include <set>

#include "../../external/parallel_hashmap/phmap.h"

#include "../Common/ObserverManager.h"
#include "../Common/Util.h"
#include "BlockIndex.h"
#include "Checkpoints.h"
#include "Currency.h"
#include "BankingIndex.h"
#include "CommitmentIndex.h"
#include "ReleaseRegistry.h"
#include "HeatMintEngine.h"
#include "DigmMintEngine.h"
#include "FuegoCostIndex.h"
#include "AmmPool.h"
#include "OrderbookTypes.h"
#include "../Common/FixedPoint.h"
#include "AuntPol/VaultTypes.h"
#include "AuntPol/VaultUtxoSet.h"
#include "AuntPol/VaultPolicy.h"
#include "IBlockchainStorageObserver.h"
#include "ITransactionValidator.h"
#include "SwappedVector.h"
#include "UpgradeDetector.h"
#include "CryptoNoteFormatUtils.h"
#include "TransactionPool.h"
#include "AliasIndex.h"
#include "BlockchainIndices.h"
#include "IndexManager.h"
#include "LegacySpendCap.h"
#include "UsableRingOutputs.h"

#include "MessageQueue.h"
#include "BlockchainMessages.h"
#include "IntrusiveLinkedList.h"
#include "TransactionExtra.h"

#include "../Logging/LoggerRef.h"

#include <thread>
#include <atomic>

#undef ERROR
using phmap::parallel_flat_hash_map;
namespace CryptoNote {
  struct AuctionResult;

  struct NOTIFY_REQUEST_GET_OBJECTS_request;
  struct NOTIFY_RESPONSE_GET_OBJECTS_request;
  struct COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS_request;
  struct COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS_response;
  struct COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS_outs_for_amount;
  struct COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry;
  using CryptoNote::BlockInfo;

  class Blockchain : public CryptoNote::ITransactionValidator {
  public:
    Blockchain(const Currency &currency, tx_memory_pool &tx_pool, Logging::ILogger &logger, bool blockchainIndexesEnabled, bool blockchainAutosaveEnabled);

    bool addObserver(IBlockchainStorageObserver* observer);
    bool removeObserver(IBlockchainStorageObserver* observer);
    void rebuildCache();
    bool storeCache();

    // ITransactionValidator
    virtual bool checkTransactionInputs(const CryptoNote::Transaction& tx, BlockInfo& maxUsedBlock) override;
    virtual bool checkTransactionInputs(const CryptoNote::Transaction& tx, BlockInfo& maxUsedBlock, BlockInfo& lastFailed) override;
    virtual bool haveSpentKeyImages(const CryptoNote::Transaction& tx) override;
    virtual bool checkTransactionSize(size_t blobSize) override;
    virtual bool checkTransactionSettlement(const CryptoNote::Transaction& tx, uint64_t& fee) override;
    virtual bool aliasTagsCannotApply(const CryptoNote::Transaction& tx) override;
    virtual uint64_t blockMintCapHeat() override;
    virtual bool outputsValidForBlock(const CryptoNote::Transaction& tx, uint32_t height, uint8_t blockMajorVersion,
                                      std::optional<bool>& keysArePrimeOrder) override;
    virtual bool templateSizes(size_t& medianSize, size_t& maxCumulativeSize) override;
    virtual bool ringsStillMeetMinimum(const CryptoNote::Transaction& tx) override;
    virtual uint64_t nextBlockMinimumFee(size_t outputCount) override;
    virtual uint8_t nextBlockMajorVersion() override;
    virtual bool legacySpendFitsBesides(const CryptoNote::Transaction& tx, const SpendTally& pending) override;
    virtual void tallyLegacySpends(const CryptoNote::Transaction& tx, SpendTally& pending) override;
    bool paysMinimumFee(const Transaction& tx, size_t blobSize, uint64_t fee, uint8_t blockMajorVersion) const;
    // The Hearth state the next block must commit to (see HearthState).
    HearthState currentHearthState() const;
    // XFG the CD outputs of `tx` owe as creation fee at `height`; createsCd
    // is set when it has any. 0 with createsCd means no oracle price yet.
    uint64_t cdCreationFeeXfgFor(const Transaction& tx, uint32_t height, bool& createsCd) const;

    bool init() { return init(Tools::getDefaultDataDirectory(), true); }
    bool init(const std::string& config_folder, bool load_existing);
    bool deinit();

    bool getLowerBound(uint64_t timestamp, uint64_t startOffset, uint32_t& height);
    std::vector<Crypto::Hash> getBlockIds(uint32_t startHeight, uint32_t maxCount);

    void setCheckpoints(Checkpoints&& chk_pts) { m_checkpoints = std::move(chk_pts); }
    bool getBlocks(uint32_t start_offset, uint32_t count, std::list<Block>& blocks, std::list<Transaction>& txs);
    bool getBlocks(uint32_t start_offset, uint32_t count, std::list<Block>& blocks);
    bool getAlternativeBlocks(std::list<Block>& blocks);
    uint32_t getAlternativeBlocksCount();
    Crypto::Hash getBlockIdByHeight(uint32_t height);
    bool getBlockByHash(const Crypto::Hash &h, Block &blk);
    bool getBlockHeight(const Crypto::Hash& blockId, uint32_t& blockHeight);

    template <class archive_t>
    void serialize(archive_t &ar, const unsigned int version);

    bool haveTransaction(const Crypto::Hash &id);
    bool haveTransactionKeyImagesAsSpent(const Transaction &tx);

    uint32_t getCurrentBlockchainHeight(); //TODO rename to getCurrentBlockchainSize
    Crypto::Hash getTailId();
    Crypto::Hash getTailId(uint32_t& height);
    difficulty_type getDifficultyForNextBlock();
    uint64_t getBlockTimestamp(uint32_t height);
    uint64_t getCoinsInCirculation();
    uint64_t getFeePoolBalance() const { return m_feePoolBalance; }
    CdClaimEstimate estimateCdClaim(uint64_t amount, uint32_t creationHeight,
                                    uint32_t currentHeight, uint32_t term) const;

    // W-3: mints the vault-spend surplus back to the source partition as a
    // change UTXO (indexed above the current block height, so popBlock's
    // removeAboveIndex rolls it back with the block).
    void mintVaultChangeUtxo(const VaultUtxoSet::SpendResult& spendResult,
                             VaultPartition partition, AssetType asset,
                             uint32_t height, const Crypto::Hash& txHash);
    uint64_t getCdApyVaultBalance() const {
      return m_vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
    }
    uint64_t getBonusVaultBalance() const { return m_bonusVaultBalance; }
    uint64_t getBonusVaultUtxoBalance() const {
      return m_vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT);
    }
    uint64_t getCurrentEpochAuntPolFees() const { return m_currentEpochAuntPolFees; }
    uint64_t getTotalAuntPolFeesCollected() const { return m_totalAuntPolFeesCollected; }
    uint64_t getTotalCdLocked() const { return m_totalCdLocked; }
    uint64_t getHeatSupply() const { return m_heatSupply; }
    uint64_t getRemintBurnedXfg() const { return m_remintBurnedXfg; }
    uint64_t getRemintedXfg() const { return m_remintedXfg; }
    // XFG the coinbase of the block at `height` must re-mint to the dev fund:
    // every re-mint burn not yet re-minted, at each FCI quarter boundary from v11.
    // Read from the parent state, before the block's transactions apply.
    uint64_t remintDue(uint32_t height, uint8_t blockMajorVersion) const;
    // The coinbase's last output pays exactly `amount` to the dev fund.
    bool coinbasePaysRemint(const Transaction& coinbase, uint64_t amount, uint8_t blockMajorVersion) const;
    // From v11 the miner's outputs are the note split of what they pay, largest
    // first as constructMinerTx builds them, so a miner cannot flood small notes;
    // the re-mint's notes follow (coinbasePaysRemint).
    bool coinbasePaysMinerNoteSplit(const Transaction& coinbase, uint64_t remint) const;
    uint64_t getHearthstoneCents() const;
    uint64_t getHeatOnDeposit() const { return m_heatOnDeposit; }
    uint64_t getDigmSupply() const { return m_digmSupply; }
    uint64_t getHeatCdFeePool() const { return m_heatCdFeePool; }
    const HeatMintEngine& getHeatMintEngine() const { return m_heatMintEngine; }
    const DigmMintEngine& getDigmMintEngine() const { return m_digmMintEngine; }
    const AmmPoolState& getAmmPool() const { return m_ammPool; }
    uint64_t getPoolLockedXfg() const { return m_poolLockedXfg; }
    uint64_t getPoolLockedHeat() const { return m_poolLockedHeat; }

    // Orderbook (v11+) — reads from block finalization state
    uint64_t getOrderbookClearingPrice() const;
    bool isOrderbookInBootstrap() const;
    uint32_t orderbookBootstrapBlocksRemaining() const;

    // Hearth spot price: 30-block P_clear average, fallback to pool ratio
    uint64_t getHearthSpotPrice() const;

    // Epoch pool TWAP: time-weighted average pool ratio (10^18 precision).
    // Returns 0 if no blocks accumulated this epoch.
    uint64_t getPoolTwap() const;

    // The price the next block's HEAT mints are validated at (see
    // hearthOraclePriceBefore). Canonical scale: HEAT atomics per XFG atomic × COIN.
    uint64_t getRollingTwap() const;
    // Lower of the median end-of-block spot over the last 8 blocks and over
    // the last epoch, below `height` (0 below two blocks): the price HEAT mints
    // at, and the rate fee shares are valued at, in block `height`.
    uint64_t hearthOraclePriceBefore(uint32_t height) const;
    uint64_t hearthBuyOraclePriceBefore(uint32_t height) const;
    struct OracleMedians {
      uint64_t shortWindow;
      uint64_t epochWindow;
    };
    OracleMedians oracleMediansBefore(uint32_t height) const;

    struct OrderbookLevel {
      uint64_t price;
      uint64_t depth;
    };
    std::vector<OrderbookLevel> getOrderbookBidCurve(uint32_t maxLevels) const;
    std::vector<OrderbookLevel> getOrderbookAskCurve(uint32_t maxLevels) const;
    uint32_t getOrderbookNumMatches() const;

    struct OrderbookEstimate {
      uint64_t estimatedFill;
      uint64_t hearthFill;
      uint64_t orderbookFill;
      uint64_t worstCasePrice;
      uint32_t levelsConsumed;
    };
    OrderbookEstimate getOrderbookEstimate(uint8_t side, uint64_t amount) const;
    AssetBalance getTransactionInputAssetAmounts(const Transaction& tx, uint32_t height) const;
    AssetType classifyInputAsset(const TransactionInput& in) const;

    // Order ids already settled by earlier transactions of the same block (or
    // block template): an order may be placed or withdrawn once per block.
    struct SettlementScratch {
      struct HashLess {
        bool operator()(const Crypto::Hash& a, const Crypto::Hash& b) const {
          return memcmp(a.data, b.data, sizeof(a.data)) < 0;
        }
      };
      std::set<Crypto::Hash, HashLess> limitDepositIds;
      std::set<Crypto::Hash, HashLess> limitWithdrawIds;
      // Alias names and owner address hashes claimed by earlier transactions
      // of this block (registrations and transfers).
      std::set<std::string> aliasNames;
      std::set<Crypto::Hash, HashLess> aliasAddressHashes;
      // Pool spot price when the block opened (HEAT per XFG × COIN); swaps
      // must keep the price inside HEARTH_MAX_BLOCK_PRICE_MOVE_PCT of it.
      // 0 checks no band.
      uint64_t openingSpot = 0;
      // HEAT this block may still mint (hearthMintCapHeat at block open).
      uint64_t mintCapHeatLeft = UINT64_MAX;
    };
    // v11+ settlement of one transaction against the current chain state: its
    // single settlement tag becomes per-asset sources and sinks (AssetFlows),
    // settleAssetFlows balances them, and the tag's own checks run — curve
    // price, LP shares, order ownership, mint price — covering every condition
    // pushTransaction's settlement relies on. xfgFee is the only amount the
    // transaction adds to the coinbase. Block validation, the mempool and the
    // block template all go through here.
    bool validateSettlement(const Transaction& tx, uint32_t height, SettlementScratch& scratch,
                            AssetFlows& flows, uint64_t& xfgFee, std::string& error) const;
    // v11+: every alias registration, release and transfer in the transaction
    // must apply when the block is applied (against the index and against earlier
    // claims in the block), so a registration's re-mint burn is never kept for an
    // alias it did not get and no tag that cannot apply claims a name or owner.
    bool aliasTagsApply(const std::vector<TransactionExtraField>& fields, uint8_t blockMajorVersion,
                        SettlementScratch& scratch, std::string& error) const;
    // Empty when the tag applies to the current alias index, else why it does not.
    std::string aliasReleaseRejection(const TransactionExtraAliasRelease& release, uint8_t blockMajorVersion) const;
    std::string aliasTransferRejection(const TransactionExtraAliasTransfer& transfer, uint8_t blockMajorVersion) const;
    uint64_t getCdYieldPool() const { return m_cdYieldPool; }
    uint64_t getAuntPolFeeCarryXfg() const { return m_auntPolFeeCarryXfg; }
    uint64_t getAuntPolHearthYield() const { return m_auntPolHearthYield; }
    uint64_t getBootstrapRepaymentVault() const { return m_bootstrapRepaymentVault; }
    bool isBootstrapRepaid() const { return m_bootstrapRepaid; }

    // AuntPoLHearth: the protocol's own Hearth LP position, provisioned
    // from the AuntPoL fee share, compounding inside the reserves.
    // Returns the AuntPoLHearth-owned reserve value in BOTH legs (pro-rata by
    // protocol LP shares) — XFG atomics and HEAT atomics, not converted.
    struct AuntPolHearthValue {
      uint64_t xfg = 0;
      uint64_t heat = 0;
    };
    AuntPolHearthValue getAuntPolHearthValue() const;

    // One coherent read of every public-accounting counter and vault partition
    // from a single tip, taken under the blockchain state lock. Counters and
    // the UTXOs that back them are separate values on purpose: an RPC handler
    // that called the unlocked getters one at a time could read a counter from
    // before a block and its backing from after it.
    //
    // Nothing here is a combined XFG+HEAT total, and no counter is summed with
    // its backing. `xfgRemovedFromCirculation` is the aggregate burn tally; it
    // covers XFG that left circulation, which is not the same set as XFG
    // destroyed or retired from total supply, and the lifecycle fields below
    // are not guaranteed to reconcile with it (the startup burn rescan rebuilds
    // the aggregate and the Eternal Flame share but not the PWR components).
    struct PublicAuditSnapshot {
      uint32_t snapshotHeight = 0;
      Crypto::Hash snapshotBlockHash;

      uint64_t xfgRemovedFromCirculation = 0;
      uint64_t eternalFlameBurnTotal = 0;
      uint64_t pwrCollateralPendingXfg = 0;
      uint64_t pwrXfgPermanentlyRetiredTotal = 0;

      uint64_t auntPolLegacyCounterXfg = 0;
      uint64_t auntPolHearthPendingXfg = 0;
      uint64_t auntPolHearthHeatReserve = 0;
      uint64_t bonusVaultCounterHeat = 0;
      uint64_t vaultGeneralXfg = 0;
      uint64_t vaultGeneralHeat = 0;
      uint64_t vaultLpReserveXfg = 0;
      uint64_t vaultLpReserveHeat = 0;

      uint64_t cdYieldPendingXfg = 0;
      uint64_t cdYieldClaimsCounterHeat = 0;
      uint64_t cdApyPoolVaultHeat = 0;
      uint64_t cdBaseClaimCapHeat = 0;

      uint64_t poolReserveXfg = 0;
      uint64_t poolReserveHeat = 0;
      uint64_t poolTotalLpShares = 0;
      uint64_t protocolLpShares = 0;
      uint64_t protocolLpValueXfg = 0;
      uint64_t protocolLpValueHeat = 0;

      uint64_t pwrHeatCounter = 0;
      uint64_t vaultPwrXfg = 0;
      uint64_t vaultPwrHeat = 0;
    };
    PublicAuditSnapshot getPublicAuditSnapshot();

    uint64_t getAuntPolBalance() const { return m_auntPolBalance; }
    const VaultUtxoSet& getVault() const { return m_vault; }
    uint64_t getPwrBalance() const { return m_pwrBurnedXfgPendingHeat; }
    uint64_t getPwrBurnedXfgPendingHeat() const { return m_pwrBurnedXfgPendingHeat; }
    uint64_t getPermanentlyBurnedXfg() const { return m_bankingIndex.getPermanentlyBurnedXfg(); }
    uint64_t getAuntPolHearthHeatReserve() const { return m_auntPolHearthHeatReserve; }
    uint64_t getAuntPolSwapFeeXfg() const { return m_auntPolSwapFeeXfg; }
    uint64_t getAuntPolHearthPendingXfg() const { return m_auntPolHearthPendingXfg; }
    // Deprecated alias — keep for external consumers until RPC/docs migrated
    uint64_t getAuntPolHearthCounterXFG() const { return getAuntPolHearthPendingXfg(); }
    uint64_t getPwrHeatBalance() const { return m_pwrHeatBalance; }
    // getAuntPolHearthXfgReserve() removed — m_auntPolHearthXfgReserve is dead code (never incremented, only restored from snapshots)
    uint64_t getProtocolLpShares() const { return m_protocolLpShares; }
    bool withdrawAuntPolHearth(uint64_t sharesToBurn);
    uint8_t getBlockMajorVersionForHeight(uint32_t height) const;
    uint8_t blockMajorVersion;
    bool addNewBlock(const Block& bl_, block_verification_context& bvc);
    bool resetAndSetGenesisBlock(const Block& b);
    bool haveBlock(const Crypto::Hash& id);
    size_t getTotalTransactions();
    std::vector<Crypto::Hash> buildSparseChain();
    std::vector<Crypto::Hash> buildSparseChain(const Crypto::Hash& startBlockId);
    uint32_t findBlockchainSupplement(const std::vector<Crypto::Hash>& qblock_ids); // !!!!
    std::vector<Crypto::Hash> findBlockchainSupplement(const std::vector<Crypto::Hash>& remoteBlockIds, size_t maxCount,
      uint32_t& totalBlockCount, uint32_t& startBlockIndex);
    bool handleGetObjects(NOTIFY_REQUEST_GET_OBJECTS_request& arg, NOTIFY_RESPONSE_GET_OBJECTS_request& rsp); //Deprecated. Should be removed with CryptoNoteProtocolHandler.
    bool getRandomOutsByAmount(const COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS_request& req, COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS_response& res);
    bool getRandomCommitmentOutputsForAmount(uint64_t amount, uint64_t count, std::vector<COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry>& result, uint32_t max_height = 0, uint32_t ringTerm = 0);
    bool ringMayHoldDecoy(const CommitmentOutputRef& ref, uint32_t ringTerm, uint32_t currentHeight) const;
    // Bulk lookup of creation block heights for (amount, global_index) pairs.
    // heights is sized to queries.size(); 0 for unknown/invalid.
    bool getOutputHeights(const std::vector<std::pair<uint64_t, uint32_t>>& queries,
                          std::vector<uint32_t>& heights);
    // Lookup output keys at explicit per-amount global indexes. keys is sized
    // to indexes.size(); entries with an invalid index are zeroed.
    bool getOutsByAmountAndIndexes(uint64_t amount, const std::vector<uint64_t>& indexes,
                                   std::vector<Crypto::PublicKey>& keys,
                                   std::vector<uint8_t>* unlocked = nullptr);
    bool getBackwardBlocksSize(size_t from_height, std::vector<size_t>& sz, size_t count);
    bool getTransactionOutputGlobalIndexes(const Crypto::Hash& tx_id, std::vector<uint32_t>& indexs);
    bool get_out_by_msig_gindex(uint64_t amount, uint64_t gindex, MultisignatureOutput& out);
    bool checkTransactionInputs(const Transaction& tx, uint32_t& pmax_used_block_height, Crypto::Hash& max_used_block_id, BlockInfo* tail = 0);
    uint64_t getCurrentCumulativeBlocksizeLimit() const;
    uint64_t blockDifficulty(size_t i);
    bool getBlockContainingTransaction(const Crypto::Hash& txId, Crypto::Hash& blockId, uint32_t& blockHeight);
    bool getAlreadyGeneratedCoins(const Crypto::Hash& hash, uint64_t& generatedCoins);
    bool getBlockSize(const Crypto::Hash& hash, size_t& size);
    bool getMultisigOutputReference(const MultisignatureInput& txInMultisig, std::pair<Crypto::Hash, size_t>& outputReference);
    bool getGeneratedTransactionsNumber(uint32_t height, uint64_t& generatedTransactions);
    bool getOrphanBlockIdsByHeight(uint32_t height, std::vector<Crypto::Hash>& blockHashes);
    bool getBlockIdsByTimestamp(uint64_t timestampBegin, uint64_t timestampEnd, uint32_t blocksNumberLimit, std::vector<Crypto::Hash>& hashes, uint32_t& blocksNumberWithinTimestamps);
    bool getTransactionIdsByPaymentId(const Crypto::Hash& paymentId, std::vector<Crypto::Hash>& transactionHashes);
    bool isBlockInMainChain(const Crypto::Hash& blockId);
    uint64_t fullDepositAmount() const;
    uint64_t depositAmountAtHeight(size_t height) const;
    uint64_t depositInterestAtHeight(size_t height) const;
    uint64_t getBurnedXfgAmount() const { return m_bankingIndex.getBurnedXfgAmount(); }
    uint64_t getTotalBurnedXfg() const { return m_bankingIndex.getTotalBurnedXfg(); }
    uint64_t getBurnedXfgAtHeight(size_t height) const;

    uint64_t coinsEmittedAtHeight(uint64_t height);
    uint64_t difficultyAtHeight(uint64_t height);
    bool isInCheckpointZone(const uint32_t height);

    // Commitment index accessors
    std::optional<CommitmentEntry> getCommitmentByHash(const Crypto::Hash& commitment) const;
    bool hasCommitment(const Crypto::Hash& commitment) const;
    size_t getCommitmentCount() const;
    size_t getHeatCommitmentCount() const;
    size_t getColdCommitmentCount() const;
    Crypto::Hash getCommitmentMerkleRoot() const;
    std::vector<Crypto::Hash> getCommitmentMerkleProof(const Crypto::Hash& commitment) const;
    int64_t getCommitmentLeafIndex(const Crypto::Hash& commitment) const;
    std::vector<Crypto::Hash> getCommitmentLeaves() const;
    CommitmentIndex::Height getCommitmentHighestBlock() const;

    // Release registry (song provenance). Separate tree from commitments:
    // a release leaf binds content hash, signer, height, and metadata.
    Crypto::Hash getReleaseRegistryRoot() const;
    size_t getReleaseRegistryCount() const;
    std::optional<ReleaseRecord> findRelease(const Crypto::Hash& contentHash) const;
    ReleaseProof getReleaseProof(const Crypto::Hash& contentHash) const;

    // Banking fee computation (0.1% on HEAT commitments)
    static uint64_t computeBankingFeesFromTransactions(const std::vector<Transaction>& txs, uint8_t blockMajorVersion);

    // Access CommitmentIndex for epoch boundary checks and fee tracking
    CommitmentIndex& getCommitmentIndex() { return m_commitmentIndex; }
    const CommitmentIndex& getCommitmentIndex() const { return m_commitmentIndex; }

    // Data directory (for broadcaster sign-lock file placement)
    const std::string& getConfigFolder() const { return m_config_folder; }

    template <class visitor_t>
    bool scanOutputKeysForIndexes(const KeyInput &tx_in_to_key, visitor_t &vis, uint32_t *pmax_related_block_height = NULL);

    bool addMessageQueue(MessageQueue<BlockchainMessage>& messageQueue);
    bool removeMessageQueue(MessageQueue<BlockchainMessage>& messageQueue);

    template<class t_ids_container, class t_blocks_container, class t_missed_container>
    bool getBlocks(const t_ids_container& block_ids, t_blocks_container& blocks, t_missed_container& missed_bs) {
      std::lock_guard<std::recursive_mutex> lk(m_blockchain_lock);

      for (const auto& bl_id : block_ids) {
        uint32_t height = 0;
        if (!m_blockIndex.getBlockHeight(bl_id, height)) {
          missed_bs.push_back(bl_id);
        } else {
          if (!(height < m_blocks.size())) { logger(Logging::ERROR, Logging::BRIGHT_RED) << "Internal error: bl_id=" << Common::podToHex(bl_id)
            << " have index record with offset=" << height << ", bigger then m_blocks.size()=" << m_blocks.size(); return false; }
            blocks.push_back(m_blocks[height].bl);
        }
      }

      return true;
    }

    template<class t_ids_container, class t_tx_container, class t_missed_container>
    void getBlockchainTransactions(const t_ids_container& txs_ids, t_tx_container& txs, t_missed_container& missed_txs) {
      std::lock_guard<decltype(m_blockchain_lock)> bcLock(m_blockchain_lock);

      for (const auto& tx_id : txs_ids) {
        auto it = m_indexManager.transactionMap().find(tx_id);
        if (it == m_indexManager.transactionMap().end()) {
          missed_txs.push_back(tx_id);
        } else {
          txs.push_back(transactionByIndex(it->second).tx);
        }
      }
    }

    template<class t_ids_container, class t_tx_container, class t_missed_container>
    void getTransactions(const t_ids_container& txs_ids, t_tx_container& txs, t_missed_container& missed_txs, bool checkTxPool = false) {
      if (checkTxPool){
        std::lock_guard<decltype(m_tx_pool)> txLock(m_tx_pool);

        getBlockchainTransactions(txs_ids, txs, missed_txs);

        auto poolTxIds = std::move(missed_txs);
        missed_txs.clear();
        m_tx_pool.getTransactions(poolTxIds, txs, missed_txs);

      } else {
        getBlockchainTransactions(txs_ids, txs, missed_txs);
      }
    }

    //debug functions
    void print_blockchain(uint64_t start_index, uint64_t end_index);
    void print_blockchain_index();
    void print_blockchain_outs(const std::string& file);

    // TxIndex, MultisignatureOutputUsage, CommitmentOutputRef,
    // UnifiedOutputRef and container type aliases are now in IndexManager.h.

    bool rollbackBlockchainTo(uint32_t height);
    bool have_tx_keyimg_as_spent(const Crypto::KeyImage &key_im);

    uint64_t getCommitmentConsensusPercentage() const;

    // @ Alias system
    bool aliasExists(const std::string& alias) const;
    std::optional<AliasEntry> getAliasByName(const std::string& alias) const;
    std::optional<AliasEntry> getAliasByAddress(const std::string& address) const;
    std::vector<AliasEntry> getAllAliases() const;

    // Release (void/delete) an alias — caller must have verified ownership first
    bool removeAlias(const std::string& alias);

    // Transfer alias ownership to a new address and its hash
    bool replaceAliasOwnership(const std::string& alias,
                               const Crypto::Hash& newAddressHash,
                               const std::string& newOwnerAddress);

    void updateCurrentMerkleRoot(const Crypto::Hash& root);
    uint64_t getConsensusPercentageForCurrentRoot() const;

  private:

    struct TransactionEntry {
      Transaction tx;
      std::vector<uint32_t> m_global_output_indexes;

      void serialize(ISerializer& s) {
        s(tx, "tx");
        s(m_global_output_indexes, "indexes");
      }
    };

    struct BlockEntry {
      Block bl;
      uint32_t height;
      uint64_t block_cumulative_size;
      difficulty_type cumulative_difficulty;
      uint64_t already_generated_coins;
      std::vector<TransactionEntry> transactions;

      void serialize(ISerializer& s) {
        s(bl, "block");
        s(height, "height");
        s(block_cumulative_size, "block_cumulative_size");
        s(cumulative_difficulty, "cumulative_difficulty");
        s(already_generated_coins, "already_generated_coins");
        s(transactions, "transactions");
      }
    };

    // BlockEntry uses TransactionEntry. TxIndex, MultisignatureOutput-
    // Usage, CommitmentOutputRef, UnifiedOutputRef, and all container typedefs
    // (key_images_container, outputs_container, MultisignatureOutputsContainer,
    // CommitmentOutputsContainer, TransactionMap) are now in IndexManager.h.

    const Currency& m_currency;
    tx_memory_pool& m_tx_pool;
    mutable std::recursive_mutex m_blockchain_lock; // TODO: add here reader/writer lock
    Crypto::cn_context m_cn_context;
    Tools::ObserverManager<IBlockchainStorageObserver> m_observerManager;

    typedef parallel_flat_hash_map<Crypto::Hash, BlockEntry> blocks_ext_by_hash;

    size_t m_current_block_cumul_sz_limit;
    blocks_ext_by_hash m_alternative_chains; // Crypto::Hash -> block_extended_info

    std::string m_config_folder;
    Checkpoints m_checkpoints;
    std::atomic<bool> m_is_in_checkpoint_zone;

    typedef SwappedVector<BlockEntry> Blocks;
    typedef parallel_flat_hash_map<Crypto::Hash, uint32_t> BlockMap;
    typedef BasicUpgradeDetector<Blocks> UpgradeDetector;

    // Stores epoch-level state before processing for popBlock reversal
    struct EpochStateSnapshot {
      uint64_t heatSupply;
      uint64_t heatOnDeposit;
      uint64_t heatCdFeePool;
      uint64_t cdYieldPool;
      uint64_t cdReserve;
      uint64_t auntPolBalance;
      uint64_t auntPolHearthHeatReserve;
      uint64_t auntPolHearthXfgReserve;
      uint64_t auntPolHearthReserve;
      uint64_t protocolLpShares;
      uint64_t auntPolHearthYield;
      uint64_t bootstrapRepaymentVault;
      uint64_t pwrBurnedXfgPendingHeat;
      uint64_t twapAccumulatorLo;
      uint64_t twapAccumulatorHi;
      uint64_t twapBlockCount;
      uint64_t ammReserveXfg;
      uint64_t ammReserveHeat;
      uint64_t ammTotalLpShares;
      uint64_t vaultUtxoCount;
      uint64_t vaultSpentCount;
      uint64_t auntPolSwapFeeXfg;
      uint64_t auntPolHearthPendingXfg;
      uint64_t pwrHeatBalance;
      uint64_t feePoolBalance;
      uint64_t cdHearthFeeAccumulator;
      uint64_t cdFeeHeatFromXfg = 0;
      bool bootstrapRepaid;
      uint64_t bonusVaultBalance;
      uint64_t bonusVaultPendingXfg;
      uint64_t epochAuntPolFees = 0;
      uint64_t totalAuntPolFeesCollected = 0;
      uint64_t auntPolFeeCarryXfg = 0;

      void serialize(ISerializer& s) {
        s(heatSupply, "heat_supply"); s(heatOnDeposit, "heat_on_deposit");
        s(cdFeeHeatFromXfg, "cd_fee_heat_from_xfg");
        s(heatCdFeePool, "heat_cd_fee_pool"); s(cdYieldPool, "cd_yield_pool");
        s(cdReserve, "cd_reserve"); s(auntPolBalance, "auntpol_balance");
        s(auntPolHearthHeatReserve, "auntpol_hearth_heat_reserve");
        s(auntPolHearthXfgReserve, "auntpol_hearth_xfg_reserve");
        s(auntPolHearthReserve, "auntpol_hearth_reserve");
        s(protocolLpShares, "protocol_lp_shares");
        s(auntPolHearthYield, "auntpol_hearth_yield");
        s(bootstrapRepaymentVault, "bootstrap_repayment_vault");
        s(pwrBurnedXfgPendingHeat, "pwr_burned_xfg_pending_heat");
        s(twapAccumulatorLo, "twap_accumulator_lo");
        s(twapAccumulatorHi, "twap_accumulator_hi");
        s(twapBlockCount, "twap_block_count");
        s(ammReserveXfg, "amm_reserve_xfg"); s(ammReserveHeat, "amm_reserve_heat");
        s(ammTotalLpShares, "amm_total_lp_shares");
        s(vaultUtxoCount, "vault_utxo_count"); s(vaultSpentCount, "vault_spent_count");
        s(auntPolSwapFeeXfg, "auntpol_swap_fee_xfg");
        s(auntPolHearthPendingXfg, "auntpol_hearth_pending_xfg");
        s(pwrHeatBalance, "pwr_heat_balance");
        s(feePoolBalance, "fee_pool_balance");
        s(cdHearthFeeAccumulator, "cd_hearth_fee_accumulator");
        s(bootstrapRepaid, "bootstrap_repaid");
        s(bonusVaultBalance, "bonus_vault_balance");
        s(bonusVaultPendingXfg, "bonus_vault_pending_xfg");
        s(epochAuntPolFees, "current_epoch_auntpol_fees");
        s(totalAuntPolFeesCollected, "total_auntpol_fees_collected");
        s(auntPolFeeCarryXfg, "auntpol_fee_carry_xfg");
      }
    };

    friend class BlockCacheSerializer;
    friend class BlockchainIndicesSerializer;
    struct LimitDepositInfo;
    friend void serialize(LimitDepositInfo& value, ISerializer& s);

    Blocks m_blocks;
    CryptoNote::BlockIndex m_blockIndex;
    CryptoNote::BankingIndex m_bankingIndex;
    CryptoNote::CommitmentIndex m_commitmentIndex;
    CryptoNote::ReleaseRegistry m_releaseRegistry;
    CryptoNote::AliasIndex m_aliasIndex;

    // HEAT stablecoin state
    uint64_t m_heatSupply = 0;
    // Part of cdHearthFeeAccumulator valued from XFG fees (HEAT→XFG swaps and
    // backstop buys). Only this part is new HEAT when the epoch mints the
    // accumulator; the rest was HEAT taken from reserves or escrow.
    uint64_t m_cdFeeHeatFromXfg = 0;
    // XFG destroyed by TransactionExtraRemintBurn from v11: its own counter,
    // apart from HEAT, the PWR and the Eternal Flame (never re-emitted to
    // miners). Re-minted to the dev fund once a quarter in one coinbase output,
    // so no burning transaction pays the dev wallet.
    uint64_t m_remintBurnedXfg = 0;
    // Re-mint burns paid to the dev fund so far, and the amount each
    // quarter-boundary block re-minted (for popBlock).
    uint64_t m_remintedXfg = 0;
    std::map<uint32_t, uint64_t> m_remintByHeight;
    // HEAT in CDs still earning: added at creation, dropped at the boundary
    // closing the CD's last credited epoch. The v11+ epoch-rate denominator.
    uint64_t m_heatOnDeposit = 0;
    // Last credited epoch ((creationHeight + term) / D) → CD HEAT ending there.
    // Creation-side only; boundaries read it and never edit it.
    std::map<uint64_t, uint64_t> m_cdExpiryByEpoch;
    // CD HEAT created in the block being pushed (reset by its miner tx). Those
    // CDs start in the next epoch, so a boundary block excludes them.
    uint64_t m_blockCdCreatedHeat = 0;
    CryptoNote::HeatMintEngine m_heatMintEngine;

    // DIGM stablecoin state (on-chain commitments)
    uint64_t m_digmSupply = 0;
    CryptoNote::DigmMintEngine m_digmMintEngine;

    // Hearth AMM state
    CryptoNote::AmmPoolState m_ammPool;
    // LP shares of the genesis seed, held by the seed provider. The seed used
    // to have none, so the first LP deposit — by anyone — owned the whole pool.
    uint64_t m_seedLpShares = 0;
    uint64_t m_poolLockedXfg = 0;    // sum of DEPOSIT_TERM_POOL_XFG outputs
    uint64_t m_poolLockedHeat = 0;   // sum of DEPOSIT_TERM_POOL_HEAT outputs
    uint128_t m_twapAccumulator = 0;
    uint64_t m_twapBlockCount = 0;

    // End-of-block Hearth spot price of each v11 block, (height, price), most
    // recent last — kept for MAX_ROLLBACK_HISTORY blocks beyond the epoch
    // oracle window and saved with the block cache. hearthOraclePriceBefore(h) reads
    // the entries below h, so validation, settlement, a reorg and a restart all
    // see the same price. The old window dropped its oldest entry on each
    // push and restored none on a pop, and was never saved: after a reorg or a
    // restart a node priced mints differently from its peers.
    std::deque<std::pair<uint32_t, uint64_t>> m_blockSpotHistory;

    // CD yield state
    uint64_t m_cdYieldPool = 0;
    uint64_t m_cdReserve = 0;
    uint64_t m_heatCdFeePool = 0;
    uint64_t m_protocolLpShares = 0;
    uint64_t m_auntPolHearthYield = 0;
    bool     m_bootstrapRepaid = false;
    uint64_t m_bootstrapHeatOwed = 0;
    uint64_t m_bonusVaultPendingXfg = 0;  // XFG awaiting conversion (no pool rate at epoch)
    uint64_t m_auntPolFeeCarryXfg = 0;    // 0x1D fee XFG not yet spent on HEAT at an epoch close (v11+)
    uint64_t m_bootstrapXfgOwed = 0;
    uint64_t m_bootstrapRepaymentVault = 0;
    uint64_t m_pwrBurnedXfgPendingHeat = 0; // PWR-owned XFG already burned, pending HEAT conversion
    IndexManager m_indexManager;
    // LP share tracking: maps global commitment output index → LP shares held
    parallel_flat_hash_map<uint64_t, uint64_t> m_lpCommitmentShares;
    struct HashLess { bool operator()(const Crypto::Hash& a, const Crypto::Hash& b) const { return memcmp(a.data, b.data, sizeof(a.data)) < 0; } };
    std::map<Crypto::Hash, uint64_t, HashLess> m_lpCommitTxGidx;

    // Vault UTXO spending: maps tx hash → spent vault UTXO indices (for popBlock reversal)
    // Vault UTXOs spent by a tx, keyed by tx hash, per partition. Restored on
    // popBlock. cdPool = CD_APY_POOL, bonusVault = BONUS_VAULT (v11+).
    struct VaultSpendRecord {
      std::vector<uint64_t> cdPoolIndices;
      std::vector<uint64_t> bonusVaultIndices;

      void serialize(ISerializer& s) {
        s(cdPoolIndices, "cd_pool_indices");
        s(bonusVaultIndices, "bonus_vault_indices");
      }
    };
    std::map<Crypto::Hash, VaultSpendRecord, HashLess> m_vaultSpentByTx;

    // Mint-premium HEAT credited to the AuntPoLHearth reserve (AuntPoLHearth HEAT leg) per
    // mint transaction, keyed by tx hash. Recorded at connect so popTransaction
    // can debit exactly what was credited: recomputing hearthOraclePriceBefore(height) during
    // a pop is not safe — the block's TWAP contribution is already gone.
    std::map<Crypto::Hash, uint64_t, HashLess> m_mintPremiumHeatByTx;

    // Limit order deposit tracking: orderId → (side, amount, addressHash) for withdrawal
    // Persists after order expires from mempool so user can reclaim pending deposit
    struct LimitDepositInfo {
      uint8_t  side;      // 0 = BUY_XFG, 1 = SELL_XFG
      uint64_t amount;    // remaining deposit: XFG for sells, HEAT for buys
      uint64_t targetPrice;
      uint32_t expiration;
      Crypto::Hash addressHash; // cn_fast_hash(spendKey||viewKey) — privacy-preserving
      uint64_t proceedsXfg = 0;  // XFG earned from fills (claimable on withdraw)
      uint64_t proceedsHeat = 0; // HEAT earned from fills (claimable on withdraw)
      uint64_t depositedAmount = 0; // original deposit amount (immutable; pop reversal)
      uint64_t withdrawnAmount = 0; // escrow amount returned by the withdraw (exact pop reversal)
      uint32_t createdHeight = 0;   // block height of the deposit (auction time priority)
      uint32_t withdrawnHeight = 0; // block that withdrew it; pruned once past the rollback window
      bool withdrawn = false;
      bool expired = false; // auto-returned on expiry (remaining claimable)
    };
    std::map<Crypto::Hash, LimitDepositInfo, HashLess> m_limitDeposits;
    // Derived from m_limitDeposits by indexLimitOrder, never saved: the orders
    // each block's expiry, auction and backstop passes walk (neither withdrawn
    // nor expired), and the withdrawn ones the prune pass walks. Expired orders
    // nobody withdraws stay claimable in m_limitDeposits and cost no block work.
    std::set<Crypto::Hash, HashLess> m_restingLimitOrders;
    std::set<Crypto::Hash, HashLess> m_withdrawnLimitOrders;
    void indexLimitOrder(const Crypto::Hash& orderId);
    void rebuildLimitOrderIndex();
    void reverseOrderFillsFor(uint32_t poppedHeight);

    // Rollback-history depth for per-block fill/epoch/orderbook records.
    // Testnet has no checkpoints, so reorg depth is unbounded there; keep the
    // window generous and rely on the loud eviction log in popBlock.
    static constexpr size_t MAX_ROLLBACK_HISTORY = 1000;
    static constexpr size_t BLOCK_SPOT_HISTORY_DEPTH =
        MAX_ROLLBACK_HISTORY + CryptoNote::parameters::EPOCH_DURATION_BLOCKS;
    void recordBlockSpot(uint32_t height, uint64_t spot);
    void dropBlockSpot(uint32_t height);

    // Per-block OOB fill records for popBlock reversal.
    struct OrderFillRecord {
      Crypto::Hash orderId;
      uint8_t side;
      uint64_t xfg;      // SELL: XFG filled; BUY: grossXfg pool paid out
      uint64_t heat;     // SELL: grossHeat pool paid; BUY: heatCost user paid
      uint64_t feeHeat;  // HEAT-denominated fee credited to accumulator
      uint64_t netXfg = 0; // BUY only: net XFG credited to proceeds
      bool newlyExpired = false;
      bool isAuction = false;  // call-auction fill (no pool/accumulator involvement)
      // Set ONLY by the pool-as-maker path. This must be an explicit flag, not
      // a check of orderId.data[0] == 0xF0: orderId is attacker-supplied in
      // TransactionExtraLimitDeposit, so the prefix is forgeable and would let
      // a user order be mis-dispatched to the pool reversal branch.
      bool isPoolFill = false;
      bool isTaker = false;    // auction: this fill is on the fee-paying side
      uint64_t rebateHeat = 0; // auction maker fills: rebate credited to proceedsHeat
      uint64_t priceHeat = 0;  // auction: fill's price value (fillXfg × p*/COIN)

      void serialize(ISerializer& s) {
        s(orderId, "order_id");
        s(side, "side");
        s(xfg, "xfg");
        s(heat, "heat");
        s(feeHeat, "fee_heat");
        s(netXfg, "net_xfg");
        s(newlyExpired, "newly_expired");
        s(isAuction, "is_auction");
        s(isPoolFill, "is_pool_fill");
        s(isTaker, "is_taker");
        s(rebateHeat, "rebate_heat");
        s(priceHeat, "price_heat");
      }
    };
    std::deque<std::pair<uint32_t, std::vector<OrderFillRecord>>> m_blockOrderFills;
    // Per-block alias register/release/transfer undo journal for popBlock
    // reversal (see AliasIndex.h's AliasUndoOp / applyAliasUndo).
    std::deque<std::pair<uint32_t, std::vector<AliasUndoOp>>> m_aliasUndoLog;
    // Per-block LP-removal reserve deltas (recorded at settle for exact
    // popBlock reversal). Recomputing from post-burn state is not the inverse
    // of the forward path: once lpSharesBurned exceeds the post-burn supply
    // the ratio exceeds 1 and the reserves inflate instead of being restored.
    std::deque<std::pair<uint32_t, std::vector<std::pair<uint64_t, uint64_t>>>> m_blockLpRemoveAmounts;

  public:
    const std::map<Crypto::Hash, LimitDepositInfo, HashLess>& getLimitDeposits() const { return m_limitDeposits; }
    // A copy taken under the blockchain lock, for readers on other threads (RPC,
    // in-process wallets) while blocks are being added.
    // Visits orders in id order under the chain lock until the visitor returns false.
    void visitLimitDeposits(const std::function<bool(const Crypto::Hash&, const LimitDepositInfo&)>& visitor) {
      std::lock_guard<decltype(m_blockchain_lock)> lock(m_blockchain_lock);
      for (const auto& order : m_limitDeposits) {
        if (!visitor(order.first, order.second)) {
          return;
        }
      }
    }
  private:
    // Track auto-returned deposits for block rollback

    // Fee pool: accumulates swap fees, distributed as interest to CD holders.
    uint64_t m_feePoolBalance = 0;        // total XFG available for CD interest payouts (69% of swap fees)
    uint64_t m_currentEpochAuntPolFees = 0;  // fees accumulated in current epoch (reset each epoch boundary)
    uint64_t m_totalCdLocked = 0;         // total XFG locked in CDs (for epoch rate calculation)

    // Per-block swap-fee contribution tracking — used by popBlock to undo epoch accumulator.
    std::deque<uint64_t> m_blockAuntPolFeeContributions;
    std::deque<std::pair<uint64_t, uint64_t>> m_blockEpochDistributions;  // <auntPolHearthShare, rolloverShare>
    // Per-block TWAP contribution tracking — used by popBlock to undo non-boundary block TWAP accumulation.
    std::deque<uint128_t> m_blockTwapContributions;
    // Epoch state snapshots for popBlock reversal
    std::deque<std::pair<uint32_t, EpochStateSnapshot>> m_epochSnapshots;

    std::deque<std::pair<uint32_t, FuegoCostIndex::Snapshot>> m_fciEpochSnapshots;
    FuegoCostIndex m_fuegoCostIndex;

    // Orderbook state snapshot for popBlock reversal (v11+)
    struct OrderbookRollbackSnapshot {
      std::vector<Order> orders;
      std::vector<Order> poolOrders;
      uint64_t lastClearingPrice = 0;
      bool isInBootstrap = true;
      uint32_t bootstrapBlocksRemaining = 0;
      uint32_t lastNumMatches = 0;
      uint64_t poolBandFilledLastBlock = 0;
      // PoolOrderOrchestrator::m_priceHistory drives computeSpreadBps, which
      // prices pool orders that move real reserves. Without this the deque
      // survives popBlock and reorged nodes compute a different spread for the
      // same height.
      std::deque<uint64_t> priceHistory;
      // Withdrawn deposits this block pruned; a pop puts them back.
      std::vector<std::pair<Crypto::Hash, LimitDepositInfo>> prunedDeposits;

      void serialize(ISerializer& s) {
        s(orders, "orders");
        s(poolOrders, "pool_orders");
        s(lastClearingPrice, "last_clearing_price");
        s(isInBootstrap, "is_in_bootstrap");
        s(bootstrapBlocksRemaining, "bootstrap_blocks_remaining");
        s(lastNumMatches, "last_num_matches");
        s(poolBandFilledLastBlock, "pool_band_filled_last_block");
        std::vector<uint64_t> history(priceHistory.begin(), priceHistory.end());
        s(history, "price_history");
        if (s.type() == ISerializer::INPUT) priceHistory.assign(history.begin(), history.end());
        s(prunedDeposits, "pruned_deposits");
      }
    };
    // Auction and depth-band state that every later block's fills depend on,
    // plus the per-block records popBlock needs to reverse them.
    void serializeOrderbookState(ISerializer& s);
    void restoreOrderbookSnapshotFor(uint32_t poppedHeight);
    bool auctionFillsSettle(const AuctionResult& auction) const;
    std::vector<std::pair<Crypto::Hash, LimitDepositInfo>> pruneSettledLimitDeposits(uint32_t height);
    std::deque<std::pair<uint32_t, OrderbookRollbackSnapshot>> m_orderbookSnapshots;

    // Cumulative fee pool accounting (lifetime totals, never reset)
    uint64_t m_totalAuntPolFeesCollected = 0;    // all swap fees ever entering the pool
    uint64_t m_totalCdInterestPaid = 0;       // total interest paid out to CD holders
    uint64_t m_totalAuntPolAccrued = 0;
    uint64_t m_totalRolloverAccrued = 0;       // deprecated, kept for serialization compat
    uint64_t m_auntPolBalance = 0;
    uint64_t m_auntPolHearthHeatReserve = 0;          // HEAT minted from swap fee share (CD yield floor backstop)
    uint64_t m_auntPolHearthXfgReserve = 0;           // DEPRECATED: dead code, kept for serialization compat only
    uint64_t m_auntPolHearthReserve = 0;            // XFG reserved for Hearth LP provision
    uint64_t m_auntPolSwapFeeXfg = 0;          // Swap fee XFG pending burn (counted, not yet burned)
    uint64_t m_auntPolHearthPendingXfg = 0;          // AuntPoLHearth XFG leg: mint premium + AuntPoL fee share + XFG donations
    uint64_t m_pwrHeatBalance = 0;              // PWR counter HEAT (off-chain protocol collateral, never UTXOs)
    uint64_t m_bonusVaultBalance = 0;       // 11% bonus vault (funds the lean-epoch yield floor)
    // Autonomous AuntPoL Vault
    VaultUtxoSet m_vault;
    uint64_t m_vaultUtxoCounter = 0;
    // HEAT stablecoin state
    UpgradeDetector m_upgradeDetectorV2;
    UpgradeDetector m_upgradeDetectorV3;
    UpgradeDetector m_upgradeDetectorV4;
    UpgradeDetector m_upgradeDetectorV5;
    UpgradeDetector m_upgradeDetectorV6;
    UpgradeDetector m_upgradeDetectorV7;
    UpgradeDetector m_upgradeDetectorV8;
    UpgradeDetector m_upgradeDetectorV9;
    UpgradeDetector m_upgradeDetectorV10;
    UpgradeDetector m_upgradeDetectorV11;
    UpgradeDetector m_upgradeDetectorV12;


    bool m_blockchainIndexesEnabled;
    bool m_blockchainAutosaveEnabled;
    PaymentIdIndex m_paymentIdIndex;
    TimestampBlocksIndex m_timestampIndex;
    GeneratedTransactionsIndex m_generatedTransactionsIndex;
    OrphanBlocksIndex m_orthanBlocksIndex;

    // Phase 3: async background rebuild thread


    IntrusiveLinkedList<MessageQueue<BlockchainMessage>> m_messageQueueList;

    Logging::LoggerRef logger;


    bool switch_to_alternative_blockchain(std::list<blocks_ext_by_hash::iterator> &alt_chain, bool discard_disconnected_chain);
    static std::vector<Crypto::Hash> alternativeChainIds(const std::list<blocks_ext_by_hash::iterator>& altChain);
    std::list<blocks_ext_by_hash::iterator> findAlternativeChainEntries(const std::vector<Crypto::Hash>& ids);
    bool handle_alternative_block(const Block &b, const Crypto::Hash &id, block_verification_context &bvc, bool sendNewAlternativeBlockMessage = true);
    // Lets the core tests exercise prevalidate_miner_transaction, which guards the
    // coinbase against settlement tags. It was previously untested, which is how
    // the coinbase blacklist drifted out of sync with isHeatwaveTag and admitted
    // the retired legacy AMM LP tags.
    friend class VaultCoreTestAccess;
    difficulty_type get_next_difficulty_for_alternative_chain(const std::list<blocks_ext_by_hash::iterator> &alt_chain, BlockEntry &bei);
    void pushToBankingIndex(const BlockEntry &block, uint64_t interest);
    bool prevalidate_miner_transaction(const Block &b, uint32_t height);
    bool validate_miner_transaction(const Block &b, uint32_t height, size_t cumulativeBlockSize, uint64_t alreadyGeneratedCoins, uint64_t fee, uint64_t &reward, int64_t &emissionChange, const std::vector<Transaction>& blockTransactions = {}, uint64_t remint = 0);
    void recordRemint(uint32_t height, uint64_t amount);
    void unrecordRemint(uint32_t height);
    bool rollback_blockchain_switching(std::list<Block> &original_chain, size_t rollback_height);
    bool get_last_n_blocks_sizes(std::vector<size_t> &sz, size_t count);
    bool add_out_to_get_random_outs(std::vector<std::pair<TxIndex, uint16_t>> &amount_outs, COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS_outs_for_amount &result_outs, uint64_t amount, size_t i);
    bool is_tx_spendtime_unlocked(uint64_t unlock_time);
    size_t find_end_of_allowed_index(const std::vector<std::pair<TxIndex, uint16_t>> &amount_outs);
    bool check_block_timestamp_main(const Block &b);
    bool check_block_timestamp(std::vector<uint64_t> timestamps, const Block &b);
    uint64_t get_adjusted_time();
    bool complete_timestamps_vector(uint8_t blockMajorVersion, uint64_t start_height, std::vector<uint64_t>& timestamps);
    bool checkBlockVersion(const Block& b, const Crypto::Hash& blockHash);
    bool checkParentBlockSize(const Block& b, const Crypto::Hash& blockHash);
    bool checkCumulativeBlockSize(const Crypto::Hash& blockId, size_t cumulativeBlockSize, uint64_t height);
    std::vector<Crypto::Hash> doBuildSparseChain(const Crypto::Hash& startBlockId) const;
    bool getBlockCumulativeSize(const Block& block, size_t& cumulativeSize);
    bool update_next_comulative_size_limit();
    bool check_tx_input(const KeyInput& txin, const Crypto::Hash& tx_prefix_hash, const std::vector<Crypto::Signature>& sig, uint32_t* pmax_related_block_height = NULL);
    bool checkTransactionInputs(const Transaction& tx, const Crypto::Hash& tx_prefix_hash, uint32_t* pmax_used_block_height = NULL, uint8_t blockMajorVersion = 0);
    bool checkTransactionInputs(const Transaction& tx, uint32_t* pmax_used_block_height = NULL, uint8_t blockMajorVersion = 0);
    // `blockMajorVersion` must be the version of the block being validated (0 =
    // derive from `height` for the mempool and block-template paths).
    //
    // This used to gate on `height >= upgradeHeight(V11)` while consensus authority
    // is getBlockMajorVersionForHeight, which uses `height >`. At exactly
    // UPGRADE_HEIGHT_V11 the two disagree, so v11 output rules -- the commitment-term
    // whitelist, the CD-activation gate, the fee-pool deposit gate -- were applied to
    // a block that checkBlockVersion still versions as v10 and that settlement
    // (which keys off block.bl.majorVersion) treats as v10. That is the same
    // validation-vs-settlement divergence the CD-interest off-by-one caused, one
    // function over on the same block loop.
    bool check_tx_outputs(const Transaction& tx, uint32_t height, uint8_t blockMajorVersion = 0,
                          std::optional<bool>* keysArePrimeOrder = nullptr) const;
    const TransactionEntry& transactionByIndex(TxIndex index);
    bool pushBlock(const Block &blockData, const Crypto::Hash &id, block_verification_context &bvc, uint32_t height);
     bool pushBlock(const Block &blockData, const std::vector<Transaction> &transactions, const Crypto::Hash &id, block_verification_context &bvc, uint32_t height);

    bool pushBlock(BlockEntry &block);
    void popBlock(const Crypto::Hash &blockHash);
    void processOrderbookForBlock(Block& block, const std::vector<Transaction>& transactions, uint32_t height);
    void rebuildOrderbookFromUtxoSet(uint32_t height);
    bool pushTransaction(BlockEntry &block, const Crypto::Hash &transactionHash, TxIndex transactionIndex);
    uint64_t auntPolFeesInBlock(const BlockEntry& block) const;
    void trimFeeContributionHistory();
    void recordEpochSnapshot(uint32_t height);
    bool buyHeatWithAuntPolFees(uint64_t epochFees, uint64_t oraclePrice, uint32_t height,
                                const Crypto::Hash& blockHash, uint8_t majorVersion, uint64_t& cdHeatBought);
    bool processBlockEpochWork(const Block& block, uint32_t height, const Crypto::Hash& blockHash, uint64_t auntPolFees);
    void processFciBlock(const Block& block, uint32_t height, uint32_t epochBlocks);
    void rebuildFciState(uint32_t blockCount);
    void rollbackFciBlock(uint32_t poppedHeight);
    static bool countsFciVote(const Block& block);
    void seedHearthPool();
    void resetOrderbookState();
    uint32_t callAuctionStartHeight() const;
    void accumulateTwap(const Block& block, uint32_t height);
    void popTransaction(const Transaction &transaction, const Crypto::Hash &transactionHash,
                        uint32_t height, uint8_t majorVersion);
    void popTransactions(const BlockEntry &block, const Crypto::Hash &minerTransactionHash);
    bool validateInput(const MultisignatureInput &input, const Crypto::Hash &transactionHash, const Crypto::Hash &transactionPrefixHash, const std::vector<Crypto::Signature> &transactionSignatures);
    bool validateSwapEscrowInput(const TransactionInputSwapEscrow &input, const Crypto::Hash &transactionHash, const Crypto::Hash &transactionPrefixHash, const std::vector<Crypto::Signature> &transactionSignatures);
    bool validateSwapNoteRefundInput(const TransactionInputSwapNoteRefund &input, const Crypto::Hash &transactionPrefixHash, const std::vector<Crypto::Signature> &transactionSignatures, uint32_t *pmaxRelatedBlockHeight, uint8_t blockMajorVersion);
    // `blockMajorVersion` selects the rule set. Pass the version of the block being
    // validated; pass 0 (the default) only from paths with no block in hand -- the
    // mempool and the block template -- where the version is derived from the
    // current height instead. Deriving from height inside a block's own validation
    // was off by one: currentHeight is m_blocks.size(), which IS the height of the
    // block being validated, so a +1 there applied the next height's rules to this
    // block.
    bool checkCommitmentSpendInput(const TransactionInputCommitmentSpend& txin, const Crypto::Hash& tx_prefix_hash, const std::vector<Crypto::Signature>& sig, uint32_t* pmax_related_block_height = nullptr, uint8_t blockMajorVersion = 0);
    bool checkCommitmentTransferInput(const TransactionInputCommitmentTransfer& txin, const Crypto::Hash& tx_prefix_hash, const std::vector<Crypto::Signature>& sig, uint32_t* pmax_related_block_height = nullptr, uint8_t blockMajorVersion = 0);
    bool isUnspendableAfterHeatwave(const CommitmentOutputRef& ref) const;
    // From v11 a ring has at least min(ring minimum, usable outputs of its amount and asset)
    // distinct members, counting the outputs usable RING_COUNT_LAG_BLOCKS before the block.
    bool ringsMeetMinimum(const Transaction& tx, uint8_t blockMajorVersion);
    std::vector<UsableRingOutput> usableRingOutputsOf(const TransactionPrefix& tx, uint32_t height,
                                                      uint8_t blockMajorVersion) const;
    // From v11 no ring index may carry more spent key images than it has
    // outputs a ring can spend. `pending` counts spends of the same candidate
    // block that are not pushed yet (the block template).
    bool checkLegacySpendCap(const Transaction& tx, const SpendTally& pending, uint8_t blockMajorVersion);
    uint64_t ringSpendableOutputs(const SpendIndex& index) const;
    bool commitmentSpendIndex(uint64_t amount, const std::vector<uint32_t>& outputIndexes, SpendIndex& index) const;
    enum class RingSpendability { Never, Live, RetiredAtHeatwave };
    static RingSpendability ringSpendabilityOf(uint32_t term, uint8_t creatingBlockVersion, bool minedByCoinbase);
    void addCreatedCommitment(RingSpendability spendability, AssetType asset, uint64_t amount);
    void removeCreatedCommitment(RingSpendability spendability, AssetType asset, uint64_t amount);
    LegacySpendCap m_legacySpendCap;
    UsableRingOutputs m_usableRingOutputs;
    static bool isTimeLockedRingMember(const CommitmentOutputRef& ref, uint8_t blockMajorVersion);
    bool removeLastBlock();
    bool checkCheckpoints(uint32_t &lastValidCheckpointHeight);
    bool checkUpgradeHeight(const UpgradeDetector& upgradeDetector);
    uint32_t firstBlockWithWrongMajorVersion();

    bool storeBlockchainIndices();
    bool loadBlockchainIndices();

    bool loadTransactions(const Block& block, std::vector<Transaction>& transactions, uint32_t height);
    void saveTransactions(const std::vector<Transaction>& transactions, uint32_t height, uint8_t blockMajorVersion);

    void sendMessage(const BlockchainMessage& message);


    friend class LockedBlockchainStorage;
  };

  class LockedBlockchainStorage: boost::noncopyable {
  public:

    LockedBlockchainStorage(Blockchain& bc)
      : m_bc(bc), m_lock(bc.m_blockchain_lock) {}

    Blockchain* operator -> () {
      return &m_bc;
    }

  private:

    Blockchain& m_bc;
    std::lock_guard<std::recursive_mutex> m_lock;
  };

  template<class visitor_t> bool Blockchain::scanOutputKeysForIndexes(const KeyInput& tx_in_to_key, visitor_t& vis, uint32_t* pmax_related_block_height) {
    std::lock_guard<std::recursive_mutex> lk(m_blockchain_lock);
    auto it = m_indexManager.outputs().find(tx_in_to_key.amount);
    if (it == m_indexManager.outputs().end() || !tx_in_to_key.outputIndexes.size())
      return false;

    std::vector<uint32_t> absolute_offsets = relative_output_offsets_to_absolute(tx_in_to_key.outputIndexes);
    std::vector<std::pair<TxIndex, uint16_t>>& amount_outs_vec = it->second;
    size_t count = 0;
    for (uint64_t i : absolute_offsets) {
      if(i >= amount_outs_vec.size() ) {
        logger(Logging::INFO) << "Wrong index in transaction inputs: " << i << ", expected maximum " << amount_outs_vec.size() - 1;
        return false;
      }

      const TxIndex& index = amount_outs_vec[i].first;
      if (index.block >= m_blocks.size()) {
        logger(Logging::ERROR, Logging::BRIGHT_RED) << "Phantom output index detected: block " << index.block << " is out of bounds (chain size " << m_blocks.size() << ")";
        return false;
      }

      const TransactionEntry& tx = transactionByIndex(index);

      if (!(amount_outs_vec[i].second < tx.tx.outputs.size())) {
        logger(Logging::ERROR, Logging::BRIGHT_RED)
            << "Wrong index in transaction outputs: "
            << amount_outs_vec[i].second << ", expected less then "
            << tx.tx.outputs.size();
        return false;
      }

      if (!vis.handle_output(tx.tx, tx.tx.outputs[amount_outs_vec[i].second], amount_outs_vec[i].second)) {
        logger(Logging::INFO) << "Failed to handle_output for output no = " << count << ", with absolute offset " << i;
        return false;
      }

      if(count++ == absolute_offsets.size()-1 && pmax_related_block_height) {
        if (*pmax_related_block_height < amount_outs_vec[i].first.block) {
          *pmax_related_block_height = amount_outs_vec[i].first.block;
        }
      }
    }

    return true;
  }
}
