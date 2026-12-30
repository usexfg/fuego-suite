// Copyright (c) 2012-2018 The CryptoNote developers
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2017-2022 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful- but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You are encouraged to redistribute it and/or modify it
// under the terms of the GNU General Public License v3 or later
// versions as published by the Free Software Foundation.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <array>
#include <istream>
#include <limits>
#include <ostream>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>
#include <list>
#include <boost/optional.hpp>
#include "CryptoNote.h"
#include "../src/CryptoNoteCore/CryptoNoteBasic.h"
#include "../src/crypto/subaddress.h"
#include "../src/Rpc/CoreRpcServerCommandsDefinitions.h"
#include "ITransfersContainer.h"
#include "IWallet.h"
#include "../src/CryptoNoteCore/SwapFunding.h"

namespace CryptoNote {

typedef size_t TransactionId;
typedef size_t TransferId;
typedef size_t DepositId;

struct WalletLegacyTransfer {
  std::string address;
  int64_t amount;
};

const TransactionId WALLET_LEGACY_INVALID_TRANSACTION_ID    = std::numeric_limits<TransactionId>::max();
const TransferId WALLET_LEGACY_INVALID_TRANSFER_ID          = std::numeric_limits<TransferId>::max();
const DepositId WALLET_LEGACY_INVALID_DEPOSIT_ID            = std::numeric_limits<DepositId>::max();
const uint32_t WALLET_LEGACY_UNCONFIRMED_TRANSACTION_HEIGHT = std::numeric_limits<uint32_t>::max();

enum class WalletLegacyTransactionState : uint8_t {
  Active,    // --> {Deleted}
  Deleted,   // --> {Active}

  Sending,   // --> {Active, Cancelled, Failed}
  Cancelled, // --> {}
  Failed     // --> {}
};

struct TransactionMessage {
  std::string message;
  std::string address;
};

struct WalletLegacyTransaction {
  TransferId       firstTransferId;
  size_t           transferCount;
  DepositId        firstDepositId;
  size_t           depositCount;
  int64_t          totalAmount;
  uint64_t         fee;
  uint64_t         sentTime;
  uint64_t         unlockTime;
  Crypto::Hash     hash;
  boost::optional<Crypto::SecretKey> secretKey = CryptoNote::NULL_SECRET_KEY;

  bool             isCoinbase;
  uint32_t         blockHeight;
  uint64_t         timestamp;
  std::string      extra;
  WalletLegacyTransactionState state;
  std::vector<std::string> messages;
};

using PaymentId = Crypto::Hash;
struct Payments {
  PaymentId paymentId;
  std::vector<WalletLegacyTransaction> transactions;
};

static_assert(std::is_move_constructible<Payments>::value, "Payments is not move constructible");

struct SwapNoteDestination {
  Crypto::PublicKey key;
  uint64_t amount;
};

class IWalletLegacyObserver {
public:
  virtual ~IWalletLegacyObserver() {}

  virtual void initCompleted(std::error_code result) {}
  virtual void saveCompleted(std::error_code result) {}
  virtual void synchronizationProgressUpdated(uint32_t current, uint32_t total) {}
  virtual void synchronizationCompleted(std::error_code result) {}
  virtual void actualBalanceUpdated(uint64_t actualBalance) {}
  virtual void pendingBalanceUpdated(uint64_t pendingBalance) {}
  virtual void actualDepositBalanceUpdated(uint64_t actualDepositBalance) {}
  virtual void pendingDepositBalanceUpdated(uint64_t pendingDepositBalance) {}
  virtual void actualInvestmentBalanceUpdated(uint64_t actualInvestmentBalance) {}
  virtual void pendingInvestmentBalanceUpdated(uint64_t pendingInvestmentBalance) {}
  virtual void actualHeatBalanceUpdated(uint64_t actualHeatBalance) {}
  virtual void pendingHeatBalanceUpdated(uint64_t pendingHeatBalance) {}
  virtual void externalTransactionCreated(TransactionId transactionId) {}
  virtual void sendTransactionCompleted(TransactionId transactionId, std::error_code result) {}
  virtual void transactionUpdated(TransactionId transactionId) {}
  virtual void depositsUpdated(const std::vector<DepositId>& depositIds) {}
  virtual void burnSecretCreated(const std::string& txHash) {}
  virtual void burnProofGenerated(const std::string& txHash) {}
  virtual void coldDepositSecretCreated(const std::string& txHash) {}
};

// Carries the fee a refused split would have needed.
struct SplitFeeAboveMaximum : std::system_error {
  SplitFeeAboveMaximum(std::error_code code, const std::string& what, uint64_t fee)
      : std::system_error(code, what), neededFee(fee) {}
  const uint64_t neededFee;
};

class IWalletLegacy {
public:
  virtual ~IWalletLegacy() {} ;
  virtual void addObserver(IWalletLegacyObserver* observer) = 0;
  virtual void removeObserver(IWalletLegacyObserver* observer) = 0;

