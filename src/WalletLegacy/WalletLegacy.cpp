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

#include "WalletLegacy.h"
#include "CryptoNoteCore/WalletOutputs.h"
#include "crypto/adaptor.h"
#include "SwapDaemon/SwapPairCatalog.h"

#include <algorithm>
#include <memory>
#include <sstream>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <numeric>
#include <string.h>
#include <time.h>
#include <openssl/sha.h>
#include "crypto/crypto.h"
#include "crypto/keccak.h"
#include <future>

#include "Common/Base58.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/SubaddressTxProof.h"
#include "Common/ShuffleGenerator.h"
#include "Logging/ConsoleLogger.h"
#include "WalletLegacy/WalletHelper.h"
#include "WalletLegacy/WalletOperations.h"
#include "WalletLegacy/WalletLegacySerialization.h"
#include "WalletLegacy/WalletLegacySerializer.h"
#include "WalletLegacy/WalletUtils.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "WalletLegacy/WalletLegacyEvent.h"
#include "WalletLegacy/WalletLegacy.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "crypto/SwapNote.h"

// Forward declarations
namespace CryptoNote {
  class WalletBurnDepositSecretCreatedEvent;
}

#include "CryptoNoteConfig.h"

using namespace Crypto;

namespace {

const uint64_t ACCOUN_CREATE_TIME_ACCURACY = 24 * 60 * 60;

void throwNotDefined() {
  throw std::runtime_error("The behavior is not defined!");
}

class ContextCounterHolder
{
public:
  ContextCounterHolder(CryptoNote::WalletAsyncContextCounter& shutdowner) : m_shutdowner(shutdowner) {}
  ~ContextCounterHolder() { m_shutdowner.delAsyncContext(); }

private:
  CryptoNote::WalletAsyncContextCounter& m_shutdowner;
};

template <typename F>
void runAtomic(std::mutex& mutex, F f) {
  std::unique_lock<std::mutex> lock(mutex);
  f();
}

class InitWaiter : public CryptoNote::IWalletLegacyObserver {
public:
  InitWaiter() : future(promise.get_future()) {}

  virtual void initCompleted(std::error_code result) override {
    promise.set_value(result);
  }

  std::error_code waitInit() {
    return future.get();
  }
private:
  std::promise<std::error_code> promise;
  std::future<std::error_code> future;
};


class SaveWaiter : public CryptoNote::IWalletLegacyObserver {
public:
  SaveWaiter() : future(promise.get_future()) {}

  virtual void saveCompleted(std::error_code result) override {
    promise.set_value(result);
  }

  std::error_code waitSave() {
    return future.get();
  }

private:
  std::promise<std::error_code> promise;
  std::future<std::error_code> future;
};

uint64_t calculateDepositsAmount(const std::vector<CryptoNote::TransactionOutputInformation>& transfers) {
  return std::accumulate(transfers.begin(), transfers.end(), static_cast<uint64_t>(0), [] (uint64_t sum, const CryptoNote::TransactionOutputInformation& deposit) {
    if (deposit.term % 64800 != 0)
    {
      return sum + deposit.amount;
    }
    else
    {
      return sum;
    }

  });
}

uint64_t calculateInvestmentsAmount(const std::vector<CryptoNote::TransactionOutputInformation>& transfers) {
  return std::accumulate(transfers.begin(), transfers.end(), static_cast<uint64_t>(0), [] (uint64_t sum, const CryptoNote::TransactionOutputInformation& deposit) {
    if (deposit.term % 64800 == 0)
    {
      return sum + deposit.amount;
    }
    else
    {
      return sum;
    }

  });
}

uint64_t calculateHeatAmount(const std::vector<CryptoNote::TransactionOutputInformation>& transfers) {
  return std::accumulate(transfers.begin(), transfers.end(), static_cast<uint64_t>(0),
    [](uint64_t sum, const CryptoNote::TransactionOutputInformation& output) {
      if (output.term == CryptoNote::parameters::HEAT_TERM)
        return sum + output.amount;
      return sum;
    });
}


} //namespace

namespace CryptoNote {

class SyncStarter : public CryptoNote::IWalletLegacyObserver {
public:
  SyncStarter(BlockchainSynchronizer& sync) : m_sync(sync) {}
  virtual ~SyncStarter() {}

  virtual void initCompleted(std::error_code result) override {
    if (!result) {
      m_sync.start();
    }
  }

  BlockchainSynchronizer& m_sync;
};

WalletLegacy::WalletLegacy(const CryptoNote::Currency& currency, INode& node, Logging::ILogger& loggerGroup) :
  m_state(NOT_INITIALIZED),
  m_currency(currency),
  m_node(node),
  m_loggerGroup(loggerGroup),
  m_isStopping(false),
  m_lastNotifiedActualBalance(0),
  m_lastNotifiedPendingBalance(0),
  m_lastNotifiedActualDepositBalance(0),
  m_lastNotifiedPendingDepositBalance(0),
  m_lastNotifiedActualInvestmentBalance(0),
  m_lastNotifiedPendingInvestmentBalance(0),
  m_blockchainSync(node, currency.genesisBlockHash()),
  m_transfersSync(currency, m_loggerGroup, m_blockchainSync, node),
  m_transferDetails(nullptr),
  m_transactionsCache(2 * m_currency.mempoolTxLiveTime()),
  m_sender(nullptr),
  m_onInitSyncStarter(new SyncStarter(m_blockchainSync)),
  m_pendingBurnAmount(0),
  m_hasPendingBurnSecret(false)
{
  addObserver(m_onInitSyncStarter.get());
}

WalletLegacy::~WalletLegacy() {
  removeObserver(m_onInitSyncStarter.get());

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    if (m_state != NOT_INITIALIZED) {
      // A wallet destroyed while it is still loading has no sender yet.
      if (m_sender) {
        m_sender->stop();
      }
      m_isStopping = true;
    }
  }

  m_blockchainSync.removeObserver(this);
  m_blockchainSync.stop();
  m_asyncContextCounter.waitAsyncContextsFinish();
  m_sender.reset();
}

void WalletLegacy::addObserver(IWalletLegacyObserver* observer) {
  m_observerManager.add(observer);
}

void WalletLegacy::removeObserver(IWalletLegacyObserver* observer) {
  m_observerManager.removeAndWait(observer);
}

void WalletLegacy::initAndGenerate(const std::string& password) {
  {
    std::unique_lock<std::mutex> stateLock(m_cacheMutex);

    if (m_state != NOT_INITIALIZED) {
      throw std::system_error(make_error_code(error::ALREADY_INITIALIZED));
    }

    m_account.generate();
    m_seedSlot = Seed26::SeedSlot();
    m_password = password;

    initSync();
  }

  m_observerManager.notify(&IWalletLegacyObserver::initCompleted, std::error_code());
}

void WalletLegacy::initWithKeys(const AccountKeys& accountKeys, const std::string& password) {
  {
    std::unique_lock<std::mutex> stateLock(m_cacheMutex);

    if (m_state != NOT_INITIALIZED) {
      throw std::system_error(make_error_code(error::ALREADY_INITIALIZED));
    }

    m_account.setAccountKeys(accountKeys);
    m_account.set_createtime(ACCOUN_CREATE_TIME_ACCURACY);
    m_seedSlot = Seed26::SeedSlot();
    m_password = password;

    initSync();
  }

  m_observerManager.notify(&IWalletLegacyObserver::initCompleted, std::error_code());
}

void WalletLegacy::initWithSeed26(const Seed26::SecretSeed& seed, const std::string& password, bool restoring) {
  {
    std::unique_lock<std::mutex> stateLock(m_cacheMutex);

    if (m_state != NOT_INITIALIZED) {
      throw std::system_error(make_error_code(error::ALREADY_INITIALIZED));
    }

    Seed26::DerivedKeys derived;
    if (!Seed26::deriveKeys(seed, derived)) {
      throw std::system_error(make_error_code(error::KEY_GENERATION_ERROR));
    }

    AccountKeys keys;
    keys.address.spendPublicKey = derived.spendPublicKey;
    keys.address.viewPublicKey = derived.viewPublicKey;
    keys.spendSecretKey = derived.spendSecretKey;
    keys.viewSecretKey = derived.viewSecretKey;

    m_account.setAccountKeys(keys);
    m_account.set_createtime(restoring ? ACCOUN_CREATE_TIME_ACCURACY : time(nullptr));
    m_seedSlot.seed = seed;
    m_seedSlot.present = true;
    m_password = password;

    initSync();
  }

  m_observerManager.notify(&IWalletLegacyObserver::initCompleted, std::error_code());
}

bool WalletLegacy::seed26Phrase(std::string& phrase) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  if (!m_seedSlot.present) {
    return false;
  }
  phrase = Seed26::encodePhrase(m_seedSlot.seed);
  return true;
}

void WalletLegacy::initAndLoad(std::istream& source, const std::string& password) {
  std::unique_lock<std::mutex> stateLock(m_cacheMutex);

  if (m_state != NOT_INITIALIZED) {
    throw std::system_error(make_error_code(error::ALREADY_INITIALIZED));
  }

  m_password = password;
  m_state = LOADING;

  m_asyncContextCounter.addAsyncContext();
  std::thread loader(&WalletLegacy::doLoad, this, std::ref(source));
  loader.detach();
}

void WalletLegacy::initSync() {
  AccountSubscription sub;
  sub.keys = reinterpret_cast<const AccountKeys&>(m_account.getAccountKeys());
  sub.transactionSpendableAge = CryptoNote::parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE;
  sub.syncStart.height = 0;
  sub.syncStart.timestamp = m_account.get_createtime() - ACCOUN_CREATE_TIME_ACCURACY;

  auto& subObject = m_transfersSync.addSubscription(sub);
  m_transferDetails = &subObject.getContainer();
  subObject.addObserver(this);

  m_sender.reset(new WalletTransactionSender(m_currency, m_transactionsCache, m_account.getAccountKeys(), *m_transferDetails, m_node));
  m_state = INITIALIZED;

  m_blockchainSync.addObserver(this);
}

