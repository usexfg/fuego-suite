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

#pragma once

#include "IWallet.h"

#include <optional>
#include <queue>
#include <unordered_map>

#include "IFusionManager.h"
#include "WalletIndices.h"
#include "Common/StringOutputStream.h"
#include "Logging/LoggerRef.h"
#include <System/Dispatcher.h>
#include <System/Event.h>
#include "Transfers/TransfersSynchronizer.h"
#include "Transfers/BlockchainSynchronizer.h"
#include "Wallet/Seed26.h"
#include "Wallet/WalletSerializationV2.h"
#include "crypto/subaddress.h"
#include "CryptoNoteCore/TransactionExtra.h"

namespace CryptoNote
{

class CommitmentIndex;  // Forward declaration for rolloverDeposit()

class WalletGreen : public IWallet,
                    ITransfersObserver,
                    IBlockchainSynchronizerObserver,
                    ITransfersSynchronizerObserver,
                    public IFusionManager
{
public:
  WalletGreen(System::Dispatcher &dispatcher, const Currency &currency, INode &node, Logging::ILogger &logger, uint32_t transactionSoftLockTime = 1);
  virtual ~WalletGreen();

  /* Deposit related functions */
  virtual void createDeposit(uint64_t amount, uint64_t term, std::string sourceAddress, std::string destinationAddress, std::string &transactionHash) override;
  virtual void withdrawDeposit(DepositId depositId, std::string &transactionHash) override;

  /* HEAT v10 operations */
  virtual void mintHeatV10(uint64_t xfgBurned, uint64_t heatMinted, uint64_t fee, uint64_t mixin, std::string &transactionHash);
  virtual void sendHeatV10(const std::string &recipient, uint64_t amount, uint64_t fee, uint64_t mixin, std::string &transactionHash);
  /* HEAT CD: spend unlocked HEAT_TERM deposits → finite-term CD commitment (not createDeposit/XFG) */
  void heatDepositV10(uint64_t amount, uint32_t termEpochs, uint64_t bankingFee, uint64_t fee, uint64_t mixin,
                      std::string &transactionHash);
  /* Hearth / CD bridges used by PaymentGate (TUI surface) */
  void ammSwapV10(uint8_t direction, uint64_t inputAmount, uint64_t expectedOutput, uint64_t minOutput,
                  uint64_t fee, uint64_t mixin, std::string &transactionHash);
  void placeLimitOrderV13(uint8_t side, uint64_t amount, uint64_t targetPrice, uint32_t expiration,
                          uint64_t fee, uint64_t mixin, std::string &transactionHash);
  // stopOnly: stop the order filling and leave its escrow frozen for a later
  // withdraw (TransactionExtraOrderCancel); otherwise withdraw it.
  void cancelLimitOrderV13(const Crypto::Hash &orderId, uint64_t fee, uint64_t mixin, std::string &transactionHash,
                           bool stopOnly = false);
  std::vector<MultisignatureInput> prepareMultisignatureInputs(const std::vector<TransactionOutputInformation> &selectedTransfers);

  // Phase 5: Wallet Auto-Rollover + Compound Interest
  // Returns deposits whose unlock height is <= (currentHeight + maturingIn)
  std::vector<DepositId> getMaturingDeposits(uint32_t currentHeight, uint32_t maturingIn = 0) const;

  // Rollover a mature CD to reinvest interest
  // Spends the CD (including claimedInterest) and creates a new CD with amount + interest
  // Requires CommitmentIndex reference for interest calculation
  bool rolloverDeposit(DepositId depositId, uint32_t newTerm,
                       const CommitmentIndex& commitmentIndex,
                       std::string &txHashOut);
  // Overload that accepts a pre-computed interest amount (obtained via INode::getCdInterest).
  // Used by WalletRpcServer which does not have direct Core access.
  bool rolloverDeposit(DepositId depositId, uint32_t newTerm,
                       uint64_t precomputedInterest,
                       std::string &txHashOut);

  // Caps a formula interest amount by the CD yield pool backing (fee pool +
  // CD_APY_POOL vault) so the built tx matches what consensus accepts.
  // v11+: returns the total claimable (pool-backed base + BV-backed bonus)
  // and reports the bonus portion via bonusOut (declared on-chain with a
  // TransactionExtraCdBonusClaim). Logs a warning when a cap bites (rare
  // event).
  uint64_t capInterestByPool(DepositId depositId, uint64_t formulaInterest,
                             uint64_t& bonusOut, uint32_t term);

  // Burn deposit information for local secret storage
  struct BurnDepositInfo {
    std::string transactionHash;
    Crypto::SecretKey secret;
    uint64_t amount;
    std::vector<uint8_t> metadata;
    uint64_t timestamp;

    BurnDepositInfo() : amount(0), timestamp(0) {}
    BurnDepositInfo(const std::string& txHash, const Crypto::SecretKey& s, uint64_t amt, const std::vector<uint8_t>& meta)
      : transactionHash(txHash), secret(s), amount(amt), metadata(meta), timestamp(0) {}
  };

  // Burn deposit secret management
  void addBurnDepositSecret(const std::string& transactionHash, const Crypto::SecretKey& secret, uint64_t amount, const std::vector<uint8_t>& metadata);
  bool getBurnDepositSecret(const std::string& transactionHash, Crypto::SecretKey& secret, uint64_t& amount, std::vector<uint8_t>& metadata);
  bool hasBurnDepositSecret(const std::string& transactionHash);
  std::vector<BurnDepositInfo> getAllBurnDeposits();

  // Alias methods
  // Register an 8-character alias on-chain.  Builds the 0xEA extra, adds the mandatory
  // ALIAS_REGISTRATION_FEE output to the Fuego Developer Fund (mainnet only), and
  // submits the transaction.  On success, txHashOut receives the transaction hash.
  std::error_code registerAlias(const std::string& alias, const std::string& ownerAddress, Crypto::Hash& txHashOut);
  std::error_code nextAliasSubaddress(const std::vector<INode::RegisteredAlias>& registered, std::string& address,
                                      uint32_t& minor);
  void forgetUnusedAliasSubaddress(const std::string& address);
  // Burns `amount` XFG as a re-mint burn (TX_EXTRA_REMINT_BURN, v11+): its own
  // counter, re-minted to the dev fund each quarter in one coinbase output.
  // The only output is the network minimum back to this wallet.
  std::error_code devDonate(uint64_t amount, Crypto::Hash& txHashOut);
  // Pays `amount` XFG to AuntPoL as protocol fee revenue (TX_EXTRA_AUNTPOL_FEE,
  // v11+), carried in the fee under `binding`. The only output is the network
  // minimum back to this wallet.
  std::error_code payAuntPolFee(uint64_t amount, const Crypto::Hash& binding, Crypto::Hash& txHashOut);

  // Look up the alias registered for a given wallet address.
  // Delegates to m_node via /get_alias_by_address (INode::getAliasByAddress if available,
  // otherwise returns false).
  bool getAliasByAddress(const std::string& address, std::string& aliasOut);

  // Sub-address support.
  // Creates a deterministic receive address at index (major, minor).
  // Derived from master spend+view keys; outputs sent to this address appear in wallet balance.
  // Spending from sub-address outputs uses the derived spend secret b_ij = b + m automatically.
  // Do not use index (0,0) — that is the primary address.
  virtual std::string createSubAddress(uint32_t major, uint32_t minor) override;
  virtual std::vector<SubAddressInfo> getSubAddresses() const override;

  std::string initializeWithSeed26(const std::string& path, const std::string& password, const Seed26::SecretSeed& seed, bool restoring = false);
  bool seed26Phrase(std::string& phrase) const;

private:


  virtual void initialize(const std::string& path, const std::string& password) override;
  virtual void initializeWithViewKey(const std::string& path, const std::string& password, const Crypto::SecretKey& viewSecretKey) override;
  virtual void load(const std::string& path, const std::string& password, std::string& extra) override;
  virtual void load(const std::string& path, const std::string& password) override;
  virtual void shutdown() override;


  virtual void changePassword(const std::string &oldPassword, const std::string &newPassword) override;
  virtual void save(WalletSaveLevel saveLevel = WalletSaveLevel::SAVE_ALL, const std::string& extra = "") override;
  virtual void reset(const uint64_t scanHeight) override;
  virtual void exportWallet(const std::string& path, bool encrypt = true, WalletSaveLevel saveLevel = WalletSaveLevel::SAVE_ALL, const std::string& extra = "") override;
  virtual void exportWalletKeys(const std::string &path, bool encrypt = true, WalletSaveLevel saveLevel = WalletSaveLevel::SAVE_KEYS_ONLY, const std::string &extra = "") override;

  virtual size_t getAddressCount() const override;
  virtual size_t getWalletDepositCount() const override;
  virtual std::string getAddress(size_t index) const override;
  virtual KeyPair getAddressSpendKey(size_t index) const override;
  virtual KeyPair getAddressSpendKey(const std::string &address) const override;
  virtual KeyPair getViewKey() const override;
  virtual std::string createAddress() override;
  virtual std::string createAddress(const Crypto::SecretKey &spendSecretKey) override;
  virtual std::string createAddress(const Crypto::PublicKey &spendPublicKey) override;
  virtual std::vector<std::string> createAddressList(const std::vector<Crypto::SecretKey> &spendSecretKeys, bool reset = true) override;

  virtual void deleteAddress(const std::string &address) override;

  virtual uint64_t getActualBalance() const override;
  virtual uint64_t getActualBalance(const std::string &address) const override;
  virtual uint64_t getPendingBalance() const override;
  virtual uint64_t getPendingBalance(const std::string &address) const override;

  virtual uint64_t getLockedDepositBalance() const override;
  virtual uint64_t getLockedDepositBalance(const std::string &address) const override;
  virtual uint64_t getUnlockedDepositBalance() const override;
  virtual uint64_t getUnlockedDepositBalance(const std::string &address) const override;
  virtual uint64_t getLockedHeatBalance() const override;
  virtual uint64_t getUnlockedHeatBalance() const override;

  virtual size_t getTransactionCount() const override;
  virtual WalletTransaction getTransaction(size_t transactionIndex) const override;
  virtual bool hasUnverifiedSubaddressOutputs(const Crypto::Hash &transactionHash) const override;
  virtual Deposit getDeposit(size_t bankingIndex) const override;
  virtual size_t getTransactionTransferCount(size_t transactionIndex) const override;
  virtual WalletTransfer getTransactionTransfer(size_t transactionIndex, size_t transferIndex) const override;

  virtual WalletTransactionWithTransfers getTransaction(const Crypto::Hash &transactionHash) const override;

  virtual std::vector<TransactionsInBlockInfo> getTransactions(const Crypto::Hash &blockHash, size_t count) const;
  virtual std::vector<TransactionsInBlockInfo> getTransactions(uint32_t blockIndex, size_t count) const;

  virtual std::vector<DepositsInBlockInfo> getDeposits(const Crypto::Hash &blockHash, size_t count) const;
  virtual std::vector<DepositsInBlockInfo> getDeposits(uint32_t blockIndex, size_t count) const;

  virtual std::vector<Crypto::Hash> getBlockHashes(uint32_t blockIndex, size_t count) const override;
  virtual uint32_t getBlockCount() const override;
  virtual std::vector<WalletTransactionWithTransfers> getUnconfirmedTransactions() const override;

  virtual std::vector<size_t> getDelayedTransactionIds() const override;

  virtual size_t transfer(const TransactionParameters &sendingTransaction, Crypto::SecretKey &transactionSK) override;

  virtual size_t makeTransaction(const TransactionParameters &sendingTransaction) override;
  virtual void commitTransaction(size_t) override;
  virtual void rollbackUncommitedTransaction(size_t) override;
  virtual void start() override;
  virtual void stop() override;
  virtual WalletEvent getEvent() override;

  virtual size_t createFusionTransaction(uint64_t threshold, uint64_t mixin,
                                         const std::vector<std::string> &sourceAddresses = {}, const std::string &destinationAddress = "") override;
  virtual bool isFusionTransaction(size_t transactionId) const override;
  virtual IFusionManager::EstimateResult estimate(uint64_t threshold, const std::vector<std::string> &sourceAddresses = {}) const override;

  DepositId insertDeposit(const Deposit &deposit, size_t bankingIndexInTransaction, const Crypto::Hash &transactionHash);
  DepositId insertNewDeposit(const TransactionOutputInformation &depositOutput,
                             TransactionId creatingTransactionId,
                             const Currency &currency,
                             uint32_t height,
                             const std::vector<uint8_t> &transactionExtra);

protected:
  struct NewAddressData
  {
    Crypto::PublicKey spendPublicKey;
    Crypto::SecretKey spendSecretKey;
    uint64_t creationTimestamp;
    bool isSubAddress = false;
    uint32_t subaddrMajor = 0;
    uint32_t subaddrMinor = 0;
    uint8_t subaddrVersion = 0;
  };

  void throwIfNotInitialized() const;
  void throwIfStopped() const;
  uint8_t nextBlockMajorVersion() const;
  void throwIfTrackingMode() const;
  // Derives a user-owned commitment output key at `outputIndex` of `transaction`,
  // bound to the primary address's spend public key. Every self-owned commitment
  // output in this wallet routes through here so none can silently fall back to
  // the sender/view-key-spendable legacy derivation.
  Crypto::PublicKey deriveSelfCommitmentKey(const ITransaction& transaction, size_t outputIndex);
  // Same, for an output to `to`. The transaction supplies the ECDH derivation, so
  // the key follows its tx key form; `to`'s spend key binds ownership, so the
  // recipient can spend the output but the sender cannot.
  Crypto::PublicKey deriveCommitmentKeyFor(
    const ITransaction& transaction,
    size_t outputIndex,
    const AccountPublicAddress& to,
    bool toSubaddress);
  // Recovers the scalar and key image needed to sign a CommitmentSpend for an
  // existing deposit. Owner-bound outputs require the recipient spend secret;
  // legacy outputs fall back to the original ECDH-derived scalar so pre-v11
  // deposits stay spendable. `recipientSpendSecret` is the primary address's
  // spend secret.
  void resolveCommitmentSpendKey(
    const TransactionOutputInformation& transfer,
    const Crypto::SecretKey& recipientSpendSecret,
    KeyPair& outKeyPair,
    Crypto::KeyImage& outKeyImage) const;
  void doShutdown();
  void clearCaches(bool clearTransactions, bool clearCachedData);
  void clearCacheAndShutdown();
  void convertAndLoadWalletFile(const std::string &path, std::ifstream &&walletFileStream);
  size_t getTxSize(const TransactionParameters &sendingTransaction);

  KeyPairRecord openViewKeys() const;
  // Sealing takes the file's next IV and advances it, so no two records share a keystream.
  void sealViewKeys(uint64_t creationTimestamp);
  StoredAddress openAddressRecord(const EncryptedAddressRecord& record) const;
  EncryptedAddressRecord sealAddressRecord(const StoredAddress& address);
  static StoredAddress storedAddressOf(const WalletRecord& wallet);
  static WalletRecord walletRecordOf(const StoredAddress& address);
  bool subaddressDerivationMatches(const WalletRecord& wallet, const Crypto::PublicKey& primarySpendPublicKey) const;
  void recordAddressKindsFromCache();
  void dropSeedThatDoesNotMatchViewKey();
  void upgradeToAddressKindRecords(const std::string& path);
  void shutdownAndReload();
  void initWithKeys(const std::string& path, const std::string& password, const Crypto::PublicKey& viewPublicKey, const Crypto::SecretKey& viewSecretKey,
                    uint8_t fileVersion = WalletSerializerV2::SERIALIZATION_VERSION,
                    uint64_t creationTimestamp = static_cast<uint64_t>(time(nullptr)));
  std::string doCreateAddress(const Crypto::PublicKey &spendPublicKey, const Crypto::SecretKey &spendSecretKey, uint64_t creationTimestamp);
  std::string doCreateAddress(const NewAddressData &addressData);
  std::vector<std::string> doCreateAddressList(const std::vector<NewAddressData> &addressDataList);
  Crypto::SecretKey getTransactionDeterministicSecretKey(Crypto::Hash &transactionHash) const;

  uint64_t scanHeightToTimestamp(const uint32_t scanHeight);
  uint64_t getCurrentTimestampAdjusted();

  struct InputInfo
  {
    TransactionTypes::InputKeyInfo keyInfo;
    WalletRecord *walletRecord = nullptr;
    KeyPair ephKeys;
  };

  struct OutputToTransfer
  {
    TransactionOutputInformation out;
    WalletRecord *wallet;
  };

  struct ReceiverAmounts
  {
    CryptoNote::AccountPublicAddress receiver;
    std::vector<uint64_t> amounts;
    bool isSubaddress = false;
  };

  struct WalletOuts
  {
    WalletRecord *wallet;
    std::vector<TransactionOutputInformation> outs;
  };

  typedef std::pair<WalletTransfers::const_iterator, WalletTransfers::const_iterator> TransfersRange;

  struct AddressAmounts
  {
    int64_t input = 0;
    int64_t output = 0;
  };

  struct ContainerAmounts
  {
    ITransfersContainer *container;
    AddressAmounts amounts;
  };


  typedef std::unordered_map<std::string, AddressAmounts> TransfersMap;

  virtual void onError(ITransfersSubscription *object, uint32_t height, std::error_code ec) override;

  virtual void onTransactionUpdated(ITransfersSubscription *object, const Crypto::Hash &transactionHash) override;
  virtual void onTransactionUpdated(const Crypto::PublicKey &viewPublicKey, const Crypto::Hash &transactionHash,
                                    const std::vector<ITransfersContainer *> &containers) override;
  void transactionUpdated(TransactionInformation transactionInfo, const std::vector<ContainerAmounts> &containerAmountsList);

  virtual void onTransactionDeleted(ITransfersSubscription *object, const Crypto::Hash &transactionHash) override;
  void transactionDeleted(ITransfersSubscription *object, const Crypto::Hash &transactionHash);

  virtual void synchronizationProgressUpdated(uint32_t processedBlockCount, uint32_t totalBlockCount) override;
  virtual void synchronizationCompleted(std::error_code result) override;

  void onSynchronizationProgressUpdated(uint32_t processedBlockCount, uint32_t totalBlockCount);
  void onSynchronizationCompleted();

  virtual void onBlocksAdded(const Crypto::PublicKey &viewPublicKey, const std::vector<Crypto::Hash> &blockHashes) override;
  void blocksAdded(const std::vector<Crypto::Hash> &blockHashes);

  virtual void onBlockchainDetach(const Crypto::PublicKey &viewPublicKey, uint32_t blockIndex) override;
  void blocksRollback(uint32_t blockIndex);

  virtual void onTransactionDeleteBegin(const Crypto::PublicKey &viewPublicKey, Crypto::Hash transactionHash) override;
  void transactionDeleteBegin(Crypto::Hash transactionHash);

  virtual void onTransactionDeleteEnd(const Crypto::PublicKey &viewPublicKey, Crypto::Hash transactionHash) override;
  void transactionDeleteEnd(Crypto::Hash transactionHash);

  std::vector<WalletOuts> pickWalletsWithMoney() const;
  WalletOuts pickWallet(const std::string &address) const;
  std::vector<WalletOuts> pickWallets(const std::vector<std::string> &addresses) const;

  void updateBalance(CryptoNote::ITransfersContainer *container);
  void unlockBalances(uint32_t height);

  const WalletRecord &getWalletRecord(const Crypto::PublicKey &key) const;
  const WalletRecord &getWalletRecord(const std::string &address) const;
  const WalletRecord &getWalletRecord(CryptoNote::ITransfersContainer *container) const;

  CryptoNote::AccountPublicAddress parseAddress(const std::string &address) const;
  std::string addWallet(const NewAddressData &addressData);
  void applySubaddressJanusPolicy();
  AccountKeys makeAccountKeys(const WalletRecord &wallet) const;
  size_t getTransactionId(const Crypto::Hash &transactionHash) const;
  size_t getDepositId(const Crypto::Hash &transactionHash, uint32_t outputInTransaction) const;
  void pushEvent(const WalletEvent &event);
  bool isFusionTransaction(const WalletTransaction &walletTx) const;

  struct PreparedTransaction
  {
    std::unique_ptr<ITransaction> transaction;
    std::vector<WalletTransfer> destinations;
    uint64_t neededMoney;
    uint64_t changeAmount;
  };

  void prepareTransaction(std::vector<WalletOuts> &&wallets,
                          const std::vector<WalletOrder> &orders,
                          const std::vector<WalletMessage> &messages,
                          uint64_t fee,
                          uint64_t mixIn,
                          const std::string &extra,
                          uint64_t unlockTimestamp,
                          const DonationSettings &donation,
                          const CryptoNote::AccountPublicAddress &changeDestinationAddress,
                          PreparedTransaction &preparedTransaction,
                          Crypto::SecretKey &transactionSK);
  void validateAddresses(const std::vector<std::string> &addresses) const;
  void validateSourceAddresses(const std::vector<std::string> &sourceAddresses) const;
  void validateChangeDestination(const std::vector<std::string> &sourceAddresses, const std::string &changeDestination, bool isFusion) const;
  void validateOrders(const std::vector<WalletOrder> &orders) const;

  void validateTransactionParameters(const TransactionParameters &transactionParameters) const;
  size_t doTransfer(const TransactionParameters &transactionParameters, Crypto::SecretKey &transactionSK);

  // One HEAT deposit ready to spend: its input and what signs it.
  struct HeatSpend
  {
    TransactionInputCommitmentSpend input;
    std::vector<Crypto::PublicKey> ring;  // ring keys, in the input's order
    KeyPair keys;
    size_t realIndex = 0;
  };
  // Unlocked HEAT deposits covering `amount`; returns their total.
  uint64_t selectHeatDeposits(uint64_t amount, std::vector<size_t> &depositIds) const;
  // A ring-signable spend of each deposit, with decoys of the deposit's own
  // amount (rings index commitment outputs by amount).
  std::vector<HeatSpend> prepareHeatSpends(const std::vector<size_t> &depositIds, uint64_t mixin);
  // XFG the transaction spends besides its fee (outputs already added, or a
  // withheld burn or CD creation fee), plus the fee: selects transfers, adds the
  // change outputs, and prepares the key inputs. Every output but the change
  // must be in the transaction already: the v11 fee floor counts them. Returns
  // the fee the change settled on.
  uint64_t prepareXfgInputs(ITransaction &transaction, uint64_t xfgSpent, uint64_t fee, uint64_t mixin,
                            std::vector<InputInfo> &keysInfo);
  // The output rules a transaction built now must meet (walletRulesVersion).
  uint8_t outputRulesVersion() const;
  uint64_t cdEpochBlocks() const;
  // Writes the CD creation fee tag into `extra` and returns the declared fee:
  // the oracle's fee padded against the price moving, or `requestedFee` if more.
  // The XFG leg of the transaction must pay it (prepareXfgInputs xfgSpent).
  uint64_t declareCdCreationFee(std::vector<uint8_t> &extra, uint64_t heatAmount, uint32_t termBlocks,
                                uint64_t requestedFee);
  // Transfers covering `xfgSpent` and the fee for `otherOutputs` outputs plus
  // change; `found` is their total. Selects for the most change notes the fee can
  // need, but accepts any selection whose leftover settles into change and fee.
  // Throws WRONG_AMOUNT with `shortfall` when none does.
  std::vector<OutputToTransfer> selectXfgFor(uint64_t xfgSpent, uint64_t fee, size_t otherOutputs, uint8_t version,
                                             uint64_t &found, const std::string &shortfall);
  // Pays `available` back to `destination` net of a fee meeting the version's
  // floor for `otherOutputs` outputs plus the change itself. Returns the fee.
  uint64_t addXfgChange(ITransaction &transaction, uint64_t available, size_t otherOutputs, uint64_t fee, uint8_t version,
                        const AccountPublicAddress &destination);
  // Refuses a form only v11 accepts while the next block is still before v11.
  void refuseV11OnlyForm(const std::string &form) const;
  void addHeatDust(std::vector<uint8_t> &extra, uint64_t unpaidHeat) const;
  void addHeatNotesToSelf(ITransaction &transaction, const std::vector<uint64_t> &amounts);
  // A commitment output this wallet can find and spend: its key is bound to the
  // primary address's spend public key (deriveSelfCommitmentKey), so the scanner
  // recognises it and only this wallet's spend secret can sign for it. The signing
  // side is resolveCommitmentSpendKey; there is no legacy-only spend helper.
  void addCommitmentToSelf(ITransaction &transaction, uint64_t amount, uint32_t term);
  void addHeatOutputToSelf(ITransaction &transaction, uint64_t amount)
  {
    addCommitmentToSelf(transaction, amount, parameters::HEAT_TERM);
  }
  // Adds every input, then signs them. A signature covers the whole prefix,
  // so ITransaction refuses an input once anything is signed.
  void addAndSignInputs(ITransaction &transaction, std::vector<InputInfo> &keysInfo,
                        const std::vector<HeatSpend> &heatSpends);

  static void throwIfDecoysDoNotMatch(const std::vector<OutputToTransfer>& selectedTransfers,
      const std::vector<CryptoNote::COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount>& mixinResult, uint64_t mixIn);
  uint64_t requestMixinOuts(const std::vector<OutputToTransfer> &selectedTransfers,
                        uint64_t mixIn,
                        std::vector<CryptoNote::COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount> &mixinResult);

  void prepareInputs(const std::vector<OutputToTransfer> &selectedTransfers,
                     std::vector<CryptoNote::COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount> &mixinResult,
                     uint64_t mixIn,
                     std::vector<InputInfo> &keysInfo);

  uint64_t selectTransfers(uint64_t needeMoney,
                           bool dust,
                           uint64_t dustThreshold,
                           std::vector<WalletOuts> &&wallets,
                           std::vector<OutputToTransfer> &selectedTransfers);

  std::vector<ReceiverAmounts> splitDestinations(const std::vector<WalletTransfer> &destinations,
                                                 uint8_t version, const Currency &currency);
  ReceiverAmounts splitAmount(uint64_t amount, const AccountPublicAddress &destination, uint8_t version, bool isSubaddress = false);
  static size_t countOutputs(const std::vector<ReceiverAmounts> &receivers);

  std::unique_ptr<CryptoNote::ITransaction> makeTransaction(const std::vector<ReceiverAmounts> &decomposedOutputs,
                                                            std::vector<InputInfo> &keysInfo, const std::vector<WalletMessage> &messages, const std::string &extra, uint64_t unlockTimestamp, Crypto::SecretKey &transactionSK);

  void sendTransaction(const CryptoNote::Transaction &cryptoNoteTransaction);
  size_t validateSaveAndSendTransaction(const ITransactionReader &transaction, const std::vector<WalletTransfer> &destinations, bool isFusion, bool send,
                                       std::optional<uint64_t> settledFee = std::nullopt);

  size_t insertBlockchainTransaction(const TransactionInformation &info, int64_t txBalance);
  size_t insertOutgoingTransactionAndPushEvent(const Crypto::Hash &transactionHash, uint64_t fee, const BinaryArray &extra, uint64_t unlockTimestamp);
  void updateTransactionStateAndPushEvent(size_t transactionId, WalletTransactionState state);
  bool updateWalletTransactionInfo(size_t transactionId, const CryptoNote::TransactionInformation &info, int64_t totalAmount);
  bool updateWalletDepositInfo(size_t depositId, const CryptoNote::Deposit &info);



  bool updateTransactionTransfers(size_t transactionId, const std::vector<ContainerAmounts> &containerAmountsList,
                                  int64_t allInputsAmount, int64_t allOutputsAmount);
  TransfersMap getKnownTransfersMap(size_t transactionId, size_t firstTransferIdx) const;
  bool updateAddressTransfers(size_t transactionId, size_t firstTransferIdx, const std::string &address, int64_t knownAmount, int64_t targetAmount);
  bool updateUnknownTransfers(size_t transactionId, size_t firstTransferIdx, const std::unordered_set<std::string> &myAddresses,
                              int64_t knownAmount, int64_t myAmount, int64_t totalAmount, bool isOutput);
  void appendTransfer(size_t transactionId, size_t firstTransferIdx, const std::string &address, int64_t amount);
  bool adjustTransfer(size_t transactionId, size_t firstTransferIdx, const std::string &address, int64_t amount);
  bool eraseTransfers(size_t transactionId, size_t firstTransferIdx, std::function<bool(bool, const std::string &)> &&predicate);
  bool eraseTransfersByAddress(size_t transactionId, size_t firstTransferIdx, const std::string &address, bool eraseOutputTransfers);
  bool eraseForeignTransfers(size_t transactionId, size_t firstTransferIdx, const std::unordered_set<std::string> &knownAddresses, bool eraseOutputTransfers);
  void pushBackOutgoingTransfers(size_t txId, const std::vector<WalletTransfer> &destinations);
  void insertUnlockTransactionJob(const Crypto::Hash &transactionHash, uint32_t blockHeight, CryptoNote::ITransfersContainer *container);
  void deleteUnlockTransactionJob(const Crypto::Hash &transactionHash);
  void startBlockchainSynchronizer();
  void stopBlockchainSynchronizer();
  void addUnconfirmedTransaction(const ITransactionReader &transaction);
  void removeUnconfirmedTransaction(const Crypto::Hash &transactionHash);
  void initTransactionPool();
  static void loadAndDecryptContainerData(ContainerStorage& storage, const Crypto::chacha8_key& key, BinaryArray& containerData);
  static void encryptAndSaveContainerData(ContainerStorage& storage, const Crypto::chacha8_key& key, const void* containerData, size_t containerDataSize);
  void loadWalletCache(std::unordered_set<Crypto::PublicKey>& addedKeys, std::unordered_set<Crypto::PublicKey>& deletedKeys, std::string& extra,
                       bool& transfersNeedRescan);

  void copyContainerStorageKeys(ContainerStorage& src, const Crypto::chacha8_key& srcKey, ContainerStorage& dst, const Crypto::chacha8_key& dstKey);
  static void copyContainerStoragePrefix(ContainerStorage& src, const Crypto::chacha8_key& srcKey, ContainerStorage& dst, const Crypto::chacha8_key& dstKey);

    void deleteOrphanTransactions(const std::unordered_set<Crypto::PublicKey>& deletedKeys);
  void saveWalletCache(ContainerStorage& storage, const Crypto::chacha8_key& key, WalletSaveLevel saveLevel, const std::string& extra);
  void loadSpendKeys();
    void loadContainerStorage(const std::string& path);

   void subscribeWallets();

  std::vector<OutputToTransfer> pickRandomFusionInputs(const std::vector<std::string> &addresses,
                                                       uint64_t threshold, size_t minInputCount, size_t maxInputCount);

  ReceiverAmounts decomposeFusionOutputs(const AccountPublicAddress &address, uint64_t inputsAmount, uint8_t version);

  enum class WalletState
  {
    INITIALIZED,
    NOT_INITIALIZED
  };

  enum class WalletTrackingMode
  {
    TRACKING,
    NOT_TRACKING,
    NO_ADDRESSES
  };

  WalletTrackingMode getTrackingMode() const;

  TransfersRange getTransactionTransfersRange(size_t transactionIndex) const;
  std::vector<TransactionsInBlockInfo> getTransactionsInBlocks(uint32_t blockIndex, size_t count) const;
  std::vector<DepositsInBlockInfo> getDepositsInBlocks(uint32_t blockIndex, size_t count) const;
  Crypto::Hash getBlockHashByIndex(uint32_t blockIndex) const;

  std::vector<WalletTransfer> getTransactionTransfers(const WalletTransaction &transaction) const;
  void filterOutTransactions(WalletTransactions &transactions, WalletTransfers &transfers, std::function<bool(const WalletTransaction &)> &&pred) const;
  void initBlockchain(const Crypto::PublicKey& viewPublicKey);
  void getViewKeyKnownBlocks(const Crypto::PublicKey &viewPublicKey);
  CryptoNote::AccountPublicAddress getChangeDestination(const std::string &changeDestinationAddress, const std::vector<std::string> &sourceAddresses) const;
  bool isMyAddress(const std::string &address) const;
  Crypto::PublicKey expectedViewPublicKey(const Crypto::PublicKey &spendPublicKey, bool isSubaddress) const;
  static bool isV2SubAddress(const WalletRecord &record);
  Crypto::PublicKey viewPublicKeyFor(const WalletRecord &record) const;
  std::string addressStringFor(const WalletRecord &record) const;
  AccountPublicAddress standardDerivationAddressFor(const WalletRecord &record) const;
  AccountPublicAddress ownReceivingAddress(const std::string &addressString) const;
  bool isOwnV2SubAddress(const AccountPublicAddress &address) const;

  void deleteContainerFromUnlockTransactionJobs(const ITransfersContainer *container);
  std::vector<size_t> deleteTransfersForAddress(const std::string &address, std::vector<size_t> &deletedTransactions);
  void deleteFromUncommitedTransactions(const std::vector<size_t> &deletedTransactions);

  System::Dispatcher &m_dispatcher;
  const Currency &m_currency;
  INode &m_node;
  mutable Logging::LoggerRef m_logger;
  bool m_stopped;
  WalletDeposits m_deposits;
  WalletsContainer m_walletsContainer;
  ContainerStorage m_containerStorage;
  UnlockTransactionJobs m_unlockTransactionsJob;
  WalletTransactions m_transactions;
  WalletTransfers m_transfers;                               //sorted
  mutable std::unordered_map<size_t, bool> m_fusionTxsCache; // txIndex -> isFusion
  UncommitedTransactions m_uncommitedTransactions;

  bool m_blockchainSynchronizerStarted;
  BlockchainSynchronizer m_blockchainSynchronizer;
  TransfersSyncronizer m_synchronizer;

  System::Event m_eventOccurred;
  std::queue<WalletEvent> m_events;
  mutable System::Event m_readyEvent;

  WalletState m_state;

  std::string m_password;
  Crypto::chacha8_key m_key;
  std::string m_path;
  std::string m_extra; // workaround for wallet reset
  bool m_seedFormat = false;
  Seed26::SeedSlot m_seedSlot;

  Crypto::PublicKey m_viewPublicKey;
  Crypto::SecretKey m_viewSecretKey;
  uint64_t m_creationTimestamp;

  uint64_t m_actualBalance;
  uint64_t m_pendingBalance;
  uint64_t m_lockedDepositBalance;
  uint64_t m_unlockedDepositBalance;

  uint64_t m_lockedHeatBalance;
  uint64_t m_unlockedHeatBalance;

  uint64_t m_upperTransactionSizeLimit;
  uint32_t m_transactionSoftLockTime;

  BlockHashesContainer m_blockchain;

  // Burn-secret storage
  std::map<std::string, BurnDepositInfo> m_burnDepositSecrets;
};

} //namespace CryptoNote