  virtual void initAndGenerate(const std::string& password) = 0;
  virtual void initAndLoad(std::istream& source, const std::string& password) = 0;
  virtual void initWithKeys(const AccountKeys& accountKeys, const std::string& password) = 0;
  virtual void shutdown() = 0;
  virtual void reset() = 0;
  virtual bool checkWalletPassword(std::istream& source, const std::string& password) = 0;

  virtual void save(std::ostream& destination, bool saveDetailed = true, bool saveCache = true) = 0;

  virtual std::error_code changePassword(const std::string& oldPassword, const std::string& newPassword) = 0;

  virtual std::string getAddress() = 0;

  virtual uint64_t actualBalance() = 0;
  virtual uint64_t dustBalance() = 0;

  virtual uint64_t pendingBalance() = 0;
  virtual uint64_t actualDepositBalance() = 0;
  virtual uint64_t actualInvestmentBalance() = 0;
  virtual uint64_t actualHeatBalance() = 0;
  virtual uint64_t pendingDepositBalance() = 0;
  virtual uint64_t pendingInvestmentBalance() = 0;
  virtual uint64_t pendingHeatBalance() = 0;

  virtual size_t getTransactionCount() = 0;
  virtual size_t getTransferCount() = 0;
  virtual size_t getDepositCount() = 0;
  virtual size_t getNumUnlockedOutputs() = 0;
  virtual std::vector<TransactionOutputInformation> getUnspentOutputs() = 0;

  virtual TransactionId findTransactionByTransferId(TransferId transferId) = 0;
  virtual void getAccountKeys(AccountKeys& keys) = 0;
  virtual bool getTransaction(TransactionId transactionId, WalletLegacyTransaction& transaction) = 0;
  virtual bool getTransfer(TransferId transferId, WalletLegacyTransfer& transfer) = 0;
  virtual bool getDeposit(DepositId depositId, Deposit& deposit) = 0;
  virtual std::vector<Payments> getTransactionsByPaymentIds(const std::vector<PaymentId>& paymentIds) const = 0;
  virtual bool getTxProof(Crypto::Hash& txid, CryptoNote::AccountPublicAddress& address, bool isSubaddress, Crypto::SecretKey& tx_key, std::string& sig_str) = 0;
  virtual std::string getReserveProof(const uint64_t &reserve, const std::string &message) = 0;
  virtual Crypto::SecretKey getTxKey(Crypto::Hash& txid) = 0;
  virtual bool get_tx_key(Crypto::Hash& txid, Crypto::SecretKey& txSecretKey) = 0;
  virtual TransactionId sendTransaction(Crypto::SecretKey& transactionSK, const WalletLegacyTransfer& transfer, uint64_t fee, const std::string& extra = "", uint64_t mixIn = 0, uint64_t unlockTimestamp = 0, const std::vector<TransactionMessage>& messages = std::vector<TransactionMessage>(), uint64_t ttl = 0) = 0;
  // A `reserve` above 0 picks inputs that leave at least that much unselected.
  virtual TransactionId sendSwapNotes(Crypto::SecretKey& transactionSK, const std::vector<SwapNoteDestination>& notes, uint64_t fee, uint64_t mixIn,
                                      uint64_t reserve = 0) = 0;
  // One payment to the wallet itself, refused before anything is sent if its
  // network fee would exceed `maxFee` (SplitFeeAboveMaximum).
  virtual TransactionId sendSplit(Crypto::SecretKey& transactionSK, uint64_t amount, uint64_t maxFee, uint64_t mixIn) = 0;
  virtual SwapFundingOutputs swapFundingOutputs() = 0;
  // Sent, waiting or failed transactions of this wallet paying any of the keys.
  virtual std::vector<Crypto::Hash> transactionsPaying(const std::vector<Crypto::PublicKey>& keys) = 0;
  virtual TransactionId sendTransaction(Crypto::SecretKey& transactionSK, std::vector<WalletLegacyTransfer>& transfers, uint64_t fee, const std::string& extra = "", uint64_t mixIn = 0, uint64_t unlockTimestamp = 0, const std::vector<TransactionMessage>& messages = std::vector<TransactionMessage>(), uint64_t ttl = 0) = 0;
  virtual size_t estimateFusion(const uint64_t& threshold) = 0;
  virtual std::list<TransactionOutputInformation> selectFusionTransfersToSend(uint64_t threshold, size_t minInputCount, size_t maxInputCount) = 0;
  virtual TransactionId sendFusionTransaction(const std::list<TransactionOutputInformation>& fusionInputs, uint64_t fee, const std::string& extra = "", uint64_t mixIn = 0, uint64_t unlockTimestamp = 0) = 0;
  virtual TransactionId deposit(uint32_t term, uint64_t amount, uint64_t fee, uint64_t mixIn = 0) = 0;
   virtual TransactionId deposit(uint32_t term, uint64_t amount, uint64_t fee, const std::string& extra, uint64_t mixIn = 0) = 0;