void WalletLegacy::doLoad(std::istream& source) {
  ContextCounterHolder counterHolder(m_asyncContextCounter);
  try {
    std::unique_lock<std::mutex> lock(m_cacheMutex);

    std::string cache;
    WalletLegacySerializer serializer(m_account, m_transactionsCache, m_afkLockSecrets);
    serializer.attachSeedSlot(&m_seedSlot);
    serializer.deserialize(source, m_password, cache);

    initSync();

    try {
      if (!cache.empty()) {
        std::stringstream stream(cache);
        m_transfersSync.load(stream);
      }
    } catch (const std::exception&) {
      // ignore cache loading errors
    }

    // Re-subscribe sub-addresses that were registered before this load
    // (populated by fire_wallet's loadSubAddresses() calling registerSubAddress() after doLoad).
    // Sub-addresses registered after initSync are already subscribed
	// Read all output keys cache
    std::vector<TransactionOutputInformation> allTransfers;
    m_transferDetails->getOutputs(allTransfers, ITransfersContainer::IncludeAll);
    std::cout << "Loaded " + std::to_string(allTransfers.size()) + " known transfer(s)\r\n";
    for (auto& o : allTransfers) {
      if (o.type == TransactionTypes::OutputType::Key) {
        m_transfersSync.addPublicKeysSeen(m_account.getAccountKeys().address, o.transactionHash, o.outputKey);
      }
    }

  } catch (std::system_error& e) {
    runAtomic(m_cacheMutex, [this] () {this->m_state = WalletLegacy::NOT_INITIALIZED;} );
    m_observerManager.notify(&IWalletLegacyObserver::initCompleted, e.code());
    return;
  } catch (std::exception&) {
    runAtomic(m_cacheMutex, [this] () {this->m_state = WalletLegacy::NOT_INITIALIZED;} );
    m_observerManager.notify(&IWalletLegacyObserver::initCompleted, make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR));
    return;
  }

  m_observerManager.notify(&IWalletLegacyObserver::initCompleted, std::error_code());
}


void WalletLegacy::shutdown() {
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);

    if (m_isStopping)
      throwNotDefined();

    m_isStopping = true;

    if (m_state != INITIALIZED)
      throwNotDefined();

    m_sender->stop();
  }

  m_blockchainSync.removeObserver(this);
  m_blockchainSync.stop();
  m_asyncContextCounter.waitAsyncContextsFinish();

  m_sender.reset();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    m_isStopping = false;
    m_state = NOT_INITIALIZED;
    m_seedSlot = Seed26::SeedSlot();

    const auto& accountAddress = m_account.getAccountKeys().address;
    auto subObject = m_transfersSync.getSubscription(accountAddress);
    assert(subObject != nullptr);
    subObject->removeObserver(this);
    m_transfersSync.removeSubscription(accountAddress);
    m_transferDetails = nullptr;

    // Unsubscribe all registered sub-addresses.
    for (auto& sa : m_subAddresses) {
      auto saSubObject = m_transfersSync.getSubscription(sa.keys.address);
      if (saSubObject) {
        saSubObject->removeObserver(this);
        m_transfersSync.removeSubscription(sa.keys.address);
      }
    }
    m_subAddresses.clear();

    m_transactionsCache.reset();
    m_lastNotifiedActualBalance = 0;
    m_lastNotifiedPendingBalance = 0;
  }
}

void WalletLegacy::reset() {
  try {
    std::error_code saveError;
    std::stringstream ss;
    {
      SaveWaiter saveWaiter;
      WalletHelper::IWalletRemoveObserverGuard saveGuarantee(*this, saveWaiter);
      save(ss, false, false);
      saveError = saveWaiter.waitSave();
    }

    if (!saveError) {
      shutdown();
      InitWaiter initWaiter;
      WalletHelper::IWalletRemoveObserverGuard initGuarantee(*this, initWaiter);
      initAndLoad(ss, m_password);
      initWaiter.waitInit();
    }
  } catch (std::exception& e) {
    std::cout << "exception in reset: " << e.what() << std::endl;
  }
}

std::vector<Payments> WalletLegacy::getTransactionsByPaymentIds(const std::vector<PaymentId>& paymentIds) const {
  return m_transactionsCache.getTransactionsByPaymentIds(paymentIds);
}

void WalletLegacy::save(std::ostream& destination, bool saveDetailed, bool saveCache) {
  if(m_isStopping) {
    m_observerManager.notify(&IWalletLegacyObserver::saveCompleted, make_error_code(CryptoNote::error::OPERATION_CANCELLED));
    return;
  }

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);

    throwIf(m_state != INITIALIZED, CryptoNote::error::WRONG_STATE);

    m_state = SAVING;
  }

  m_asyncContextCounter.addAsyncContext();
  std::thread saver(&WalletLegacy::doSave, this, std::ref(destination), saveDetailed, saveCache);
  saver.detach();
}

void WalletLegacy::doSave(std::ostream& destination, bool saveDetailed, bool saveCache) {
  ContextCounterHolder counterHolder(m_asyncContextCounter);

  try {
    m_blockchainSync.stop();
    std::unique_lock<std::mutex> lock(m_cacheMutex);

    WalletLegacySerializer serializer(m_account, m_transactionsCache, m_afkLockSecrets);
    serializer.attachSeedSlot(&m_seedSlot);
    std::string cache;

    if (saveCache) {
      std::stringstream stream;
      m_transfersSync.save(stream);
      cache = stream.str();
    }

    serializer.serialize(destination, m_password, saveDetailed, cache);

    m_state = INITIALIZED;
    m_blockchainSync.start(); //XXX: start can throw. what to do in this case?
    }
  catch (std::system_error& e) {
    runAtomic(m_cacheMutex, [this] () {this->m_state = WalletLegacy::INITIALIZED;} );
    m_observerManager.notify(&IWalletLegacyObserver::saveCompleted, e.code());
    return;
  }
  catch (std::exception&) {
    runAtomic(m_cacheMutex, [this] () {this->m_state = WalletLegacy::INITIALIZED;} );
    m_observerManager.notify(&IWalletLegacyObserver::saveCompleted, make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR));
    return;
  }

  // Notify that save completed successfully, even if sync restart failed
  m_observerManager.notify(&IWalletLegacyObserver::saveCompleted, std::error_code());
}

std::error_code WalletLegacy::changePassword(const std::string& oldPassword, const std::string& newPassword) {
  std::unique_lock<std::mutex> passLock(m_cacheMutex);

  throwIfNotInitialised();

  if (m_password.compare(oldPassword))
    return make_error_code(CryptoNote::error::WRONG_PASSWORD);

  //we don't let the user change the password while saving
  m_password = newPassword;

  return std::error_code();
}

std::string WalletLegacy::getAddress() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_currency.accountAddressAsString(m_account);
}

uint64_t WalletLegacy::actualBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculateActualBalance();
}

uint64_t WalletLegacy::pendingBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculatePendingBalance();
}


SwapFundingOutputs WalletLegacy::swapFundingOutputs() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  SwapFundingOutputs result;
  const uint32_t height = m_node.getLastKnownBlockHeight() + 1;
  const uint64_t dust = xfgSelectionDustThreshold(m_currency, walletRulesVersion(m_currency, height));
  for (const auto& output : m_sender->unusedUnlockedOutputs(dust)) {
    result.spendable.push_back(output.amount);
  }

  std::vector<ITransfersContainer*> containers{m_transferDetails};
  for (const auto& sa : m_subAddresses) {
    containers.push_back(sa.container);
  }
  const uint32_t age = static_cast<uint32_t>(parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE);
  // Held back by its sender beyond the usual age: nothing a seller can wait for.
  uint64_t heldBack = 0;
  for (ITransfersContainer* container : containers) {
    std::vector<TransactionOutputInformation> outputs;
    container->getOutputs(outputs, ITransfersContainer::IncludeKeyNotUnlocked);
    for (const auto& output : outputs) {
      TransactionInformation info;
      const bool known = container->getTransactionInformation(output.transactionHash, info);
      const bool confirmed = known && info.blockHeight != WALLET_LEGACY_UNCONFIRMED_TRANSACTION_HEIGHT;
      const uint64_t usual = uint64_t(confirmed ? info.blockHeight : height) + age;
      const bool byHeight = known && info.unlockTime < parameters::CRYPTONOTE_MAX_BLOCK_NUMBER;
      if (byHeight ? info.unlockTime > usual + 1
                   : known && info.unlockTime > static_cast<uint64_t>(time(nullptr)) +
                                                    (age + 1) * m_currency.difficultyTarget()) {
        heldBack += output.amount;
        continue;
      }
      if (output.amount <= dust) continue;
      result.locked.push_back(output.amount);
      uint32_t wait = age + 1;
      if (confirmed) {
        const uint64_t opens = std::max<uint64_t>(usual, byHeight ? info.unlockTime : 0);
        wait = opens > height ? static_cast<uint32_t>(opens - height) : 1;
      }
      result.waitBlocks = std::max(result.waitBlocks, wait);
    }
  }
  const uint64_t pending = calculatePendingBalance();
  result.pendingTotal = pending > heldBack ? pending - heldBack : 0;
  result.unconfirmedChange = m_transactionsCache.unconfrimedOutsAmount() - m_transactionsCache.unconfirmedTransactionsAmount();
  if (result.unconfirmedChange != 0) {
    result.waitBlocks = std::max(result.waitBlocks, age + 1);
  }
  return result;
}

uint64_t WalletLegacy::actualDepositBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculateActualDepositBalance();
}

uint64_t WalletLegacy::actualInvestmentBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculateActualInvestmentBalance();
}

uint64_t WalletLegacy::pendingInvestmentBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculatePendingInvestmentBalance();
}

uint64_t WalletLegacy::pendingDepositBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculatePendingDepositBalance();
}

uint64_t WalletLegacy::actualHeatBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculateActualHeatBalance();
}

