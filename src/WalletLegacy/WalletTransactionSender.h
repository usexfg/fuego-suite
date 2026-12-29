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

#include <functional>

#include <array>
#include <map>

#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/Currency.h"

#include "INode.h"
#include "WalletLegacy/WalletSendTransactionContext.h"
#include "WalletLegacy/WalletUserTransactionsCache.h"
#include "WalletLegacy/WalletUnconfirmedTransactions.h"
#include "WalletLegacy/WalletRequest.h"

#include "ITransfersContainer.h"

namespace CryptoNote {

class INode;

class WalletTransactionSender
{
public:
  // The outputs input selection picks from: unlocked, unused and above dust.
  std::vector<TransactionOutputInformation> unusedUnlockedOutputs(uint64_t dust);
  WalletTransactionSender(const Currency& currency, WalletUserTransactionsCache& transactionsCache, AccountKeys keys, ITransfersContainer& transfersContainer, INode& node);

  static bool decoysMatchSelectedInputs(const SendTransactionContext& context);
  TransactionId recordSendHoldingInputs(SendTransactionContext& context, const std::function<TransactionId()>& addRecord);

  void stop();

  // Register a sub-address so its outputs are eligible as transaction inputs
  // AccountKeys MUST contain sub spend secret key (b_ij = b + m)
  void addSubAddress(const AccountKeys& subKeys, ITransfersContainer& subContainer);

  std::unique_ptr<WalletRequest> makeSendRequest(Crypto::SecretKey& transactionSK,
                                                 bool optimize,
                                                 TransactionId& transactionId,
                                                 std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                 std::vector<WalletLegacyTransfer>& transfers,
                                                 uint64_t fee,
                                                 const std::string& extra = "",
                                                 uint64_t mixIn = 0,
                                                 uint64_t unlockTimestamp = 0,
                                                 const std::vector<TransactionMessage>& messages = std::vector<TransactionMessage>(),
                                                 uint64_t ttl = 0,
                                                 const std::vector<Crypto::PublicKey>* fixedOutputKeys = nullptr,
                                                 uint64_t reserve = 0,
                                                 uint64_t maxFee = 0);