  virtual TransactionId mintHeatV10(uint64_t xfgBurned, uint64_t heatMinted, uint64_t fee, uint64_t mixIn = 0) = 0;
  virtual TransactionId sendHeatV10(const AccountPublicAddress& recipient, uint64_t amount, uint64_t fee, uint64_t mixIn = 0, bool isSubaddress = false) = 0;
  virtual TransactionId ammSwapV10(uint8_t direction, uint64_t inputAmount, uint64_t outputAmount,
                                    uint64_t minOutput, uint64_t fee, uint64_t mixIn = 0) = 0;
  virtual TransactionId lpAddV10(uint64_t amountXfg, uint64_t amountHeat, uint64_t lpShares, uint64_t fee, uint64_t mixIn = 0) = 0;
  // Pays exactly payoutXfg and payoutHeat; each must not exceed what the shares withdraw at inclusion.
  virtual TransactionId lpRemoveV10(uint64_t lpShares, uint64_t payoutXfg, uint64_t payoutHeat, uint64_t fee, uint64_t mixIn = 0) = 0;
  virtual TransactionId heatDepositV10(uint64_t amount, uint32_t termEpochs, uint64_t bankingFee, uint64_t fee, uint64_t mixIn = 0) = 0;

  // v13 Orderbook
  virtual TransactionId placeOrderV13(uint8_t side, uint64_t amount, uint64_t price, uint32_t expiration, uint64_t fee, uint64_t mixIn = 0) = 0;
  // stopOnly: stop the order filling (TransactionExtraOrderCancel) and leave
  // its escrow and proceeds frozen for a later withdraw; otherwise withdraw.
  virtual TransactionId cancelOrderV13(const Crypto::Hash& orderId, uint64_t fee, uint64_t mixIn = 0, bool stopOnly = false) = 0;
  virtual TransactionId marketBuyV13(uint64_t xfgWanted, uint64_t maxHeatCost, uint64_t fee, uint64_t mixIn = 0) = 0;
  virtual TransactionId marketSellV13(uint64_t xfgToSell, uint64_t minHeatReceive, uint64_t fee, uint64_t mixIn = 0) = 0;

  virtual TransactionId withdrawDeposits(const std::vector<DepositId>& depositIds, uint64_t fee) = 0;
  virtual TransactionId donateToAuntPol(Crypto::SecretKey& transactionSK,
                                         uint64_t amount,
                                         uint64_t fee,
                                         uint64_t mixIn) = 0;
  virtual std::error_code cancelTransaction(size_t transferId) = 0;

  // AFK Adaptor Swaps
  virtual std::error_code create_afk_lock(uint64_t amount, uint32_t timeout_hours, uint8_t pair, std::string& lockId, std::string& adaptorPoint, std::string& preSig, std::string& hashLock) = 0;
  virtual std::error_code claim_afk_swap(const std::string& swapId, const std::string& secret_s, const std::string& target_chain, const std::string& fee_address, const std::string& payout_address, std::string& txHash) = 0;

  // True when a funsa subaddress output of the transaction was credited without its
  // Janus check, which a tracking (view-only) wallet cannot run.
  virtual bool hasUnverifiedSubaddressOutputs(const Crypto::Hash& transactionHash) = 0;

  // Sub-address support: subscribe the wallet scanner to this (major, minor) index.
  // Returns the encoded sub-address string. Idempotent.
  virtual std::string registerSubAddress(uint32_t major, uint32_t minor,
                                         uint8_t version = Crypto::SUBADDRESS_VERSION_V2) = 0;

};

}