uint64_t WalletLegacy::pendingHeatBalance() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return calculatePendingHeatBalance();
}

size_t WalletLegacy::getTransactionCount() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.getTransactionCount();
}

size_t WalletLegacy::getTransferCount() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.getTransferCount();
}

size_t WalletLegacy::getDepositCount() {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.getDepositCount();
}

TransactionId WalletLegacy::findTransactionByTransferId(TransferId transferId) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.findTransactionByTransferId(transferId);
}

bool WalletLegacy::getTransaction(TransactionId transactionId, WalletLegacyTransaction& transaction) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.getTransaction(transactionId, transaction);
}

bool WalletLegacy::getTransfer(TransferId transferId, WalletLegacyTransfer& transfer) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.getTransfer(transferId, transfer);
}

bool WalletLegacy::getDeposit(DepositId depositId, Deposit& deposit) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  return m_transactionsCache.getDeposit(depositId, deposit);
}

size_t WalletLegacy::getNumUnlockedOutputs() {
  std::vector<TransactionOutputInformation> outputs;
  m_transferDetails->getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);
  return outputs.size();
}

std::vector<TransactionOutputInformation> WalletLegacy::getUnspentOutputs() {
  std::vector<TransactionOutputInformation> outputs;
  m_transferDetails->getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);
  return outputs;
}

TransactionId WalletLegacy::sendTransaction(Crypto::SecretKey& transactionSK,
                                            const WalletLegacyTransfer& transfer,
                                            uint64_t fee,
                                            const std::string& extra,
                                            uint64_t mixIn,
                                            uint64_t unlockTimestamp,
                                            const std::vector<TransactionMessage>& messages,
                                            uint64_t ttl) {
  std::vector<WalletLegacyTransfer> transfers;
  transfers.push_back(transfer);
  throwIfNotInitialised();

  return sendTransaction(transactionSK, transfers, fee, extra, mixIn, unlockTimestamp, messages, ttl);
}

TransactionId WalletLegacy::sendSwapNotes(Crypto::SecretKey& transactionSK, const std::vector<SwapNoteDestination>& notes,
                                          uint64_t fee, uint64_t mixIn, uint64_t reserve) {
  throwIfNotInitialised();
  const std::string refusal = swapNoteFundingRefusal(notes);
  if (!refusal.empty()) {
    throw std::system_error(make_error_code(error::WRONG_AMOUNT), refusal);
  }
  std::vector<Crypto::PublicKey> keys;
  std::vector<WalletLegacyTransfer> transfers;
  for (const SwapNoteDestination& note : notes) {
    WalletLegacyTransfer transfer;
    transfer.address = getAddress();
    transfer.amount = static_cast<int64_t>(note.amount);
    transfers.push_back(transfer);
    keys.push_back(note.key);
  }
  fee = std::max(fee, m_currency.minimumFee());

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeSendRequest(transactionSK, false, txId, events, transfers, fee, "", mixIn, 0,
                                        std::vector<TransactionMessage>(), 0, &keys, reserve);
    m_transactionsCache.rememberSwapNoteSend(txId, keys);
  }
  notifyClients(events);
  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

std::vector<Crypto::Hash> WalletLegacy::transactionsPaying(const std::vector<Crypto::PublicKey>& keys) {
  throwIfNotInitialised();
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  return m_transactionsCache.transactionsPaying(keys);
}

TransactionId WalletLegacy::sendSplit(Crypto::SecretKey& transactionSK, uint64_t amount, uint64_t maxFee,
                                      uint64_t mixIn) {
  throwIfNotInitialised();
  std::vector<WalletLegacyTransfer> transfers(1);
  transfers[0].address = getAddress();
  transfers[0].amount = static_cast<int64_t>(amount);

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeSendRequest(transactionSK, false, txId, events, transfers, m_currency.minimumFee(), "", mixIn,
                                        0, std::vector<TransactionMessage>(), 0, nullptr, 0, maxFee);
  }
  notifyClients(events);
  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

TransactionId WalletLegacy::sendTransaction(Crypto::SecretKey& transactionSK,
                                            std::vector<WalletLegacyTransfer>& transfers,
                                            uint64_t fee,
                                            const std::string& extra,
                                            uint64_t mixIn,
                                            uint64_t unlockTimestamp,
                                            const std::vector<TransactionMessage>& messages,
                                            uint64_t ttl)
                                            {

  /* ensure that it is not a self-destructive message, which will have a TTL > 0 */
  if (ttl == 0)
  {
    fee = std::max(fee, m_currency.minimumFee());
  }

  /* This is the logic that determins if it is an optimization transaction */
  bool optimize = false;
  if (transfers.empty())
  {
    CryptoNote::WalletLegacyTransfer transfer;
    transfer.address = getAddress();
    transfer.amount = 0;
    transfers.push_back(transfer);
    optimize = true;
    fee = m_currency.minimumFee();
  }

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  throwIfNotInitialised();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeSendRequest(transactionSK, optimize, txId, events, transfers, fee, extra, mixIn, unlockTimestamp, messages, ttl);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

size_t WalletLegacy::estimateFusion(const uint64_t& threshold) {
  size_t fusionReadyCount = 0;
  std::vector<TransactionOutputInformation> outputs;
  m_transferDetails->getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);
  std::array<size_t, std::numeric_limits<uint64_t>::digits10 + 1> bucketSizes;
  bucketSizes.fill(0);
  for (auto& out : outputs) {
    uint8_t powerOfTen = 0;
    assert(powerOfTen < std::numeric_limits<uint64_t>::digits10 + 1);
    bucketSizes[powerOfTen]++;
  }
  for (auto bucketSize : bucketSizes) {
    if (bucketSize >= m_currency.fusionTxMinInputCount()) {
      fusionReadyCount += bucketSize;
    }
  }
  return fusionReadyCount;
}

uint64_t WalletLegacy::getWalletMaximum()
{
  uint64_t foundMoney = 0;

  /** Get all the unlocked outputs from the wallet */
  std::vector<TransactionOutputInformation> outputs;
  m_transferDetails->getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);

  /** Split the inputs into buckets based on what power of ten they are in
     * (For example, [1, 2, 5, 7], [20, 50, 80, 80], [100, 600, 700]), though
     * we will ignore dust for the time being. */
  std::unordered_map<uint64_t, std::vector<TransactionOutputInformation>> buckets;

  for (const auto &walletAmount : outputs)
  {
    /** Use the number of digits to determine in which bucket they fit */
    int numberOfDigits = floor(log10(walletAmount.amount)) + 1;

    /** If the amount is larger than the current dust threshold
       * insert the amount into the correct bucket */
    if (walletAmount.amount > 1000)
    {
      buckets[numberOfDigits].push_back(walletAmount);
    }
  }

  while (!buckets.empty())
  {
    /* Take one element from each bucket, smallest first. */
    for (auto bucket = buckets.begin(); bucket != buckets.end();)
    {
      /* Bucket has been exhausted, remove from list */
      if (bucket->second.empty())
      {
        bucket = buckets.erase(bucket);
      }
      else
      {
        foundMoney += bucket->second.back().amount;

        /* Remove amount we just added */
        bucket->second.pop_back();
        bucket++;
      }
    }
  }

  return foundMoney;
}



std::list<TransactionOutputInformation> WalletLegacy::selectFusionTransfersToSend(uint64_t threshold, size_t minInputCount, size_t maxInputCount) {
  std::list<TransactionOutputInformation> selectedOutputs;
  std::vector<TransactionOutputInformation> outputs;
  std::vector<TransactionOutputInformation> allFusionReadyOuts;
  m_transferDetails->getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    outputs.erase(std::remove_if(outputs.begin(), outputs.end(),
                                 [this](const TransactionOutputInformation& out) { return m_transactionsCache.isUsed(out); }),
                  outputs.end());
  }
  std::array<size_t, std::numeric_limits<uint64_t>::digits10 + 1> bucketSizes;
  bucketSizes.fill(0);
  for (auto& out : outputs) {
    uint8_t powerOfTen = 0;
    allFusionReadyOuts.push_back(std::move(out));
    assert(powerOfTen < std::numeric_limits<uint64_t>::digits10 + 1);
    bucketSizes[powerOfTen]++;
  }

  //now, pick the bucket
  std::vector<uint8_t> bucketNumbers(bucketSizes.size());
  std::iota(bucketNumbers.begin(), bucketNumbers.end(), 0);
  std::shuffle(bucketNumbers.begin(), bucketNumbers.end(), std::default_random_engine{ Crypto::rand<std::default_random_engine::result_type>() });
  size_t bucketNumberIndex = 0;
  for (; bucketNumberIndex < bucketNumbers.size(); ++bucketNumberIndex) {
	  if (bucketSizes[bucketNumbers[bucketNumberIndex]] >= minInputCount) {
		  break;
	  }
  }

  if (bucketNumberIndex == bucketNumbers.size()) {
	  return {};
  }

  size_t selectedBucket = bucketNumbers[bucketNumberIndex];
  assert(selectedBucket < std::numeric_limits<uint64_t>::digits10 + 1);
  assert(bucketSizes[selectedBucket] >= minInputCount);
  uint64_t lowerBound = 1;
  for (size_t i = 0; i < selectedBucket; ++i) {
	  lowerBound *= 10;
  }

  uint64_t upperBound = selectedBucket == std::numeric_limits<uint64_t>::digits10 ? UINT64_MAX : lowerBound * 10;
  std::vector<TransactionOutputInformation> selectedOuts;
  selectedOuts.reserve(bucketSizes[selectedBucket]);
  for (size_t outIndex = 0; outIndex < allFusionReadyOuts.size(); ++outIndex) {
	  if (allFusionReadyOuts[outIndex].amount >= lowerBound && allFusionReadyOuts[outIndex].amount < upperBound) {
		  selectedOuts.push_back(std::move(allFusionReadyOuts[outIndex]));
	  }
  }

  assert(selectedOuts.size() >= minInputCount);

  auto outputsSortingFunction = [](const TransactionOutputInformation& l, const TransactionOutputInformation& r) { return l.amount < r.amount; };
  if (selectedOuts.size() <= maxInputCount) {
	  std::sort(selectedOuts.begin(), selectedOuts.end(), outputsSortingFunction);
	  std::copy(selectedOuts.begin(), selectedOuts.end(), std::back_inserter(selectedOutputs));
	  return selectedOutputs;
  }

  ShuffleGenerator<size_t, Crypto::random_engine<size_t>> generator(selectedOuts.size());
  std::vector<TransactionOutputInformation> trimmedSelectedOuts;
  trimmedSelectedOuts.reserve(maxInputCount);
  for (size_t i = 0; i < maxInputCount; ++i) {
	  trimmedSelectedOuts.push_back(std::move(selectedOuts[generator()]));
  }

  std::sort(trimmedSelectedOuts.begin(), trimmedSelectedOuts.end(), outputsSortingFunction);
  std::copy(trimmedSelectedOuts.begin(), trimmedSelectedOuts.end(), std::back_inserter(selectedOutputs));
  return selectedOutputs;
}