  std::unique_ptr<WalletRequest> makeDepositRequest(TransactionId& transactionId,
                                                    std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                    uint64_t term,
                                                    uint64_t amount,
                                                    uint64_t fee,
                                                    uint64_t mixIn);
  std::unique_ptr<WalletRequest> makeDepositRequest(TransactionId& transactionId,
                                                    std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                    uint64_t term,
                                                    uint64_t amount,
                                                    uint64_t fee,
                                                    const std::string& extra,
                                                    uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeHeatMintV10Request(TransactionId& transactionId,
                                                         std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                         uint64_t xfgBurned,
                                                         uint64_t heatMinted,
                                                         uint64_t fee,
                                                         uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeLpAddV10Request(TransactionId& transactionId,
                                                       std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                       uint64_t amountXfg,
                                                       uint64_t amountHeat,
                                                       uint64_t lpShares,
                                                       uint64_t fee,
                                                       uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeLpRemoveV10Request(TransactionId& transactionId,
                                                         std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                         uint64_t lpShares,
                                                         uint64_t payoutXfg,
                                                         uint64_t payoutHeat,
                                                         uint64_t fee,
                                                         uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeAmmSwapV10Request(TransactionId& transactionId,
                                                        std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                        uint8_t direction,
                                                        uint64_t inputAmount,
                                                        uint64_t outputAmount,
                                                        uint64_t minOutput,
                                                        uint64_t fee,
                                                        uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeHeatDepositV10Request(TransactionId& transactionId,
                                                            std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                            uint64_t amount,
                                                            uint32_t termEpochs,
                                                            uint64_t bankingFee,
                                                            uint64_t fee,
                                                             uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeHeatTransferV10Request(TransactionId& transactionId,
                                                              std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                              const AccountPublicAddress& recipient,
                                                              uint64_t amount,
                                                              uint64_t fee,
                                                              uint64_t mixIn,
                                                              bool isSubaddress = false);

  // v11 Orderbook
  std::unique_ptr<WalletRequest> makePlaceOrderV13Request(TransactionId& transactionId,
                                                           std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                           uint8_t side, uint64_t amount, uint64_t price,
                                                           uint32_t expiration, uint64_t fee, uint64_t mixIn);
  std::unique_ptr<WalletRequest> makeCancelOrderV13Request(TransactionId& transactionId,
                                                            std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                            const Crypto::Hash& orderId,
                                                            const INode::LimitDepositRpcEntry& order,
                                                            uint64_t fee, uint64_t mixIn, bool stopOnly);
  std::unique_ptr<WalletRequest> makeMarketBuyV13Request(TransactionId& transactionId,
                                                          std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                          uint64_t xfgWanted, uint64_t maxHeatCost,
                                                          uint64_t fee, uint64_t mixIn);
  std::unique_ptr<WalletRequest> makeMarketSellV13Request(TransactionId& transactionId,
                                                           std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                           uint64_t xfgToSell, uint64_t minHeatReceive,
                                                           uint64_t fee, uint64_t mixIn);

  std::unique_ptr<WalletRequest> makeWithdrawDepositRequest(TransactionId& transactionId,
                                                             std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                             const std::vector<DepositId>& depositIds,
                                                             uint64_t fee);

  // REMOVED: makeWithdrawLegacyBondRequest — no bond claims exist.

std::shared_ptr<WalletRequest> makeSendFusionRequest(TransactionId& transactionId, std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                     const std::vector<WalletLegacyTransfer>& transfers, const std::list<TransactionOutputInformation>& fusionInputs,
                                                     uint64_t fee, const std::string& extra = "", uint64_t mixIn = 0, uint64_t unlockTimestamp = 0);

private:
  // Single creation entry point for commitment outputs, mirroring WalletGreen.
  Crypto::PublicKey deriveSelfCommitmentKey(const ITransaction& tx, size_t outputIndex);
  Crypto::PublicKey deriveCommitmentKeyFor(const ITransaction& tx, size_t outputIndex,
                                           const AccountPublicAddress& to, bool toSubaddress);
  // Signing side: owner-bound first, legacy fallback for pre-v11 outputs,
  // rejection if neither reproduces the published key.
  void resolveCommitmentSpendKey(const Crypto::KeyDerivation& ecdh, size_t outputIndex,
                                 const Crypto::PublicKey& commitKey,
                                 const Crypto::SecretKey& recipientSpendSecret,
                                 KeyPair& outKeyPair, Crypto::KeyImage& outKeyImage);
  std::unique_ptr<WalletRequest> makeGetRandomOutsRequest(std::shared_ptr<SendTransactionContext>&& context, bool isMultisigTransaction, Crypto::SecretKey& transactionSK);
  std::unique_ptr<WalletRequest> doSendTransaction(std::shared_ptr<SendTransactionContext>&& context, std::deque<std::unique_ptr<WalletLegacyEvent>>& events, Crypto::SecretKey& transactionSK);
  std::unique_ptr<WalletRequest> doSendMultisigTransaction(std::shared_ptr<SendTransactionContext>&& context, std::deque<std::unique_ptr<WalletLegacyEvent>>& events);
  std::unique_ptr<WalletRequest> doSendDepositWithdrawTransaction(std::shared_ptr<SendTransactionContext>&& context,
                                                                  std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                                  const std::vector<DepositId>& depositIds);
  // REMOVED: doSendLegacyBondWithdrawTransaction — no bond claims exist.
  std::unique_ptr<WalletRequest> doSendHeatMintV10Transaction(std::shared_ptr<SendTransactionContext>&& context,
                                                               std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                               uint64_t xfgBurned,
                                                               uint64_t heatMinted);
  std::unique_ptr<WalletRequest> doSendAmmSwapV10Transaction(std::shared_ptr<SendTransactionContext>&& context,
                                                              std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                              uint8_t direction,
                                                              uint64_t inputAmount,
                                                              uint64_t outputAmount,
                                                               uint64_t minOutput);
  struct PreparedCommitmentSpend {
    TransactionInputCommitmentSpend input;
    std::vector<Crypto::PublicKey> ring;
    KeyPair keys;
    size_t realIndex = 0;
  };
  struct CommitmentSigningKeys {
    std::vector<KeyPair> keyInputs;
    std::vector<PreparedCommitmentSpend> commitmentSpends;
    ~CommitmentSigningKeys();
  };
  struct CdClaims {
    std::vector<uint64_t> perInput;
    std::vector<uint64_t> bonus;
    uint64_t total = 0;
  };
  std::shared_ptr<SendTransactionContext> newCommitmentSpendContext(uint64_t mixIn);
  std::vector<DepositId> selectSpendableDeposits(uint32_t term, uint64_t needed);
  bool depositTransferAvailable(DepositId depositId);
  bool findOwnedTransfer(const Crypto::Hash& transactionHash, uint32_t outputInTransaction,
                         TransactionOutputInformation& transfer, ITransfersContainer::TransferState& state);
  const Crypto::SecretKey& spendSecretKeyOf(const TransactionOutputInformation& transfer) const;
  const AccountKeys& keysSpending(const TransactionSourceEntry& source) const;
  void attachCommitmentInputs(SendTransactionContext& context, const std::vector<DepositId>& depositIds,
                              bool capDecoysAtDepositHeight);
  // XFG covering `xfgSpent` and a fee meeting the output rules' floor for
  // `otherOutputs` outputs plus the change.
  void selectXfg(SendTransactionContext& context, uint64_t xfgSpent, uint64_t fee, size_t otherOutputs);
  uint8_t outputRulesVersion() const;
  // Refuses a form only v11 accepts while the next block is still before v11.
  void refuseV11OnlyForm(const std::string& form) const;
  std::unique_ptr<WalletRequest> registerCommitmentSpend(std::shared_ptr<SendTransactionContext>&& context,
                                                         TransactionId& transactionId, uint64_t xfgLeavingWallet,
                                                         uint64_t fee, std::deque<std::unique_ptr<WalletLegacyEvent>>& events);
  std::unique_ptr<WalletRequest> requestNextCommitmentDecoys(std::shared_ptr<SendTransactionContext> context,
                                                             std::deque<std::unique_ptr<WalletLegacyEvent>>& events);
  void onCommitmentDecoysFetched(std::shared_ptr<SendTransactionContext> context,
                                 std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                 std::unique_ptr<WalletRequest>& nextRequest, std::error_code ec);
  std::unique_ptr<WalletRequest> buildCommitmentSpend(std::shared_ptr<SendTransactionContext>&& context,
                                                      std::deque<std::unique_ptr<WalletLegacyEvent>>& events);
  void buildHeatDeposit(ITransaction& transaction, SendTransactionContext& context);
  void buildHeatTransfer(ITransaction& transaction, SendTransactionContext& context);
  void buildHeatSell(ITransaction& transaction, SendTransactionContext& context);
  void buildLpAdd(ITransaction& transaction, SendTransactionContext& context);
  void buildLpRemove(ITransaction& transaction, SendTransactionContext& context);
  void buildLimitDeposit(ITransaction& transaction, SendTransactionContext& context);
  void buildCommitmentWithdraw(ITransaction& transaction, SendTransactionContext& context);
  CdClaims claimableInterest(const SendTransactionContext& context);
  uint64_t commitmentInputTotal(const SendTransactionContext& context);
  // HEAT to this wallet as the output rules shape it; returns the part below
  // the smallest note, which the caller declares as HEAT dust.
  uint64_t addOwnHeatOutputs(ITransaction& transaction, uint64_t amount, uint8_t version);
  // Pays `available` XFG back to this wallet net of a fee meeting the floor for
  // every output already in the transaction plus the change. A fee above the
  // recorded one is written to the record; returns how much it rose.
  uint64_t addOwnXfgChange(ITransaction& transaction, SendTransactionContext& context, uint64_t available);
  // XFG outputs paying `amount` exactly under the context's output rules.
  std::vector<uint64_t> exactXfgAmounts(uint64_t amount, const SendTransactionContext& context) const;
  void appendHeatDust(ITransaction& transaction, uint64_t unpaidHeat);
  void addOwnCommitmentOutput(ITransaction& transaction, uint64_t amount, uint32_t term);
  void addAndSignAllInputs(ITransaction& transaction, SendTransactionContext& context, CommitmentSigningKeys& signingKeys);
  std::unique_ptr<WalletRequest> relayBuiltTransaction(std::shared_ptr<SendTransactionContext>&& context,
                                                       ITransaction& transaction,
                                                       std::deque<std::unique_ptr<WalletLegacyEvent>>& events);
  PreparedCommitmentSpend prepareCommitmentSpend(const TransactionOutputInformation& transfer,
                                                 const std::vector<COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS::out_entry>& decoys,
                                                 uint64_t claimedInterest);
  std::unique_ptr<WalletRequest> doSendCancelOrderV13Transaction(std::shared_ptr<SendTransactionContext>&& context,
                                                                  std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                                                  const Crypto::Hash& orderId);
  void sendTransactionRandomOutsByAmount(bool isMultisigTransaction,
                                         std::shared_ptr<SendTransactionContext> context,
                                         Crypto::SecretKey& transactionSK,
                                         std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                         std::unique_ptr<WalletRequest>& nextRequest,
                                         std::error_code ec);


  // OSPEAD async pipeline. shouldChainOspeadHeights populates
  // context->ospeadHeightQueries and returns true when the caller should
  // dispatch a WalletGetOutputsHeightsRequest. applyOspeadMaskFromHeights
  // consumes context->ospeadHeights (populated by that request) and compacts
  // context->outs in place. See WalletTransactionSender.cpp for the rationale
  // behind the two-stage split (avoids deadlock from blocking on the same
  // event loop the RPC reply dispatches on).
  bool shouldChainOspeadHeights(std::shared_ptr<SendTransactionContext> context);
  void applyOspeadMaskFromHeights(std::shared_ptr<SendTransactionContext> context);

  void prepareKeyInputs(const std::vector<TransactionOutputInformation>& selectedTransfers,
                        std::vector<COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount>& outs,
                        std::vector<TransactionSourceEntry>& sources,
                        uint64_t mixIn);
  std::vector<TransactionTypes::InputKeyInfo> prepareKeyInputs(const std::vector<TransactionOutputInformation>& selectedTransfers,
                                                               std::vector<COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount>& outs,
                                                               uint64_t mixIn);
  std::vector<MultisignatureInput> prepareMultisignatureInputs(const std::vector<TransactionOutputInformation>& selectedTransfers);
  void pinOutputKeys(TransferId firstTransferId, const std::vector<Crypto::PublicKey>& keys,
                     std::vector<TransactionDestinationEntry>& dests);
  void splitDestinations(TransferId firstTransferId, size_t transfersCount, const TransactionDestinationEntry& changeDts,
    const TxDustPolicy& dustPolicy, uint8_t version, std::vector<TransactionDestinationEntry>& splittedDests);
  void noteSplitStrategy(TransferId firstTransferId, size_t transfersCount, const TransactionDestinationEntry& change_dst,
    uint8_t version, std::vector<TransactionDestinationEntry>& splitted_dsts);
  void digitSplitStrategy(TransferId firstTransferId, size_t transfersCount, const TransactionDestinationEntry& change_dst, uint64_t dust_threshold,
    std::vector<TransactionDestinationEntry>& splitted_dsts, uint64_t& dust);
  bool checkIfEnoughMixins(const std::vector<COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount>& outs, uint64_t mixIn);
  void relayTransactionCallback(std::shared_ptr<SendTransactionContext> context,
                                std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                std::unique_ptr<WalletRequest>& nextRequest,
                                std::error_code ec);
  void relayDepositTransactionCallback(std::shared_ptr<SendTransactionContext> context,
                                       std::vector<DepositId> deposits,
                                       std::deque<std::unique_ptr<WalletLegacyEvent>>& events,
                                       std::unique_ptr<WalletRequest>& nextRequest,
                                       std::error_code ec);
  void notifyBalanceChanged(std::deque<std::unique_ptr<WalletLegacyEvent>>& events);

  void validateTransfersAddresses(const std::vector<WalletLegacyTransfer>& transfers);
  bool validateDestinationAddress(const std::string& address);

  uint64_t selectNTransfersToSend(std::vector<TransactionOutputInformation>& selectedTransfers);
  uint64_t selectTransfersToSend(uint64_t neededMoney, bool addDust, uint64_t dust, std::vector<TransactionOutputInformation>& selectedTransfers,
                                 uint64_t reserve = 0);
  uint64_t selectDepositTransfers(const std::vector<DepositId>& depositIds, std::vector<TransactionOutputInformation>& selectedTransfers);

  void setSpendingTransactionToDeposits(TransactionId transactionId, const std::vector<DepositId>& depositIds);

  const Currency& m_currency;
  AccountKeys m_keys;
  WalletUserTransactionsCache& m_transactionsCache;
  uint64_t m_upperTransactionSizeLimit;

  bool m_isStoping;
  ITransfersContainer& m_transferDetails;

  // more sub-address containers for input selection
  struct SubAddressSource {
    AccountKeys keys;
    ITransfersContainer* container;
  };
  std::vector<SubAddressSource> m_subAddressSources;

  // Maps (transactionHash || outputInTransaction_LE32) → AccountKeys for sub-address outputs
  // Used so prepareKeyInputs can attach correct signing keys to each source entry
  std::map<std::array<uint8_t, 36>, AccountKeys> m_subAddressOutputKeys;

  INode& m_node; //used solely to get last known block height for calculateInterest
};

} /* namespace CryptoNote */