TransactionId WalletLegacy::sendFusionTransaction(const std::list<TransactionOutputInformation>& fusionInputs, uint64_t fee, const std::string& extra, uint64_t mixIn, uint64_t unlockTimestamp) {
  TransactionId txId = 0;
  std::shared_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  throwIfNotInitialised();
  std::vector<WalletLegacyTransfer> transfers;
  WalletLegacyTransfer destination;
  destination.amount = 0;

  /* For transaction pool differentiation, fusion and optimization should be 50 X */
  fee = m_currency.minimumFee();

  for (auto& out : fusionInputs) {
    destination.amount += out.amount;
  }
  destination.address = getAddress();
  transfers.push_back(destination);

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeSendFusionRequest(txId, events, transfers, fusionInputs, fee, extra, 0, unlockTimestamp);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::deposit(uint32_t term, uint64_t amount, uint64_t fee, uint64_t mixIn) {
  return deposit(term, amount, fee, "", mixIn);
}

TransactionId WalletLegacy::deposit(uint32_t term, uint64_t amount, uint64_t fee, const std::string& extra, uint64_t mixIn) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee(); // BMV10+: 8 Kħ (0.0008 XFG), BMV8+: 80 Kħ (0.008 XFG)

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeDepositRequest(txId, events, term, amount, fee, extra, mixIn);

    if (request != nullptr) {
      pushBalanceUpdatedEvents(events);
    }
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::mintHeatV10(uint64_t xfgBurned, uint64_t heatMinted, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeHeatMintV10Request(txId, events, xfgBurned, heatMinted, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::sendHeatV10(const AccountPublicAddress& recipient, uint64_t amount, uint64_t fee, uint64_t mixIn, bool isSubaddress) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeHeatTransferV10Request(txId, events, recipient, amount, fee, mixIn, isSubaddress);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::placeOrderV13(uint8_t side, uint64_t amount, uint64_t price, uint32_t expiration, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();
  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  fee = m_currency.minimumFee();
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    const uint32_t nextHeight = m_node.getLastKnownBlockHeight() + 1;
    expiration = limitOrderExpiryFor(expiration, nextHeight);
    if (amount < limitOrderMinAmount(side) || !limitOrderExpiryValid(expiration, nextHeight)) {
      throw std::system_error(make_error_code(error::WRONG_PARAMETERS));
    }
    request = m_sender->makePlaceOrderV13Request(txId, events, side, amount, price, expiration, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }
  notifyClients(events);
  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

INode::LimitDepositRpcEntry WalletLegacy::findLimitOrder(const Crypto::Hash& orderId) {
  std::vector<INode::LimitDepositRpcEntry> deposits;
  const std::error_code lookupError = m_node.getLimitDeposits(deposits);
  if (lookupError) {
    throw std::system_error(lookupError, "Unable to resolve limit order owner");
  }
  const std::string orderIdHex = Common::podToHex(orderId);
  for (const auto& deposit : deposits) {
    if (deposit.order_id == orderIdHex) {
      return deposit;
    }
  }
  throw std::system_error(make_error_code(error::WRONG_PARAMETERS), "Limit order does not exist");
}

TransactionId WalletLegacy::cancelOrderV13(const Crypto::Hash& orderId, uint64_t fee, uint64_t mixIn, bool stopOnly) {
  throwIfNotInitialised();
  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  fee = m_currency.minimumFee();
  const INode::LimitDepositRpcEntry order = findLimitOrder(orderId);
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeCancelOrderV13Request(txId, events, orderId, order, fee, mixIn, stopOnly);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }
  notifyClients(events);
  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

TransactionId WalletLegacy::marketBuyV13(uint64_t xfgWanted, uint64_t maxHeatCost, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();
  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  fee = m_currency.minimumFee();
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeMarketBuyV13Request(txId, events, xfgWanted, maxHeatCost, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }
  notifyClients(events);
  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

TransactionId WalletLegacy::marketSellV13(uint64_t xfgToSell, uint64_t minHeatReceive, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();
  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  fee = m_currency.minimumFee();
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeMarketSellV13Request(txId, events, xfgToSell, minHeatReceive, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }
  notifyClients(events);
  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
  return txId;
}

TransactionId WalletLegacy::ammSwapV10(uint8_t direction, uint64_t inputAmount, uint64_t outputAmount,
                                        uint64_t minOutput, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeAmmSwapV10Request(txId, events, direction, inputAmount, outputAmount, minOutput, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::lpAddV10(uint64_t amountXfg, uint64_t amountHeat, uint64_t lpShares, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeLpAddV10Request(txId, events, amountXfg, amountHeat, lpShares, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::lpRemoveV10(uint64_t lpShares, uint64_t payoutXfg, uint64_t payoutHeat, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeLpRemoveV10Request(txId, events, lpShares, payoutXfg, payoutHeat, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::heatDepositV10(uint64_t amount, uint32_t termEpochs, uint64_t bankingFee, uint64_t fee, uint64_t mixIn) {
  throwIfNotInitialised();

  const uint32_t nextHeight = m_node.getLastKnownBlockHeight() + 1;
  if (m_currency.blockMajorVersionAtHeight(nextHeight) < BLOCK_MAJOR_VERSION_12) {
    throw std::system_error(make_error_code(error::WRONG_STATE),
        "HEAT CDs activate at block " + std::to_string(m_currency.upgradeHeight(BLOCK_MAJOR_VERSION_12) + 1) +
        " (next block " + std::to_string(nextHeight) + ")");
  }

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee();

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeHeatDepositV10Request(txId, events, amount, termEpochs, bankingFee, fee, mixIn);
    if (request != nullptr) pushBalanceUpdatedEvents(events);
  }

  notifyClients(events);

  if (request) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

TransactionId WalletLegacy::donateToAuntPol(Crypto::SecretKey&, uint64_t, uint64_t, uint64_t) {
  throwIfNotInitialised();
  throw std::runtime_error("XFG donations to AuntPoL are refused from v11; pay XFG with the AuntPoL fee (walletd pay_auntpol_fee, SimpleWallet auntpol_fee)");
}

TransactionId WalletLegacy::withdrawDeposits(const std::vector<DepositId>& depositIds, uint64_t fee) {
  throwIfNotInitialised();

  TransactionId txId = 0;
  std::unique_ptr<WalletRequest> request;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  fee = m_currency.minimumFee(); // BMV10+: 8 Kħ (0.0008 XFG)

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    request = m_sender->makeWithdrawDepositRequest(txId, events, depositIds, fee);

    if (request != nullptr) {
      pushBalanceUpdatedEvents(events);
    }
  }

  notifyClients(events);

  if (request != nullptr) {
    m_asyncContextCounter.addAsyncContext();
    request->perform(m_node, std::bind(&WalletLegacy::sendTransactionCallback, this, std::placeholders::_1, std::placeholders::_2));
  }

  return txId;
}

// REMOVED: withdrawLegacyBond — no bond claims exist (0xCB/0xCC retired).

/* go through all unlocked outputs and return a total of
  everything below the dust threshold */
uint64_t WalletLegacy::dustBalance()
{
	std::unique_lock<std::mutex> lock(m_cacheMutex);
	throwIfNotInitialised();
	std::vector<TransactionOutputInformation> outputs;
	m_transferDetails->getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);
	uint64_t money = 0;
	for (size_t i = 0; i < outputs.size(); ++i)
  {
		const auto& out = outputs[i];
		if (!m_transactionsCache.isUsed(out))
    {
			if (out.amount < m_currency.defaultDustThreshold())
      {
				money += out.amount;
			}
		}
	}
	return money;
}


void WalletLegacy::sendTransactionCallback(WalletRequest::Callback callback, std::error_code ec) {
  ContextCounterHolder counterHolder(m_asyncContextCounter);
  std::deque<std::unique_ptr<WalletLegacyEvent> > events;

  std::unique_ptr<WalletRequest> nextRequest;
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    callback(events, nextRequest, ec);

    auto actualDepositBalanceUpdated = getActualDepositBalanceChangedEvent();
    if (actualDepositBalanceUpdated) {
      events.push_back(std::move(actualDepositBalanceUpdated));
    }

    auto pendingDepositBalanceUpdated = getPendingDepositBalanceChangedEvent();
    if (pendingDepositBalanceUpdated) {
      events.push_back(std::move(pendingDepositBalanceUpdated));
    }
  }

  notifyClients(events);

  if (nextRequest) {
    m_asyncContextCounter.addAsyncContext();
    nextRequest->perform(m_node, std::bind(&WalletLegacy::synchronizationCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
}

void WalletLegacy::synchronizationCallback(WalletRequest::Callback callback, std::error_code ec) {
  ContextCounterHolder counterHolder(m_asyncContextCounter);

  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  std::unique_ptr<WalletRequest> nextRequest;
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    callback(events, nextRequest, ec);
  }

  notifyClients(events);

  if (nextRequest) {
    m_asyncContextCounter.addAsyncContext();
    nextRequest->perform(m_node, std::bind(&WalletLegacy::synchronizationCallback, this, std::placeholders::_1, std::placeholders::_2));
  }
}

std::error_code WalletLegacy::cancelTransaction(size_t transactionId) {
  return make_error_code(CryptoNote::error::TX_CANCEL_IMPOSSIBLE);
}

void WalletLegacy::synchronizationProgressUpdated(uint32_t current, uint32_t total) {
  auto deletedTransactions = deleteOutdatedUnconfirmedTransactions();

  // forward notification
  m_observerManager.notify(&IWalletLegacyObserver::synchronizationProgressUpdated, current, total);

  for (auto transactionId: deletedTransactions) {
    m_observerManager.notify(&IWalletLegacyObserver::transactionUpdated, transactionId);
  }

  // check if balance has changed and notify client
  notifyIfBalanceChanged();
}

void WalletLegacy::synchronizationCompleted(std::error_code result) {
  if (result != std::make_error_code(std::errc::interrupted)) {
    m_observerManager.notify(&IWalletLegacyObserver::synchronizationCompleted, result);
  }

  if (result) {
    return;
  }

  auto deletedTransactions = deleteOutdatedUnconfirmedTransactions();
  std::for_each(deletedTransactions.begin(), deletedTransactions.end(), [&] (TransactionId transactionId) {
    m_observerManager.notify(&IWalletLegacyObserver::transactionUpdated, transactionId);
  });

  notifyIfBalanceChanged();
}

void WalletLegacy::onTransactionUpdated(ITransfersSubscription* object, const Hash& transactionHash) {
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  // Aggregate balance across ALL containers (primary + sub-addresses).
  // A cross-container spend (e.g. subaddress input → primary change output)
  // fires onTransactionUpdated once per container.  Each container only sees
  // its own inputs/outputs, so a single-container view gives a wrong net.
  // We query every container for this txHash and sum up.
  TransactionInformation txInfo;
  bool haveTxInfo = false;
  uint64_t totalIn = 0;
  uint64_t totalOut = 0;
  std::vector<TransactionOutputInformation> allDepositOuts;
  std::vector<TransactionOutputInformation> allSpentDeposits;

  auto queryContainer = [&](ITransfersContainer& c) {
    TransactionInformation ti;
    uint64_t cIn = 0, cOut = 0;
    if (c.getTransactionInformation(transactionHash, ti, &cIn, &cOut)) {
      if (!haveTxInfo) { txInfo = ti; haveTxInfo = true; }
      totalIn  += cIn;
      totalOut += cOut;
      auto deps = c.getTransactionOutputs(transactionHash, ITransfersContainer::IncludeTypeDeposit | ITransfersContainer::IncludeTypeHeat |
                                                           ITransfersContainer::IncludeStateAll);
      allDepositOuts.insert(allDepositOuts.end(), deps.begin(), deps.end());
      auto spent = c.getTransactionInputs(transactionHash, ITransfersContainer::IncludeTypeDeposit | ITransfersContainer::IncludeTypeHeat);
      allSpentDeposits.insert(allSpentDeposits.end(), spent.begin(), spent.end());
    }
  };

  // Primary container
  if (m_transferDetails) {
    queryContainer(*m_transferDetails);
  }
  // Sub-address containers
  for (const auto& sa : m_subAddresses) {
    if (sa.container) {
      queryContainer(*sa.container);
    }
  }

  if (haveTxInfo) {
    std::unique_lock<std::mutex> lock(m_cacheMutex);

    int64_t txBalance = static_cast<int64_t>(totalOut) - static_cast<int64_t>(totalIn);
    events = m_transactionsCache.onTransactionUpdated(txInfo, txBalance, allDepositOuts, allSpentDeposits, m_currency);

    auto actualDepositBalanceChangedEvent = getActualDepositBalanceChangedEvent();
    auto pendingDepositBalanceChangedEvent = getPendingDepositBalanceChangedEvent();

    if (actualDepositBalanceChangedEvent) {
      events.push_back(std::move(actualDepositBalanceChangedEvent));
    }

    if (pendingDepositBalanceChangedEvent) {
      events.push_back(std::move(pendingDepositBalanceChangedEvent));
    }

  }

  notifyClients(events);
}

void WalletLegacy::onTransactionDeleted(ITransfersSubscription* object, const Hash& transactionHash) {
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;

  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    events = m_transactionsCache.onTransactionDeleted(transactionHash);

    std::unique_ptr<WalletLegacyEvent> actualDepositBalanceUpdated = getActualDepositBalanceChangedEvent();
    if (actualDepositBalanceUpdated) {
      events.push_back(std::move(actualDepositBalanceUpdated));
    }

    std::unique_ptr<WalletLegacyEvent> pendingDepositBalanceUpdated = getPendingDepositBalanceChangedEvent();
    if (pendingDepositBalanceUpdated) {
      events.push_back(std::move(pendingDepositBalanceUpdated));
    }
  }

  notifyClients(events);
}

void WalletLegacy::onTransfersUnlocked(ITransfersSubscription* object, const std::vector<TransactionOutputInformation>& unlockedTransfers) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  auto unlockedDeposits = m_transactionsCache.unlockDeposits(unlockedTransfers);
  lock.unlock();

  if (!unlockedDeposits.empty()) {
    m_observerManager.notify(&IWalletLegacyObserver::depositsUpdated, unlockedDeposits);

    notifyIfDepositBalanceChanged();
    notifyIfInvestmentBalanceChanged();
    notifyIfHeatBalanceChanged();
  }
}

void WalletLegacy::onTransfersLocked(ITransfersSubscription* object, const std::vector<TransactionOutputInformation>& lockedTransfers) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  auto lockedDeposits = m_transactionsCache.lockDeposits(lockedTransfers);
  lock.unlock();

  if (!lockedDeposits.empty()) {
    m_observerManager.notify(&IWalletLegacyObserver::depositsUpdated, lockedDeposits);

    notifyIfDepositBalanceChanged();
    notifyIfInvestmentBalanceChanged();
    notifyIfHeatBalanceChanged();
  }
}

void WalletLegacy::throwIfNotInitialised() {
  if (m_state == NOT_INITIALIZED || m_state == LOADING) {
    throw std::system_error(make_error_code(CryptoNote::error::NOT_INITIALIZED));
  }
  assert(m_transferDetails);
}

void WalletLegacy::notifyClients(std::deque<std::unique_ptr<WalletLegacyEvent>>& events) {
  while (!events.empty()) {
    std::unique_ptr<WalletLegacyEvent>& event = events.front();
    event->process(this);
    event->notify(m_observerManager);
    events.pop_front();
  }
}

void WalletLegacy::notifyIfBalanceChanged() {
  auto actual = actualBalance();
  auto prevActual = m_lastNotifiedActualBalance.exchange(actual);

  if (prevActual != actual) {
    m_observerManager.notify(&IWalletLegacyObserver::actualBalanceUpdated, actual);
  }

  auto pending = pendingBalance();
  auto prevPending = m_lastNotifiedPendingBalance.exchange(pending);

  if (prevPending != pending) {
    m_observerManager.notify(&IWalletLegacyObserver::pendingBalanceUpdated, pending);
  }

}

void WalletLegacy::notifyIfDepositBalanceChanged() {
  std::unique_ptr<WalletLegacyEvent> actualEvent = getActualDepositBalanceChangedEvent();
  std::unique_ptr<WalletLegacyEvent> pendingEvent = getPendingDepositBalanceChangedEvent();

  if (actualEvent) {
    actualEvent->notify(m_observerManager);
  }

  if (pendingEvent) {
    pendingEvent->notify(m_observerManager);
  }
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getActualDepositBalanceChangedEvent() {
  auto actual = calculateActualDepositBalance();
  auto prevActual = m_lastNotifiedActualDepositBalance.exchange(actual);

  std::unique_ptr<WalletLegacyEvent> event;

  if (actual != prevActual) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletActualDepositBalanceUpdatedEvent(actual));
  }

  return event;
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getPendingDepositBalanceChangedEvent() {
  auto pending = calculatePendingDepositBalance();
  auto prevPending = m_lastNotifiedPendingDepositBalance.exchange(pending);

  std::unique_ptr<WalletLegacyEvent> event;

  if (pending != prevPending) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletPendingDepositBalanceUpdatedEvent(pending));
  }

  return event;
}

void WalletLegacy::notifyIfInvestmentBalanceChanged() {
  std::unique_ptr<WalletLegacyEvent> actualEvent = getActualInvestmentBalanceChangedEvent();
  std::unique_ptr<WalletLegacyEvent> pendingEvent = getPendingInvestmentBalanceChangedEvent();

  if (actualEvent) {
    actualEvent->notify(m_observerManager);
  }

  if (pendingEvent) {
    pendingEvent->notify(m_observerManager);
  }
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getActualInvestmentBalanceChangedEvent() {
  auto actual = calculateActualInvestmentBalance();
  auto prevActual = m_lastNotifiedActualInvestmentBalance.exchange(actual);

  std::unique_ptr<WalletLegacyEvent> event;

  if (actual != prevActual) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletActualInvestmentBalanceUpdatedEvent(actual));
  }

  return event;
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getPendingInvestmentBalanceChangedEvent() {
  auto pending = calculatePendingInvestmentBalance();
  auto prevPending = m_lastNotifiedPendingInvestmentBalance.exchange(pending);

  std::unique_ptr<WalletLegacyEvent> event;

  if (pending != prevPending) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletPendingInvestmentBalanceUpdatedEvent(pending));
  }

  return event;
}















void WalletLegacy::notifyIfHeatBalanceChanged() {
  auto actualHeatEvent = getActualHeatBalanceChangedEvent();
  if (actualHeatEvent) {
    actualHeatEvent->notify(m_observerManager);
  }
  auto pendingHeatEvent = getPendingHeatBalanceChangedEvent();
  if (pendingHeatEvent) {
    pendingHeatEvent->notify(m_observerManager);
  }
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getActualHeatBalanceChangedEvent() {
  auto actual = calculateActualHeatBalance();
  auto prevActual = m_lastNotifiedActualHeatBalance.exchange(actual);

  std::unique_ptr<WalletLegacyEvent> event;

  if (actual != prevActual) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletActualHeatBalanceUpdatedEvent(actual));
  }

  return event;
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getPendingHeatBalanceChangedEvent() {
  auto pending = calculatePendingHeatBalance();
  auto prevPending = m_lastNotifiedPendingHeatBalance.exchange(pending);

  std::unique_ptr<WalletLegacyEvent> event;

  if (pending != prevPending) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletPendingHeatBalanceUpdatedEvent(pending));
  }

  return event;
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getActualBalanceChangedEvent() {
  auto actual = calculateActualBalance();
  auto prevActual = m_lastNotifiedActualBalance.exchange(actual);

  std::unique_ptr<WalletLegacyEvent> event;

  if (actual != prevActual) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletActualBalanceUpdatedEvent(actual));
  }

  return event;
}

std::unique_ptr<WalletLegacyEvent> WalletLegacy::getPendingBalanceChangedEvent() {
  auto pending = calculatePendingBalance();
  auto prevPending = m_lastNotifiedPendingBalance.exchange(pending);

  std::unique_ptr<WalletLegacyEvent> event;

  if (pending != prevPending) {
    event = std::unique_ptr<WalletLegacyEvent>(new WalletPendingBalanceUpdatedEvent(pending));
  }

  return event;
}

void WalletLegacy::getAccountKeys(AccountKeys& keys) {
  if (m_state == NOT_INITIALIZED) {
    throw std::system_error(make_error_code(CryptoNote::error::NOT_INITIALIZED));
  }

  keys = m_account.getAccountKeys();
}

std::string WalletLegacy::registerSubAddress(uint32_t major, uint32_t minor, uint8_t version) {
  throwIfNotInitialised();

  if (major == 0 && minor == 0) {
    throw std::runtime_error("Sub-address index (0,0) is reserved for the primary address");
  }

  if (version != Crypto::SUBADDRESS_VERSION_V1 && version != Crypto::SUBADDRESS_VERSION_V2) {
    throw std::runtime_error("Unsupported sub-address version");
  }

  // Idempotent: if already registered, return cached address string.
  {
    std::unique_lock<std::mutex> lock(m_cacheMutex);
    for (const auto& sa : m_subAddresses) {
      if (sa.major == major && sa.minor == minor) {
        return publishedSubAddressString(sa.keys.address.spendPublicKey, sa.publishedViewPublicKey, sa.version);
      }
    }
  }

  const AccountKeys& master = m_account.getAccountKeys();
  Crypto::SubAddressKeys subKeys = version == Crypto::SUBADDRESS_VERSION_V2
      ? Crypto::deriveSubAddressKeysV2(
            master.viewSecretKey,
            master.address.spendPublicKey,
            &master.spendSecretKey,
            major, minor)
      : Crypto::deriveSubAddressKeys(
            master.viewSecretKey,
            master.address.spendPublicKey,
            &master.spendSecretKey,
            major, minor);

  // Build AccountKeys for this sub-address.
  // Subscribed under the master view key so one consumer scans every address once;
  // the subaddress view key C only appears in the published address.
  AccountKeys subAccountKeys;
  subAccountKeys.address.spendPublicKey = subKeys.spendPublicKey;
  subAccountKeys.address.viewPublicKey  = master.address.viewPublicKey;
  subAccountKeys.spendSecretKey         = subKeys.hasSpendSecretKey ? subKeys.spendSecretKey : NULL_SECRET_KEY;
  subAccountKeys.viewSecretKey          = master.viewSecretKey;

  AccountSubscription sub;
  sub.keys = subAccountKeys;
  sub.janusCheckRequired = version == Crypto::SUBADDRESS_VERSION_V2;
  sub.transactionSpendableAge = CryptoNote::parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE;
  sub.syncStart.height = 0;
  sub.syncStart.timestamp = m_account.get_createtime() - ACCOUN_CREATE_TIME_ACCURACY;

  // Stop blockchain synchronizer before adding subscription
  m_blockchainSync.stop();

  try {
    auto& subObject = m_transfersSync.addSubscription(sub);
    ITransfersContainer* container = &subObject.getContainer();
    subObject.addObserver(this);

    SubAddressEntry entry;
    entry.major     = major;
    entry.minor     = minor;
    entry.keys      = subAccountKeys;
    entry.container = container;
    entry.version   = version;
    entry.publishedViewPublicKey = subKeys.viewPublicKey;
    {
      std::unique_lock<std::mutex> lock(m_cacheMutex);
      m_subAddresses.push_back(entry);
      if (m_sender) {
        m_sender->addSubAddress(subAccountKeys, *container);
      }
    }

    m_blockchainSync.start(); //XXX: start can throw. what to do in this case?
    return publishedSubAddressString(subKeys.spendPublicKey, subKeys.viewPublicKey, version);
  } catch (...) {
    // Ensure we restart the synchronizer even on error
    m_blockchainSync.start();
    throw;
  }
}

bool WalletLegacy::hasUnverifiedSubaddressOutputs(const Crypto::Hash& transactionHash) {
  for (const auto& sa : m_subAddresses) {
    if (sa.version != Crypto::SUBADDRESS_VERSION_V2 || sa.container == nullptr) {
      continue;
    }
    for (const auto& output : sa.container->getTransactionOutputs(transactionHash, ITransfersContainer::IncludeAll)) {
      if (output.janusUnverified) {
        return true;
      }
    }
  }
  return false;
}

std::string WalletLegacy::publishedSubAddressString(const Crypto::PublicKey& spendPublicKey,
                                                    const Crypto::PublicKey& viewPublicKey,
                                                    uint8_t version) const {
  const AccountPublicAddress address{spendPublicKey, viewPublicKey};
  return version == Crypto::SUBADDRESS_VERSION_V2 ? m_currency.subAddressAsString(address)
                                                  : m_currency.accountAddressAsString(address);
}

bool WalletLegacy::isTrackingWallet() {
  AccountKeys keys;
  getAccountKeys(keys);
  return keys.spendSecretKey == boost::value_initialized<Crypto::SecretKey>();
}


std::vector<TransactionId> WalletLegacy::deleteOutdatedUnconfirmedTransactions() {
  std::lock_guard<std::mutex> lock(m_cacheMutex);
  return m_transactionsCache.deleteOutdatedTransactions();
}

uint64_t WalletLegacy::calculateActualDepositBalance() {
  std::vector<TransactionOutputInformation> transfers;
  m_transferDetails->getOutputs(transfers, ITransfersContainer::IncludeTypeDeposit | ITransfersContainer::IncludeStateUnlocked);
  return calculateDepositsAmount(transfers) - m_transactionsCache.countUnconfirmedSpentDepositsTotalAmount();
}

uint64_t WalletLegacy::calculateActualInvestmentBalance() {
  std::vector<TransactionOutputInformation> transfers;
  m_transferDetails->getOutputs(transfers, ITransfersContainer::IncludeTypeDeposit | ITransfersContainer::IncludeStateUnlocked);
  return calculateInvestmentsAmount(transfers);
}

uint64_t WalletLegacy::calculatePendingDepositBalance() {
  std::vector<TransactionOutputInformation> transfers;
  m_transferDetails->getOutputs(transfers, ITransfersContainer::IncludeTypeDeposit
                                | ITransfersContainer::IncludeStateLocked
                                | ITransfersContainer::IncludeStateSoftLocked);
  return calculateDepositsAmount(transfers);
}

uint64_t WalletLegacy::calculatePendingInvestmentBalance() {
  std::vector<TransactionOutputInformation> transfers;
  m_transferDetails->getOutputs(transfers, ITransfersContainer::IncludeTypeDeposit
                                | ITransfersContainer::IncludeStateLocked
                                | ITransfersContainer::IncludeStateSoftLocked);
  return calculateInvestmentsAmount(transfers);
}

std::vector<TransactionOutputInformation> WalletLegacy::heatOutputsInEveryContainer(uint32_t stateFlags) {
  const uint32_t flags = ITransfersContainer::IncludeTypeHeat | stateFlags;
  std::vector<TransactionOutputInformation> outputs;
  m_transferDetails->getOutputs(outputs, flags);
  for (const auto& sa : m_subAddresses) {
    if (sa.container) {
      std::vector<TransactionOutputInformation> subaddressOutputs;
      sa.container->getOutputs(subaddressOutputs, flags);
      outputs.insert(outputs.end(), subaddressOutputs.begin(), subaddressOutputs.end());
    }
  }
  return outputs;
}

uint64_t WalletLegacy::calculateActualHeatBalance() {
  uint64_t spendable = 0;
  for (const auto& transfer : heatOutputsInEveryContainer(ITransfersContainer::IncludeStateUnlocked)) {
    if (m_transactionsCache.isUnspentDepositRecord(transfer.transactionHash, transfer.outputInTransaction)) {
      spendable += transfer.amount;
    }
  }
  return spendable;
}

uint64_t WalletLegacy::calculatePendingHeatBalance() {
  return calculateHeatAmount(heatOutputsInEveryContainer(ITransfersContainer::IncludeStateLocked |
                                                         ITransfersContainer::IncludeStateSoftLocked));
}

uint64_t WalletLegacy::calculateActualBalance() {
  uint64_t total = m_transferDetails->balance(ITransfersContainer::IncludeKeyUnlocked);
  for (const auto& sa : m_subAddresses) {
    total += sa.container->balance(ITransfersContainer::IncludeKeyUnlocked);
  }
  return total - m_transactionsCache.unconfrimedOutsAmount();
}

uint64_t WalletLegacy::calculatePendingBalance() {
  uint64_t change = m_transactionsCache.unconfrimedOutsAmount() - m_transactionsCache.unconfirmedTransactionsAmount();
  uint64_t spentDeposits = m_transactionsCache.countUnconfirmedSpentDepositsProfit();
  uint64_t container = m_transferDetails->balance(ITransfersContainer::IncludeKeyNotUnlocked);
  for (const auto& sa : m_subAddresses) {
    container += sa.container->balance(ITransfersContainer::IncludeKeyNotUnlocked);
  }
  return container + change + spentDeposits;
}

void WalletLegacy::pushBalanceUpdatedEvents(std::deque<std::unique_ptr<WalletLegacyEvent>>& eventsQueue) {
  auto actualDepositBalanceUpdated = getActualDepositBalanceChangedEvent();
  if (actualDepositBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(actualDepositBalanceUpdated));
  }

  auto pendingDepositBalanceUpdated = getPendingDepositBalanceChangedEvent();
  if (pendingDepositBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(pendingDepositBalanceUpdated));
  }

  auto actualInvestmentBalanceUpdated = getActualInvestmentBalanceChangedEvent();
  if (actualInvestmentBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(actualInvestmentBalanceUpdated));
  }

  auto pendingInvestmentBalanceUpdated = getPendingInvestmentBalanceChangedEvent();
  if (pendingInvestmentBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(pendingInvestmentBalanceUpdated));
  }

  auto actualHeatBalanceUpdated = getActualHeatBalanceChangedEvent();
  if (actualHeatBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(actualHeatBalanceUpdated));
  }

  auto pendingHeatBalanceUpdated = getPendingHeatBalanceChangedEvent();
  if (pendingHeatBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(pendingHeatBalanceUpdated));
  }

  auto actualBalanceUpdated = getActualBalanceChangedEvent();
  if (actualBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(actualBalanceUpdated));
  }

  auto pendingBalanceUpdated = getPendingBalanceChangedEvent();
  if (pendingBalanceUpdated != nullptr) {
    eventsQueue.push_back(std::move(pendingBalanceUpdated));
  }
}

Crypto::SecretKey WalletLegacy::getTxKey(Crypto::Hash &txid)
{
  TransactionId ti = m_transactionsCache.findTransactionByHash(txid);
  WalletLegacyTransaction transaction;
  getTransaction(ti, transaction);
  if (transaction.secretKey && NULL_SECRET_KEY != reinterpret_cast<const Crypto::SecretKey &>(transaction.secretKey.get()))
  {
    return reinterpret_cast<const Crypto::SecretKey &>(transaction.secretKey.get());
  }
  else
  {
    auto getTransactionCompleted = std::promise<std::error_code>();
    auto getTransactionWaitFuture = getTransactionCompleted.get_future();
    CryptoNote::Transaction tx;
    m_node.getTransaction(std::move(txid), std::ref(tx),
                          [&getTransactionCompleted](std::error_code ec) {
                            auto detachedPromise = std::move(getTransactionCompleted);
                            detachedPromise.set_value(ec);
                          });
    std::error_code ec = getTransactionWaitFuture.get();
    if (ec)
    {
      //m_logger(ERROR) << "Failed to get tx: " << ec << ", " << ec.message();
      return reinterpret_cast<const Crypto::SecretKey &>(transaction.secretKey.get());
    }

    Crypto::PublicKey txPubKey = getTransactionPublicKeyFromExtra(tx.extra);
    KeyPair deterministicTxKeys;
    bool ok = generateDeterministicTransactionKeys(tx, m_account.getAccountKeys().viewSecretKey, deterministicTxKeys) && deterministicTxKeys.publicKey == txPubKey;

    return ok ? deterministicTxKeys.secretKey : reinterpret_cast<const Crypto::SecretKey &>(transaction.secretKey.get());
  }
}
bool WalletLegacy::get_tx_key(Crypto::Hash& txid, Crypto::SecretKey& txSecretKey) {
  TransactionId ti = m_transactionsCache.findTransactionByHash(txid);
  WalletLegacyTransaction transaction;
  getTransaction(ti, transaction);
  txSecretKey = transaction.secretKey.get();
  if (txSecretKey == NULL_SECRET_KEY) {
    return false;
  }

  return true;
}

bool WalletLegacy::fetchTransaction(const Crypto::Hash& txid, Transaction& tx) {
  std::promise<std::error_code> fetched;
  auto result = fetched.get_future();
  m_node.getTransaction(txid, tx, [&fetched](std::error_code ec) { fetched.set_value(ec); });
  return !result.get();
}

// A funsa subaddress, or any output paid through a per-output tx key, needs ProofV2;
// a standard address paid through the main key keeps the ProofV1 form older verifiers read.
bool WalletLegacy::getTxProof(Crypto::Hash& txid, CryptoNote::AccountPublicAddress& address, bool isSubaddress, Crypto::SecretKey& tx_key, std::string& sig_str) {
  Transaction tx;
  const bool haveTransaction = fetchTransaction(txid, tx);
  if (isSubaddress || (haveTransaction && !readSubaddressTxKeys(tx.extra).additionalPubKeys.empty())) {
    return haveTransaction && generatePaymentProof(tx, txid, address, isSubaddress, tx_key, sig_str);
  }

  Crypto::KeyImage p = *reinterpret_cast<Crypto::KeyImage*>(&address.viewPublicKey);
  Crypto::KeyImage k = *reinterpret_cast<Crypto::KeyImage*>(&tx_key);
  Crypto::KeyImage pk = Crypto::scalarmultKey(p, k);
  Crypto::PublicKey R;
  Crypto::PublicKey rA = reinterpret_cast<const PublicKey&>(pk);
  Crypto::secret_key_to_public_key(tx_key, R);
  Crypto::Signature sig;
  try {
    Crypto::generate_tx_proof(txid, R, address.viewPublicKey, rA, tx_key, sig);
  }
  catch (std::runtime_error) {
    return false;
  }

  sig_str = std::string("ProofV1") +
    Tools::Base58::encode(std::string((const char *)&rA, sizeof(Crypto::PublicKey))) +
    Tools::Base58::encode(std::string((const char *)&sig, sizeof(Crypto::Signature)));

  return true;
}

bool compareTransactionOutputInformationByAmount(const TransactionOutputInformation &a, const TransactionOutputInformation &b) {
  return a.amount < b.amount;
}

std::string WalletLegacy::getReserveProof(const uint64_t &reserve, const std::string &message) {
	const CryptoNote::AccountKeys keys = m_account.getAccountKeys();
	Crypto::SecretKey viewSecretKey = keys.viewSecretKey;

	if (keys.spendSecretKey == NULL_SECRET_KEY) {
		throw std::runtime_error("Reserve proof can only be generated by a full wallet");
	}

	if (actualBalance() == 0) {
		throw std::runtime_error("Zero balance");
	}

	if (actualBalance() < reserve) {
		throw std::runtime_error("Not enough balance for the requested minimum reserve amount");
	}

	// determine which outputs to include in the proof
	std::vector<TransactionOutputInformation> selected_transfers;
	m_transferDetails->getOutputs(selected_transfers, ITransfersContainer::IncludeKeyUnlocked);

	// minimize the number of outputs included in the proof, by only picking the N largest outputs that can cover the requested min reserve amount
	std::sort(selected_transfers.begin(), selected_transfers.end(), compareTransactionOutputInformationByAmount);
	while (selected_transfers.size() >= 2 && selected_transfers[1].amount >= reserve)
		selected_transfers.erase(selected_transfers.begin());
	size_t sz = 0;
	uint64_t total = 0;
	while (total < reserve) {
		total += selected_transfers[sz].amount;
		++sz;
	}
	selected_transfers.resize(sz);

	// compute signature prefix hash
	std::string prefix_data = message;
	prefix_data.append((const char*)&keys.address, sizeof(CryptoNote::AccountPublicAddress));

	std::vector<Crypto::KeyImage> kimages;
	CryptoNote::KeyPair ephemeral;

	for (size_t i = 0; i < selected_transfers.size(); ++i) {

		// have to repeat this to get key image as we don't store m_key_image
		// prefix_data.append((const char*)&m_transfers[selected_transfers[i]].m_key_image, sizeof(crypto::key_image));
		const TransactionOutputInformation &td = selected_transfers[i];

		// derive ephemeral secret key
		Crypto::KeyImage ki;
		const bool r = CryptoNote::generate_key_image_helper(m_account.getAccountKeys(), td.transactionPublicKey, td.outputInTransaction, ephemeral, ki);
		if (!r) {
			throw std::runtime_error("Failed to generate key image");
		}
		// now we can insert key image
		prefix_data.append((const char*)&ki, sizeof(Crypto::PublicKey));
		kimages.push_back(ki);
	}

	Crypto::Hash prefix_hash;
	Crypto::cn_fast_hash(prefix_data.data(), prefix_data.size(), prefix_hash);

	// generate proof entries
	std::vector<reserve_proof_entry> proofs(selected_transfers.size());

	for (size_t i = 0; i < selected_transfers.size(); ++i) {
		const TransactionOutputInformation &td = selected_transfers[i];
		reserve_proof_entry& proof = proofs[i];
		proof.key_image = kimages[i];
		proof.txid = td.transactionHash;
		proof.index_in_tx = td.outputInTransaction;

		auto txPubKey = td.transactionPublicKey;

		for (int i = 0; i < 2; ++i)	{
			Crypto::KeyImage sk = Crypto::scalarmultKey(*reinterpret_cast<const Crypto::KeyImage*>(&txPubKey), *reinterpret_cast<const Crypto::KeyImage*>(&viewSecretKey));
            proof.shared_secret = *reinterpret_cast<const Crypto::PublicKey *>(&sk);

			Crypto::KeyDerivation derivation;
			if (!Crypto::generate_key_derivation(proof.shared_secret, viewSecretKey, derivation)) {
				throw std::runtime_error("Failed to generate key derivation");
			}
		}

		// generate signature for shared secret
		Crypto::generate_tx_proof(prefix_hash, keys.address.viewPublicKey, txPubKey, proof.shared_secret, viewSecretKey, proof.shared_secret_sig);

		// derive ephemeral secret key
		Crypto::KeyImage ki;
		CryptoNote::KeyPair ephemeral;

		const bool r = CryptoNote::generate_key_image_helper(m_account.getAccountKeys(), td.transactionPublicKey, td.outputInTransaction, ephemeral, ki);
		if (!r) {
			throw std::runtime_error("Failed to generate key image");
		}

		if (ephemeral.publicKey != td.outputKey) {
			throw std::runtime_error("Derived public key doesn't agree with the stored one");
		}

		// generate signature for key image
		const std::vector<const Crypto::PublicKey *>& pubs = { &ephemeral.publicKey };

		Crypto::generate_ring_signature(prefix_hash, proof.key_image, &pubs[0], 1, ephemeral.secretKey, 0, &proof.key_image_sig);
	}
	// generate signature for the spend key that received those outputs
	Crypto::Signature signature;
	Crypto::generate_signature(prefix_hash, keys.address.spendPublicKey, keys.spendSecretKey, signature);

	// serialize & encode
	reserve_proof p;
	p.proofs.assign(proofs.begin(), proofs.end());
	memcpy(&p.signature, &signature, sizeof(signature));

	BinaryArray ba = toBinaryArray(p);
	std::string ret = Common::toHex(ba);

	ret = "ReserveProofV1" + Tools::Base58::encode(ret);

	return ret;
}

bool WalletLegacy::checkWalletPassword(std::istream& source, const std::string& password) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  WalletLegacySerializer serializer(m_account, m_transactionsCache, m_afkLockSecrets);
  return serializer.deserialize(source, password);
}


//KK

// Burn deposit secret management implementation
void WalletLegacy::storeBurnDepositSecret(const std::string& txHash, const Crypto::SecretKey& secret, uint64_t amount, const std::vector<uint8_t>& metadata) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  m_burnDepositSecrets[txHash] = BurnDepositSecret(secret, amount, metadata);

  // Notify observerManager that burn secret was created
  m_observerManager.notify(&IWalletLegacyObserver::burnSecretCreated, txHash);
}

bool WalletLegacy::getBurnDepositSecret(const std::string& txHash, Crypto::SecretKey& secret, uint64_t& amount, std::vector<uint8_t>& metadata) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  auto it = m_burnDepositSecrets.find(txHash);
  if (it == m_burnDepositSecrets.end()) {
    return false;
  }

  const BurnDepositSecret& burnInfo = it->second;
  secret = burnInfo.secret;
  amount = burnInfo.amount;
  metadata = burnInfo.metadata;

  return true;
}

bool WalletLegacy::hasBurnDepositSecret(const std::string& txHash) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  return m_burnDepositSecrets.find(txHash) != m_burnDepositSecrets.end();
}

// Deprecated BPDF/STARK methods removed (C3/C8 security fixes)

// Implementation of process method for WalletBurnDepositSecretCreatedEvent
void WalletBurnDepositSecretCreatedEvent::process(CryptoNote::WalletLegacy* wallet) {
  wallet->storeBurnDepositSecret(getTxHash(), getSecret(), getAmount(), getMetadata());
}

std::error_code WalletLegacy::create_afk_lock(uint64_t amount, uint32_t timeout_hours, uint8_t pair, std::string& lockId, std::string& adaptorPoint, std::string& preSig, std::string& hashLock) {
  if (!CryptoNote::parameters::AFK_SOFT_ORDER_EXECUTION_ENABLED) {
    return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  }
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();

  if (amount == 0) return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  if (timeout_hours == 0 || timeout_hours > 200) return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  const auto* pairDescriptor =
      XfgSwap::swapPairDescriptor(static_cast<XfgSwap::SwapPair>(pair));
  if (!pairDescriptor || !XfgSwap::isExecutableSwapPair(static_cast<uint8_t>(pair))) {
    return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  }

  // 1. Generate AFK Lock Data
  Crypto::AFKLockData lockData;
  Crypto::Hash zeroHash = {{0}};
  if (!Crypto::generate_afk_lock_data(zeroHash, m_account.getAccountKeys().address.spendPublicKey, m_account.getAccountKeys().spendSecretKey, lockData)) {
    return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
  }

  // Hashlock H(t) so the taker can lock the counterparty HTLC without
  // learning t. Family must match the counterparty program (same rule as
  // SwapDaemon::adaptor_generate_adaptor): SHA-256 for UTXO scripts,
  // keccak-256 for EVM/Solana.
  {
    const uint8_t* secretBytes = reinterpret_cast<const uint8_t*>(&lockData.secret);
    uint8_t digest[32];
    const bool utxoFamily =
        pairDescriptor->family == XfgSwap::SwapChainFamily::UTXO;
    if (utxoFamily) {
      SHA256(secretBytes, 32, digest);
    } else {
      keccak(secretBytes, 32, digest, 32);
    }
    hashLock = Common::toHex(digest, 32);
  }

  // 2. Calculate Total Lock Amount (Base + 1% Bob's fee)
  uint64_t feeBob = (amount * CryptoNote::parameters::SWAP_FEE_RATE_BPS) / CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR;
  uint64_t totalAmount = amount + feeBob;

  // Create the lock transaction (Refund path)
  uint64_t unlockTimestamp = std::time(nullptr) + (static_cast<uint64_t>(timeout_hours) * 3600);
  
  Crypto::SecretKey txSK;
  Crypto::PublicKey txPK;
  Crypto::generate_keys(txPK, txSK);

  std::vector<WalletLegacyTransfer> transfers;
  WalletLegacyTransfer transfer;
  transfer.address = getAddress();
  transfer.amount = static_cast<int64_t>(totalAmount);
  transfers.push_back(transfer);

  TransactionId txId = sendTransaction(txSK, transfers, m_currency.minimumFee(), "", 0, unlockTimestamp);
  if (txId == WALLET_LEGACY_INVALID_TRANSACTION_ID) {
    return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
  }

  // Use the transaction hash as the lockId
  WalletLegacyTransaction tx;
  if (!getTransaction(txId, tx)) {
    return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
  }
  
  std::string lockIdStr = Common::podToHex(tx.hash);
  lockId = lockIdStr;
  adaptorPoint = Crypto::pointToString(lockData.adaptor_point);
  preSig = Crypto::signatureToString(lockData.pre_sig);

  // 3. Store secret and pre-signature
  Crypto::Signature ps;
  std::memcpy(&ps, &lockData.pre_sig, sizeof(ps));
  m_afkLockSecrets[lockIdStr] = AfkLockSecret(reinterpret_cast<const Crypto::SecretKey&>(lockData.secret), ps, amount, timeout_hours, pair);

  return std::error_code();
}

std::error_code WalletLegacy::claim_afk_swap(const std::string& swapId, const std::string& secret_s, const std::string& target_chain, const std::string& fee_address, const std::string& payout_address, std::string& txHash) {
  std::unique_lock<std::mutex> lock(m_cacheMutex);
  throwIfNotInitialised();
  (void)target_chain;

  // Refuse placeholder / empty destinations — funds must go to a real address
  if (payout_address.empty() ||
      payout_address.find("Placeholder") != std::string::npos ||
      payout_address.find("placeholder") != std::string::npos) {
    return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  }
  AccountPublicAddress payoutAcc;
  if (!m_currency.parseAccountAddressString(payout_address, payoutAcc)) {
    return make_error_code(CryptoNote::error::BAD_ADDRESS);
  }
  if (!fee_address.empty()) {
    AccountPublicAddress feeAcc;
    if (!m_currency.parseAccountAddressString(fee_address, feeAcc)) {
      return make_error_code(CryptoNote::error::BAD_ADDRESS);
    }
  }

  auto it = m_afkLockSecrets.find(swapId);
  if (it == m_afkLockSecrets.end()) {
    return make_error_code(CryptoNote::error::NOT_FOUND);
  }

  // 1. Extract secret s from the final signature revealed on target chain
  Crypto::Signature finalSig;
  if (!Common::podFromHex(secret_s, finalSig)) {
    return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  }

  Crypto::AdaptorSignature pre_sig;
  std::memcpy(&pre_sig, &it->second.preSig, sizeof(pre_sig));

  Crypto::EllipticCurveScalar expectedSecret;
  std::memcpy(&expectedSecret, &it->second.secret, sizeof(expectedSecret));
  Crypto::Hash zeroHash{};
  if (!Crypto::verify_afk_completion(
          zeroHash,
          m_account.getAccountKeys().address.spendPublicKey,
          pre_sig,
          expectedSecret,
          finalSig)) {
    return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
  }

  // 2. Calculate payouts (Net 99% for Taker)
  uint64_t baseAmount = it->second.amount;
  uint64_t minFee = m_currency.minimumFee();
  uint64_t totalLocked = baseAmount + (baseAmount * CryptoNote::parameters::SWAP_FEE_RATE_BPS / CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR);

  uint64_t takerNet = baseAmount - (baseAmount * CryptoNote::parameters::SWAP_FEE_RATE_BPS / CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR);
  uint64_t takerGross = takerNet + minFee;
  uint64_t feePoolAmount = totalLocked - takerGross - minFee;

  if (totalLocked < takerGross + minFee) {
    return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
  }

  // 3. Build and broadcast claim to the authenticated payout address only
  std::vector<WalletLegacyTransfer> transfers;
  transfers.push_back({ payout_address, static_cast<int64_t>(takerGross) });
  if (!fee_address.empty() && feePoolAmount > 0) {
    transfers.push_back({ fee_address, static_cast<int64_t>(feePoolAmount) });
  }

  Crypto::SecretKey txSK;
  Crypto::PublicKey txPK;
  Crypto::generate_keys(txPK, txSK);
  TransactionId txId = sendTransaction(txSK, transfers, minFee);

  if (txId == WALLET_LEGACY_INVALID_TRANSACTION_ID) {
    return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
  }

  WalletLegacyTransaction tx;
  if (getTransaction(txId, tx)) {
    txHash = Common::podToHex(tx.hash);
  } else {
    txHash = "TX_BROADCASTED";
  }

  m_afkLockSecrets.erase(it);
  return std::error_code();
}

} // namespace CryptoNote
