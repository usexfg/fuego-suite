// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// End-to-end HEAT scenarios: a real node (core, P2P, in-process INode), real
// WalletLegacy wallets, blocks mined with proof of work, and every result checked
// against the node's own state. Each layer has unit tests; these cover the path
// between them, where the 2026-10-22 readiness check had none.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <malloc.h>
#include <cstdio>
#include <ctime>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/filesystem.hpp>

#include "gtest/gtest.h"

#include "Common/Int128.h"
#include "Common/StringTools.h"
#include "Common/Varint.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteCore/OutputTargets.h"
#include "CryptoNoteCore/WalletOutputs.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "IntegrationTestLib/InProcTestNode.h"
#include "IWalletLegacy.h"
#include "Logging/ConsoleLogger.h"
#include "WalletLegacy/HearthQuote.h"
#include "WalletLegacy/WalletLegacy.h"
#include "WalletLegacy/WalletOperations.h"
#include "Wallet/WalletGreen.h"
#include "Wallet/WalletErrors.h"
#include "System/ContextGroup.h"
#include "System/Dispatcher.h"
#include "System/InterruptedException.h"
#include "System/Timer.h"

using namespace CryptoNote;

namespace {

const std::chrono::seconds kWaitLimit(120);

// WalletLegacy reports sync progress at the tip before a rescan has processed the
// blocks, so a rescan is awaited by its result, with a time limit.
template <class Condition>
bool eventually(Condition condition) {
  const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return true;
}
constexpr int kPoisonPerturb = 0x5A;
constexpr uint8_t kPoisonByte = 0xA5;
constexpr size_t kPoisonRun = 8;
constexpr size_t kPoisonedStackBytes = 1 << 16;

class PoisonedHeap {
public:
  PoisonedHeap() { mallopt(M_PERTURB, kPoisonPerturb); }
  ~PoisonedHeap() { mallopt(M_PERTURB, 0); }
};

__attribute__((noinline)) void poisonTheStack() {
  volatile uint8_t scratch[kPoisonedStackBytes];
  for (size_t i = 0; i < kPoisonedStackBytes; ++i) scratch[i] = kPoisonByte;
}

bool carriesPoisonRun(const BinaryArray& bytes) {
  size_t run = 0;
  for (uint8_t byte : bytes) {
    run = byte == kPoisonByte ? run + 1 : 0;
    if (run >= kPoisonRun) return true;
  }
  return false;
}

size_t expectedNoteOutputSize(const TransactionOutput& output) {
  const TermKeyOutput note = *termKeyOutputOf(output.target);
  BinaryArray amount;
  Tools::write_varint(std::back_inserter(amount), output.amount);
  BinaryArray term;
  Tools::write_varint(std::back_inserter(term), note.term);
  return amount.size() + 1 + 1 + sizeof(Crypto::PublicKey) + term.size();
}

bool isRecognizedNoteTerm(uint32_t term) {
  return term == 0 || term == parameters::HEAT_TERM || term == parameters::DEPOSIT_TERM_LP ||
         term == parameters::DEPOSIT_TERM_POOL_XFG || term == parameters::DEPOSIT_TERM_POOL_HEAT ||
         term == parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG;
}
const uint16_t kFirstP2pPort = 27200;
const uint64_t kMintBurnXfg = 400 * parameters::COIN;
const uint64_t kActorFunding = 700 * parameters::COIN;
const uint32_t kConfirmationBlocks = 4;
const uint32_t kFundingHeightLimit = 600;
// Wallets scan from a day before their creation, so the scenario chain's clock
// starts inside that window and advances one difficulty target per block.
const uint64_t kChainClockLeadSeconds = 20 * 60 * 60;

class WalletEvents : public IWalletLegacyObserver {
public:
  void synchronizationProgressUpdated(uint32_t current, uint32_t) override {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_syncedHeight = current;
    m_changed.notify_all();
  }

  void synchronizationCompleted(std::error_code result) override {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_syncCompleted = m_syncCompleted || !result;
    m_changed.notify_all();
  }

  // The synchronizer reports completion once the wallet has caught up with the
  // node; with the in-process node's known height wrapped it never did.
  bool waitSyncCompleted() {
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_changed.wait_for(lock, kWaitLimit, [&] { return m_syncCompleted; });
  }

  void saveCompleted(std::error_code result) override {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_saved = !result;
    m_changed.notify_all();
  }

  bool waitSaved() {
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_changed.wait_for(lock, kWaitLimit, [&] { return m_saved; });
  }

  void initCompleted(std::error_code result) override {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_initResult = result;
    m_initCompleted = true;
    m_changed.notify_all();
  }

  std::error_code waitInitialised() {
    std::unique_lock<std::mutex> lock(m_mutex);
    const bool completed = m_changed.wait_for(lock, kWaitLimit, [&] { return m_initCompleted; });
    return completed ? m_initResult : std::make_error_code(std::errc::timed_out);
  }

  void sendTransactionCompleted(TransactionId transactionId, std::error_code result) override {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_sendResults[transactionId] = result;
    m_changed.notify_all();
  }

  bool waitSyncedTo(uint32_t height) {
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_changed.wait_for(lock, kWaitLimit, [&] { return m_syncedHeight >= height; });
  }

  std::error_code waitSendResult(TransactionId transactionId) {
    std::unique_lock<std::mutex> lock(m_mutex);
    const bool completed = m_changed.wait_for(lock, kWaitLimit, [&] { return m_sendResults.count(transactionId) != 0; });
    return completed ? m_sendResults[transactionId] : std::make_error_code(std::errc::timed_out);
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_changed;
  uint32_t m_syncedHeight = 0;
  bool m_saved = false;
  bool m_syncCompleted = false;
  bool m_initCompleted = false;
  std::error_code m_initResult;
  std::map<TransactionId, std::error_code> m_sendResults;
};

struct ScenarioWallet {
  ScenarioWallet(const Currency& currency, INode& node, Logging::ILogger& logger)
      : wallet(currency, node, logger) {
    wallet.addObserver(&events);
    wallet.initAndGenerate("scenario");
  }

  ~ScenarioWallet() {
    wallet.removeObserver(&events);
    wallet.shutdown();
  }

  WalletLegacy wallet;
  WalletEvents events;
};

class HeatWalletScenario : public ::testing::Test {
protected:
  HeatWalletScenario()
      : logger(Logging::WARNING),
        currency(CurrencyBuilder(logger).testnet(true).currency()) {}

  void SetUp() override {
    dataDir = (boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("heat-e2e-%%%%%%%%")).string();
    boost::filesystem::create_directories(dataDir);
    Tests::TestNodeConfiguration cfg;
    cfg.nodeType = Tests::NodeType::InProcess;
    cfg.testnet = true;
    cfg.p2pPort = kFirstP2pPort;
    cfg.rpcPort = 0;
    cfg.dataDir = dataDir;
    node.reset(new Tests::InProcTestNode(cfg, currency));
    ASSERT_TRUE(node->makeINode(inode));
  }

  void TearDown() override {
    wallets.clear();
    inode.reset();
    if (node) {
      node->stopDaemon();
      node.reset();
    }
    boost::system::error_code ignored;
    boost::filesystem::remove_all(dataDir, ignored);
  }

  ScenarioWallet& addWallet() {
    wallets.emplace_back(new ScenarioWallet(currency, *inode, logger));
    return *wallets.back();
  }

  // Block timestamps advance by the difficulty target, as a network mining at the
  // target rate would produce, so difficulty stays at its floor however fast this
  // machine finds blocks. The merge-mining tag commits to the header, so it is
  // rebuilt after the timestamp changes.
  bool mineBlock(const std::string& minerAddress) {
    Block block;
    uint64_t difficulty = 0;
    if (!node->getBlockTemplate(minerAddress, block, difficulty)) {
      return false;
    }
    block.timestamp = nextBlockTimestamp();
    if (!retagMergeMining(block)) {
      return false;
    }
    Crypto::cn_context context;
    Crypto::Hash proofOfWork;
    for (block.nonce = 0; !currency.checkProofOfWork(context, block, difficulty, proofOfWork); ++block.nonce) {
    }
    return node->submitBlock(Common::toHex(toBinaryArray(block)));
  }

  uint64_t nextBlockTimestamp() {
    core& c = nodeCore();
    const uint32_t tipHeight = c.get_current_blockchain_height() - 1;
    Block tip;
    c.getBlockByHash(c.getBlockIdByHeight(tipHeight), tip);
    return std::max<uint64_t>(tip.timestamp + currency.difficultyTarget(), chainClockStart);
  }

  static bool retagMergeMining(Block& block) {
    if (block.majorVersion < BLOCK_MAJOR_VERSION_2) {
      return true;
    }
    TransactionExtraMergeMiningTag tag = boost::value_initialized<TransactionExtraMergeMiningTag>();
    if (!get_aux_block_header_hash(block, tag.merkleRoot)) {
      return false;
    }
    block.parentBlock.baseTransaction.extra.clear();
    return appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag);
  }

  bool mineBlocks(const std::string& minerAddress, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
      if (!mineBlock(minerAddress)) {
        return false;
      }
    }
    return true;
  }

  bool mineTo(const std::string& minerAddress, uint32_t height) {
    while (nodeHeight() < height) {
      if (!mineBlock(minerAddress)) {
        return false;
      }
    }
    return true;
  }

  uint32_t nodeHeight() { return static_cast<uint32_t>(node->getLocalHeight()); }

  bool syncAll() {
    const uint32_t tip = nodeHeight();
    for (auto& w : wallets) {
      if (!w->events.waitSyncedTo(tip) || !w->events.waitSyncCompleted()) {
        return false;
      }
    }
    return true;
  }

  core& nodeCore() { return node->getCore(); }

  // Once the tip is v11 every key-input transaction must carry a janus base (F8),
  // enforced after a grace window this chain does not reach; the check here
  // holds every wallet-built transaction to the enforced rule.
  void expectSent(ScenarioWallet& sender, TransactionId transactionId) {
    ASSERT_NE(WALLET_LEGACY_INVALID_TRANSACTION_ID, transactionId);
    const std::error_code result = sender.events.waitSendResult(transactionId);
    ASSERT_FALSE(result) << result.message();
    WalletLegacyTransaction sent;
    ASSERT_TRUE(sender.wallet.getTransaction(transactionId, sent));
    Transaction tx;
    ASSERT_TRUE(nodeCore().getTransaction(sent.hash, tx, true));
    std::string error;
    EXPECT_TRUE(validateSubaddressTxExtra(tx, BLOCK_MAJOR_VERSION_11, true, &error)) << error;
  }

  // A payment to one subaddress takes the single-key form, as an XFG payment
  // does: no per-output keys (0x06) and one janus base, so after F8 it looks
  // like any other transaction.
  void expectReadsLikeAnyPayment(ScenarioWallet& sender, TransactionId transactionId) {
    WalletLegacyTransaction sent;
    ASSERT_TRUE(sender.wallet.getTransaction(transactionId, sent));
    expectReadsLikeAnyPayment(sent.hash);
  }

  void expectReadsLikeAnyPayment(const Crypto::Hash& transactionHash) {
    Transaction tx;
    ASSERT_TRUE(nodeCore().getTransaction(transactionHash, tx, true));
    const SubaddressTxKeys keys = readSubaddressTxKeys(tx.extra);
    EXPECT_TRUE(keys.additionalPubKeys.empty()) << "no per-output tx keys";
    ASSERT_EQ(1u, keys.janusBases.size());
    EXPECT_NE(getTransactionPublicKeyFromExtra(tx.extra), keys.janusBases.front());
  }

  void confirm() {
    ASSERT_TRUE(mineBlocks(minerAddress, kConfirmationBlocks));
    ASSERT_TRUE(syncAll());
  }

  // A miner wallet mines into v11; an actor wallet receives XFG from it, so the
  // actor's balances change only through the operation under test.
  ScenarioWallet& fundedActor(uint64_t xfg) {
    ScenarioWallet& miner = addWallet();
    minerAddress = miner.wallet.getAddress();
    ScenarioWallet& actor = addWallet();
    EXPECT_TRUE(mineTo(minerAddress, firstMintHeight()));
    EXPECT_TRUE(syncAll());
    while (miner.wallet.actualBalance() < xfg + currency.minimumFee() && nodeHeight() < kFundingHeightLimit) {
      EXPECT_TRUE(mineBlocks(minerAddress, kConfirmationBlocks));
      EXPECT_TRUE(syncAll());
    }
    Crypto::SecretKey transactionSecret;
    WalletLegacyTransfer funding{actor.wallet.getAddress(), static_cast<int64_t>(xfg)};
    expectSent(miner, miner.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
    confirm();
    EXPECT_EQ(xfg, actor.wallet.actualBalance());
    return actor;
  }

  uint8_t rules() {
    return walletRulesVersion(currency, static_cast<uint32_t>(nodeHeight() + 1));
  }

  // `count` payments of the smallest XFG note to one address, as one transaction.
  std::vector<WalletLegacyTransfer> smallestNotesTo(const std::string& address, size_t count) {
    return std::vector<WalletLegacyTransfer>(count, WalletLegacyTransfer{address, static_cast<int64_t>(smallestNote(AssetType::XFG))});
  }

  void expectEveryKeyOutputIsANote(const Transaction& tx) {
    for (const auto& output : tx.outputs) {
      if (output.target.type() == typeid(KeyOutput)) {
        EXPECT_TRUE(isCanonicalNote(AssetType::XFG, output.amount)) << output.amount;
      }
    }
  }

  uint64_t recordedFee(ScenarioWallet& owner, TransactionId transactionId) {
    WalletLegacyTransaction recorded;
    EXPECT_TRUE(owner.wallet.getTransaction(transactionId, recorded));
    EXPECT_GE(recorded.fee, currency.minimumFee());
    return recorded.fee;
  }

  uint64_t feesPaidSince(ScenarioWallet& owner, TransactionId firstTransactionId) {
    uint64_t total = 0;
    for (TransactionId id = firstTransactionId; id < owner.wallet.getTransactionCount(); ++id) {
      WalletLegacyTransaction recorded;
      EXPECT_TRUE(owner.wallet.getTransaction(id, recorded));
      total += recorded.fee;
    }
    return total;
  }

  uint64_t payable(uint64_t heat) {
    return payableHeat(heat, rules());
  }

  uint64_t mintFor(ScenarioWallet& actor, uint64_t xfgBurned) {
    const HeatMintQuote quote = quoteHeatMint(*inode, xfgBurned);
    const uint64_t minted = payable(quote.heatToMinter);
    expectSent(actor, actor.wallet.mintHeatV10(xfgBurned, quote.heatToMinter, currency.minimumFee(), 0));
    confirm();
    return minted;
  }

  AccountPublicAddress addressOf(ScenarioWallet& w) {
    AccountPublicAddress address;
    bool isSubaddress = false;
    EXPECT_TRUE(currency.parseAccountAddressString(w.wallet.getAddress(), address, isSubaddress));
    return address;
  }

  ICore::AmmPoolInfo pool() {
    ICore::AmmPoolInfo info;
    EXPECT_FALSE(nodeCore().getAmmPoolInfo(info));
    return info;
  }

  // Shares held by liquidity providers. AuntPoL compounds the mint premium into
  // its own LP position at epoch boundaries, which grows the pool's total.
  uint64_t providerLpShares() {
    return pool().totalLpShares - nodeCore().get_blockchain_storage().getProtocolLpShares();
  }

  // The order a limit-order transaction placed, read from the wallet's own record.
  Crypto::Hash placedOrderId(ScenarioWallet& owner, TransactionId placement) {
    WalletLegacyTransaction placed;
    EXPECT_TRUE(owner.wallet.getTransaction(placement, placed));
    std::vector<TransactionExtraField> fields;
    parseTransactionExtra(std::vector<uint8_t>(placed.extra.begin(), placed.extra.end()), fields);
    for (const auto& field : fields) {
      if (field.type() == typeid(TransactionExtraLimitDeposit)) {
        return boost::get<TransactionExtraLimitDeposit>(field).orderId;
      }
    }
    ADD_FAILURE() << "the placement carries no limit deposit";
    return Crypto::Hash{};
  }

  ICore::LimitOrderEntry nodeOrder(const Crypto::Hash& orderId) {
    std::vector<ICore::LimitOrderEntry> orders;
    EXPECT_FALSE(nodeCore().getLimitOrders(orders));
    for (const auto& order : orders) {
      if (order.orderId == orderId) {
        return order;
      }
    }
    ADD_FAILURE() << "the node does not list the order";
    return ICore::LimitOrderEntry{};
  }

  // HEAT per XFG × COIN at the pool, scaled by percent and rounded to the order tick.
  uint64_t poolPriceTimes(uint64_t percent) {
    const ICore::AmmPoolInfo info = pool();
    const uint64_t price = static_cast<uint64_t>(
        (static_cast<uint128_t>(info.reserveHeat) * parameters::COIN * percent) / (static_cast<uint128_t>(info.reserveXfg) * 100));
    const uint64_t tick = parameters::ORDER_PRICE_TICK;
    return std::max<uint64_t>(tick, (price / tick) * tick);
  }

  uint32_t auctionHeight() const {
    return currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + currency.bootstrapBlocks() + 2;
  }

  TransactionId send(ScenarioWallet& sender, const WalletSendPlan& plan) {
    Crypto::SecretKey transactionSecret;
    std::vector<WalletLegacyTransfer> transfers = plan.transfers;
    const TransactionId transactionId = sender.wallet.sendTransaction(transactionSecret, transfers, plan.fee, plan.extra, 0);
    expectSent(sender, transactionId);
    return transactionId;
  }

  // What the console's auto-withdraw does each sync: withdraw every order the
  // wallet's history shows as ended and not yet claimed.
  size_t autoWithdrawEndedOrders(ScenarioWallet& owner) {
    const auto due = limitOrdersDueForWithdraw(walletOrderHistory(owner.wallet), nodeHeight() + 1);
    for (const auto& orderId : due) {
      expectSent(owner, owner.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false));
    }
    return due.size();
  }

  Crypto::Hash hashOf(const std::string& hex) {
    Crypto::Hash hash;
    EXPECT_TRUE(Common::podFromHex(hex, hash));
    return hash;
  }

  struct NoteScan {
    size_t notes = 0;
    std::set<uint32_t> terms;
  };

  NoteScan scanChainNotes() {
    NoteScan scan;
    for (uint32_t height = 1; height < nodeHeight(); ++height) {
      Block block;
      EXPECT_TRUE(nodeCore().getBlockByHash(nodeCore().getBlockIdByHeight(height), block));
      std::vector<Transaction> transactions{block.baseTransaction};
      for (const Crypto::Hash& hash : block.transactionHashes) transactions.push_back(minedTransaction(hash));
      for (const Transaction& tx : transactions) {
        EXPECT_FALSE(carriesPoisonRun(toBinaryArray(tx))) << "height " << height;
        for (const TransactionOutput& output : tx.outputs) {
          if (output.target.type() == typeid(TransactionOutputCommitment)) {
            if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) ADD_FAILURE() << "legacy commitment at height " << height;
            continue;
          }
          if (output.target.type() != typeid(TransactionOutputNote)) continue;
          const TransactionOutputNote& note = boost::get<TransactionOutputNote>(output.target);
          ++scan.notes;
          scan.terms.insert(note.term);
          EXPECT_EQ(Crypto::SIGNATURE_SCHEME_ED25519, note.scheme);
          EXPECT_TRUE(Crypto::check_key(note.key));
          EXPECT_TRUE(isRecognizedNoteTerm(note.term)) << note.term;
          EXPECT_EQ(expectedNoteOutputSize(output), toBinaryArray(output).size());
          EXPECT_GE(block.majorVersion, BLOCK_MAJOR_VERSION_11);
        }
      }
    }
    return scan;
  }

  Transaction minedTransaction(const Crypto::Hash& hash) {
    Transaction mined;
    EXPECT_TRUE(nodeCore().getTransaction(hash, mined, true));
    return mined;
  }

  size_t coinbaseOutputsBelowTheSmallestNote() {
    size_t count = 0;
    for (uint32_t height = 1; height < nodeHeight(); ++height) {
      Block block;
      EXPECT_TRUE(nodeCore().getBlockByHash(nodeCore().getBlockIdByHeight(height), block));
      for (const auto& output : block.baseTransaction.outputs) {
        count += output.amount < smallestNote(AssetType::XFG) ? 1 : 0;
      }
    }
    return count;
  }

  size_t keyInputsBelowTheSmallestNote() {
    size_t count = 0;
    for (uint32_t height = 1; height < nodeHeight(); ++height) {
      Block block;
      EXPECT_TRUE(nodeCore().getBlockByHash(nodeCore().getBlockIdByHeight(height), block));
      for (const Crypto::Hash& hash : block.transactionHashes) {
        for (const auto& input : minedTransaction(hash).inputs) {
          if (input.type() == typeid(KeyInput) && boost::get<KeyInput>(input).amount < smallestNote(AssetType::XFG)) ++count;
        }
      }
    }
    return count;
  }

  uint64_t keyInputTotal(const Transaction& tx) {
    uint64_t total = 0;
    for (const auto& input : tx.inputs) {
      if (input.type() == typeid(KeyInput)) {
        total += boost::get<KeyInput>(input).amount;
      }
    }
    return total;
  }

  uint64_t keyOutputTotal(const Transaction& tx) {
    uint64_t total = 0;
    for (const auto& output : tx.outputs) {
      if (output.target.type() == typeid(KeyOutput)) {
        total += output.amount;
      }
    }
    return total;
  }

  uint64_t xfgOf(ScenarioWallet& w) { return w.wallet.actualBalance() + w.wallet.pendingBalance(); }
  uint64_t heatOf(ScenarioWallet& w) { return w.wallet.actualHeatBalance() + w.wallet.pendingHeatBalance(); }

  std::string minerAddress;

  uint32_t firstMintHeight() const {
    return currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 3;
  }

  uint32_t firstAliasHeight() const {
    return currency.upgradeHeight(BLOCK_MAJOR_VERSION_12) + 2;
  }

  void enterAliasEra() {
    ASSERT_TRUE(mineTo(minerAddress, firstAliasHeight()));
    ASSERT_TRUE(syncAll());
  }

  Logging::ConsoleLogger logger;
  Currency currency;
  const uint64_t chainClockStart = static_cast<uint64_t>(std::time(nullptr)) - kChainClockLeadSeconds;
  std::string dataDir;
  std::unique_ptr<Tests::InProcTestNode> node;
  std::unique_ptr<INode> inode;
  std::vector<std::unique_ptr<ScenarioWallet>> wallets;
};

}  // namespace

// Mint: the minter's wallet shows exactly the HEAT it asked for, and the node's
// HEAT supply grows by that HEAT plus the premium HEAT minted to AuntPoL.
TEST_F(HeatWalletScenario, MintedHeatReachesTheWalletAndTheSupply) {
  ScenarioWallet& minter = addWallet();
  const std::string address = minter.wallet.getAddress();
  ASSERT_TRUE(mineTo(address, firstMintHeight()));
  ASSERT_TRUE(syncAll());
  ASSERT_GT(minter.wallet.actualBalance(), kMintBurnXfg + currency.minimumFee());

  const HeatMintQuote quote = quoteHeatMint(*inode, kMintBurnXfg);
  ASSERT_GT(quote.heatToMinter, 0u);
  const uint64_t minted = payable(quote.heatToMinter);
  const uint64_t supplyBefore = nodeCore().getHeatMetrics().heatSupply;

  const TransactionId mint = minter.wallet.mintHeatV10(kMintBurnXfg, quote.heatToMinter, currency.minimumFee(), 0);
  ASSERT_NE(WALLET_LEGACY_INVALID_TRANSACTION_ID, mint);
  ASSERT_FALSE(minter.events.waitSendResult(mint));

  ASSERT_TRUE(mineBlocks(address, 2));
  ASSERT_TRUE(syncAll());

  EXPECT_EQ(minted, minter.wallet.actualHeatBalance() + minter.wallet.pendingHeatBalance());
  const uint64_t supplyAfter = nodeCore().getHeatMetrics().heatSupply;
  EXPECT_EQ(minted + quote.premiumHeat, supplyAfter - supplyBefore);
}

// Send HEAT: the recipient's wallet shows exactly the amount sent, and the
// sender keeps the rest of its HEAT.
TEST_F(HeatWalletScenario, SentHeatArrivesInTheOtherWallet) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  ASSERT_TRUE(syncAll());
  const uint64_t minted = mintFor(sender, kMintBurnXfg);
  ASSERT_EQ(minted, sender.wallet.actualHeatBalance());

  const uint64_t sent = payable(minted / 3);
  expectSent(sender, sender.wallet.sendHeatV10(addressOf(recipient), sent, currency.minimumFee(), 0));
  confirm();

  EXPECT_EQ(sent, recipient.wallet.actualHeatBalance());
  EXPECT_EQ(minted - sent, sender.wallet.actualHeatBalance() + sender.wallet.pendingHeatBalance());
}

// Sell HEAT on Hearth: the pool takes the HEAT, and the seller receives the
// quoted XFG and pays only the network fee.
TEST_F(HeatWalletScenario, SoldHeatPaysXfgFromThePool) {
  ScenarioWallet& seller = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(seller, kMintBurnXfg);
  const uint64_t xfgBefore = seller.wallet.actualBalance() + seller.wallet.pendingBalance();
  const ICore::AmmPoolInfo poolBefore = pool();

  const uint64_t sold = payable(minted / 2);
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, sold);
  ASSERT_GT(xfgOut, 0u);
  const TransactionId sale = seller.wallet.ammSwapV10(1, sold, xfgOut, xfgOut, currency.minimumFee(), 0);
  expectSent(seller, sale);
  confirm();

  EXPECT_EQ(minted - sold, seller.wallet.actualHeatBalance() + seller.wallet.pendingHeatBalance());
  EXPECT_EQ(xfgBefore + xfgOut - recordedFee(seller, sale), seller.wallet.actualBalance() + seller.wallet.pendingBalance());
  const ICore::AmmPoolInfo poolAfter = pool();
  EXPECT_GT(poolAfter.reserveHeat, poolBefore.reserveHeat);
  EXPECT_LE(poolAfter.reserveXfg, poolBefore.reserveXfg - xfgOut);
}

// LP add then remove: the pool mints the quoted shares, and removing them pays
// the quoted XFG and HEAT back to the provider.
TEST_F(HeatWalletScenario, LiquidityAddedThenRemovedReturnsToTheProvider) {
  ScenarioWallet& provider = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(provider, kMintBurnXfg);
  const ICore::AmmPoolInfo poolBefore = pool();
  const uint64_t providerSharesBefore = providerLpShares();

  const uint64_t heatIn = payable(minted / 2);
  const uint64_t xfgIn = static_cast<uint64_t>(
      (static_cast<uint128_t>(heatIn) * poolBefore.reserveXfg) / poolBefore.reserveHeat);
  const uint64_t shares = quoteLpAddShares(*inode, xfgIn, heatIn);
  ASSERT_GT(shares, 0u);
  expectSent(provider, provider.wallet.lpAddV10(xfgIn, heatIn, shares, currency.minimumFee(), 0));
  confirm();
  EXPECT_EQ(providerSharesBefore + shares, providerLpShares());
  EXPECT_EQ(minted - heatIn, provider.wallet.actualHeatBalance() + provider.wallet.pendingHeatBalance());

  const uint64_t xfgBeforeRemove = provider.wallet.actualBalance() + provider.wallet.pendingBalance();
  const LpRemovePayout payout = quoteLpRemovePayout(*inode, shares);
  const TransactionId removal = provider.wallet.lpRemoveV10(shares, payout.xfg, payout.heat, currency.minimumFee(), 0);
  expectSent(provider, removal);
  confirm();
  EXPECT_EQ(providerSharesBefore, providerLpShares());
  EXPECT_EQ(minted - heatIn + payable(payout.heat), provider.wallet.actualHeatBalance() + provider.wallet.pendingHeatBalance());
  EXPECT_EQ(xfgBeforeRemove + payout.xfg - recordedFee(provider, removal),
            provider.wallet.actualBalance() + provider.wallet.pendingBalance());
}

TEST_F(HeatWalletScenario, PoppingPoolTransactionsRestoresTheLockedPoolTotals) {
  ScenarioWallet& provider = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(provider, kMintBurnXfg);

  std::map<uint32_t, std::pair<uint64_t, uint64_t>> lockedAtHeight;
  const auto record = [&] {
    const Blockchain& chain = nodeCore().get_blockchain_storage();
    lockedAtHeight[nodeHeight()] = {chain.getPoolLockedXfg(), chain.getPoolLockedHeat()};
  };
  const auto mineAndRecordEveryHeight = [&] {
    for (uint32_t block = 0; block < kConfirmationBlocks; ++block) {
      ASSERT_TRUE(mineBlocks(minerAddress, 1));
      record();
    }
    ASSERT_TRUE(syncAll());
  };
  record();

  const ICore::AmmPoolInfo before = pool();
  const uint64_t heatIn = payable(minted / 4);
  const uint64_t xfgIn =
      static_cast<uint64_t>((static_cast<uint128_t>(heatIn) * before.reserveXfg) / before.reserveHeat);
  const uint64_t shares = quoteLpAddShares(*inode, xfgIn, heatIn);
  expectSent(provider, provider.wallet.lpAddV10(xfgIn, heatIn, shares, currency.minimumFee(), 0));
  mineAndRecordEveryHeight();

  const uint64_t heatSold = payable(minted / 8);
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, heatSold);
  expectSent(provider, provider.wallet.ammSwapV10(1, heatSold, xfgOut, xfgOut, currency.minimumFee(), 0));
  mineAndRecordEveryHeight();

  const uint64_t heatBought = payable(quoteSwapOutput(*inode, 0, 20 * parameters::COIN));
  expectSent(provider,
             provider.wallet.ammSwapV10(0, 20 * parameters::COIN, heatBought, heatBought, currency.minimumFee(), 0));
  mineAndRecordEveryHeight();

  EXPECT_GT(lockedAtHeight.rbegin()->second.first, 0u);
  EXPECT_GT(lockedAtHeight.rbegin()->second.second, 0u);
  wallets.clear();
  for (auto recorded = std::next(lockedAtHeight.rbegin()); recorded != lockedAtHeight.rend(); ++recorded) {
    ASSERT_TRUE(nodeCore().rollback_chain_to(recorded->first - 1));
    ASSERT_EQ(recorded->first, nodeCore().get_current_blockchain_height());
    const Blockchain& chain = nodeCore().get_blockchain_storage();
    EXPECT_EQ(recorded->second.first, chain.getPoolLockedXfg()) << "height " << recorded->first;
    EXPECT_EQ(recorded->second.second, chain.getPoolLockedHeat()) << "height " << recorded->first;
  }
}

// A wallet saved and reopened shows the same XFG and HEAT without a rescan.
TEST_F(HeatWalletScenario, ReopenedWalletKeepsItsHeat) {
  ScenarioWallet& holder = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(holder, kMintBurnXfg);
  const uint64_t xfg = holder.wallet.actualBalance();

  std::stringstream saved;
  {
    WalletEvents saveEvents;
    holder.wallet.addObserver(&saveEvents);
    holder.wallet.save(saved, true, true);
    ASSERT_TRUE(saveEvents.waitSaved());
    holder.wallet.removeObserver(&saveEvents);
  }

  WalletLegacy reopened(currency, *inode, logger);
  WalletEvents reopenedEvents;
  reopened.addObserver(&reopenedEvents);
  reopened.initAndLoad(saved, "scenario");
  const std::error_code loadResult = reopenedEvents.waitInitialised();
  ASSERT_FALSE(loadResult) << loadResult.message();
  // A wallet reopened at the tip has nothing to sync and reports no progress.
  const auto heatNow = [&] { return reopened.actualHeatBalance() + reopened.pendingHeatBalance(); };
  EXPECT_TRUE(eventually([&] { return heatNow() == minted && reopened.actualBalance() == xfg; }));
  EXPECT_EQ(minted, heatNow());
  EXPECT_EQ(xfg, reopened.actualBalance());
  reopened.removeObserver(&reopenedEvents);
  reopened.shutdown();
}

// Reset rescans the chain and rebuilds the same XFG and HEAT, including after a
// HEAT send renumbered the wallet's records (reset used to keep stale deposits).
TEST_F(HeatWalletScenario, ResetWalletRescansToTheSameBalances) {
  ScenarioWallet& holder = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  ASSERT_TRUE(syncAll());
  const uint64_t minted = mintFor(holder, kMintBurnXfg);
  expectSent(holder, holder.wallet.sendHeatV10(addressOf(recipient), payable(minted / 4), currency.minimumFee(), 0));
  confirm();
  const uint64_t heat = holder.wallet.actualHeatBalance() + holder.wallet.pendingHeatBalance();
  const uint64_t xfg = holder.wallet.actualBalance() + holder.wallet.pendingBalance();

  const size_t transactions = holder.wallet.getTransactionCount();
  holder.wallet.reset();
  const auto heatNow = [&] { return holder.wallet.actualHeatBalance() + holder.wallet.pendingHeatBalance(); };
  const auto xfgNow = [&] { return holder.wallet.actualBalance() + holder.wallet.pendingBalance(); };
  EXPECT_TRUE(eventually([&] {
    return holder.wallet.getTransactionCount() == transactions && heatNow() == heat && xfgNow() == xfg;
  }));
  EXPECT_EQ(transactions, holder.wallet.getTransactionCount());
  EXPECT_EQ(heat, heatNow());
  EXPECT_EQ(xfg, xfgNow());
}

// Buy HEAT on Hearth: the buyer receives the quoted HEAT and pays the XFG in and the fee.
TEST_F(HeatWalletScenario, BoughtHeatArrivesFromThePool) {
  ScenarioWallet& buyer = fundedActor(kActorFunding);
  const uint64_t xfgBefore = xfgOf(buyer);
  const uint64_t spent = 50 * parameters::COIN;
  const uint64_t heatOut = payable(quoteSwapOutput(*inode, 0, spent));
  ASSERT_GT(heatOut, 0u);
  const TransactionId purchase = buyer.wallet.ammSwapV10(0, spent, heatOut, heatOut, currency.minimumFee(), 0);
  expectSent(buyer, purchase);
  confirm();
  EXPECT_EQ(heatOut, heatOf(buyer));
  EXPECT_EQ(xfgBefore - spent - recordedFee(buyer, purchase), xfgOf(buyer));
}

// funsa: XFG and HEAT sent to a V2 subaddress are credited to the wallet that derived
// it, and that wallet can spend them.
TEST_F(HeatWalletScenario, FunsaSubaddressReceivesAndSpendsXfgAndHeat) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  const std::string funsa = recipient.wallet.registerSubAddress(0, 1);
  ASSERT_EQ(0, funsa.compare(0, 4, "Tsub")) << "testnet V2 subaddress prefix";
  AccountPublicAddress funsaAddress;
  bool isSubaddress = false;
  ASSERT_TRUE(currency.parseAccountAddressString(funsa, funsaAddress, isSubaddress));
  ASSERT_TRUE(isSubaddress);
  const uint64_t minted = mintFor(sender, kMintBurnXfg);

  const uint64_t xfgSent = 20 * parameters::COIN;
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer toFunsa{funsa, static_cast<int64_t>(xfgSent)};
  expectSent(sender, sender.wallet.sendTransaction(transactionSecret, toFunsa, currency.minimumFee(), "", 0));
  const uint64_t heatSent = payable(minted / 4);
  const TransactionId heatSend = sender.wallet.sendHeatV10(funsaAddress, heatSent, currency.minimumFee(), 0, true);
  expectSent(sender, heatSend);
  expectReadsLikeAnyPayment(sender, heatSend);
  confirm();

  EXPECT_EQ(xfgSent, xfgOf(recipient));
  ASSERT_EQ(heatSent, heatOf(recipient));

  const uint64_t heatReturned = payable(heatSent / 2);
  const uint64_t senderHeatBefore = heatOf(sender);
  AccountPublicAddress senderAddress;
  ASSERT_TRUE(currency.parseAccountAddressString(sender.wallet.getAddress(), senderAddress, isSubaddress));
  const TransactionId giveBack = recipient.wallet.sendHeatV10(senderAddress, heatReturned, currency.minimumFee(), 0, false);
  expectSent(recipient, giveBack);
  confirm();
  EXPECT_EQ(senderHeatBefore + heatReturned, heatOf(sender));
  EXPECT_EQ(heatSent - heatReturned, heatOf(recipient));
  EXPECT_EQ(xfgSent - recordedFee(recipient, giveBack), xfgOf(recipient));
}

// Wallets build v11-shaped transactions while the next block is still v10; a
// note fusion is valid in neither, so it is refused naming the first v11 height.
TEST_F(HeatWalletScenario, ANoteFusionIsRefusedUntilTheNextBlockIsV11) {
  ScenarioWallet& actor = addWallet();
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  ASSERT_LE(nodeHeight() + 1, currency.upgradeHeight(BLOCK_MAJOR_VERSION_11));
  const std::string refusal = v11OnlyFormRefusal(currency, "A note fusion");
  try {
    actor.wallet.sendFusionTransaction({}, currency.minimumFee());
    ADD_FAILURE() << "the fusion was not refused";
  } catch (const std::system_error& refused) {
    EXPECT_NE(std::string::npos, std::string(refused.what()).find(refusal)) << refused.what();
  }
}

// Sending the whole balance needs only the floor of the transaction's own
// outputs as fee, not the fee headroom for the most change notes; the record
// holds the fee the transaction pays.
TEST_F(HeatWalletScenario, SendingTheWholeBalanceNeedsOnlyTheFloorAsFee) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  ASSERT_TRUE(syncAll());
  const uint8_t version = rules();
  uint64_t fee = currency.minimumFee(version, 1);
  for (int attempt = 0; attempt < 8; ++attempt) {
    uint64_t unpaid = 0;
    const size_t notes = xfgOutputAmounts(currency, kActorFunding - fee, version, unpaid).size();
    const uint64_t floor = currency.minimumFee(version, notes);
    if (floor == fee) break;
    fee = floor;
  }
  const uint64_t amount = kActorFunding - fee;
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer all{recipient.wallet.getAddress(), static_cast<int64_t>(amount)};
  const TransactionId sent = sender.wallet.sendTransaction(transactionSecret, all, fee, "", 0);
  expectSent(sender, sent);
  confirm();
  EXPECT_EQ(0u, xfgOf(sender));
  EXPECT_EQ(amount, xfgOf(recipient));

  WalletLegacyTransaction record;
  ASSERT_TRUE(sender.wallet.getTransaction(sent, record));
  const Transaction mined = minedTransaction(record.hash);
  EXPECT_EQ(fee, record.fee);
  EXPECT_EQ(keyInputTotal(mined) - keyOutputTotal(mined), record.fee);
}

// From v11 the smallest note (0.0001 XFG) is spendable: a wallet holding nothing
// else pays from it, with the fee taken from the same notes.
TEST_F(HeatWalletScenario, OnlySmallestNotesStillPayFromV11) {
  ScenarioWallet& funder = fundedActor(kActorFunding);
  ScenarioWallet& holder = addWallet();
  ASSERT_TRUE(syncAll());
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  const size_t noteCount = 20;
  const uint64_t note = smallestNote(AssetType::XFG);
  Crypto::SecretKey transactionSecret;
  std::vector<WalletLegacyTransfer> notes = smallestNotesTo(holder.wallet.getAddress(), noteCount);
  expectSent(funder, funder.wallet.sendTransaction(transactionSecret, notes, 0, "", 0));
  confirm();
  ASSERT_EQ(noteCount * note, holder.wallet.actualBalance());

  WalletLegacyTransfer payment{funder.wallet.getAddress(), static_cast<int64_t>(note)};
  const TransactionId sent = holder.wallet.sendTransaction(transactionSecret, payment, currency.minimumFee(), "", 0);
  expectSent(holder, sent);
  confirm();
  const uint64_t fee = recordedFee(holder, sent);
  EXPECT_EQ(noteCount * note - note - fee, xfgOf(holder));
  WalletLegacyTransaction record;
  ASSERT_TRUE(holder.wallet.getTransaction(sent, record));
  expectEveryKeyOutputIsANote(minedTransaction(record.hash));
}

// Mining before v11 pays the miner coinbase outputs below the smallest note, each
// of an amount no other output has, so no decoys exist for them. From v11 the
// wallet selects 0.0001 XFG notes but must leave those outputs alone: spending
// one reveals it, or fails the send when decoys are required. The funding send
// (no decoys) and the send with decoys both come from the miner holding them.
TEST_F(HeatWalletScenario, LegacyOutputsBelowTheSmallestNoteStayUnselectedWhenSendingWithDecoys) {
  ScenarioWallet& recipient = fundedActor(kActorFunding);
  ScenarioWallet& miner = *wallets.front();
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  ASSERT_GT(coinbaseOutputsBelowTheSmallestNote(), 0u);
  const uint64_t payment = 10 * parameters::COIN;
  const uint64_t mixIn = 3;
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer transfer{recipient.wallet.getAddress(), static_cast<int64_t>(payment)};
  const TransactionId sent = miner.wallet.sendTransaction(transactionSecret, transfer, currency.minimumFee(), "", mixIn);
  expectSent(miner, sent);
  confirm();
  EXPECT_EQ(0u, keyInputsBelowTheSmallestNote());
}

// The smallest note itself is selectable with decoys from v11: its own amount
// has plenty of outputs to draw a ring from.
TEST_F(HeatWalletScenario, SmallestNotesPayWithDecoysFromV11) {
  ScenarioWallet& funder = fundedActor(kActorFunding);
  ScenarioWallet& holder = addWallet();
  ASSERT_TRUE(syncAll());
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  const size_t noteCount = 20;
  const uint64_t note = smallestNote(AssetType::XFG);
  const uint64_t mixIn = 3;
  Crypto::SecretKey transactionSecret;
  std::vector<WalletLegacyTransfer> notes = smallestNotesTo(holder.wallet.getAddress(), noteCount);
  expectSent(funder, funder.wallet.sendTransaction(transactionSecret, notes, 0, "", 0));
  confirm();
  ASSERT_EQ(noteCount * note, holder.wallet.actualBalance());

  WalletLegacyTransfer payment{funder.wallet.getAddress(), static_cast<int64_t>(note)};
  const TransactionId sent = holder.wallet.sendTransaction(transactionSecret, payment, currency.minimumFee(), "", mixIn);
  expectSent(holder, sent);
  confirm();
  WalletLegacyTransaction record;
  ASSERT_TRUE(holder.wallet.getTransaction(sent, record));
  const Transaction mined = minedTransaction(record.hash);
  ASSERT_FALSE(mined.inputs.empty());
  for (const auto& input : mined.inputs) {
    ASSERT_EQ(typeid(KeyInput), input.type());
    const KeyInput& spent = boost::get<KeyInput>(input);
    EXPECT_EQ(note, spent.amount);
    EXPECT_GT(spent.outputIndexes.size(), 1u) << "the input carries no decoys";
  }
}

// At v11 a plain send, a HEAT mint and a HEAT send each mine only notes of
// their asset, and the wallet's recorded fee covers the output-count floor.
TEST_F(HeatWalletScenario, EveryOutputOfSendMintAndHeatSendIsANoteAtV11) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  enterAliasEra();
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  const auto expectNotesAndFloor = [this](ScenarioWallet& owner, TransactionId id) {
    expectSent(owner, id);
    confirm();
    WalletLegacyTransaction record;
    ASSERT_TRUE(owner.wallet.getTransaction(id, record));
    const Transaction mined = minedTransaction(record.hash);
    size_t keyOutputs = 0;
    for (const auto& output : mined.outputs) {
      if (output.target.type() != typeid(KeyOutput)) continue;
      ++keyOutputs;
      const AssetType asset = Currency::classifyOutputAsset(output.target, 0);
      EXPECT_TRUE(isCanonicalNote(asset, output.amount)) << output.amount;
    }
    EXPECT_GT(keyOutputs, 0u);
    EXPECT_GE(record.fee, currency.minimumFee(BLOCK_MAJOR_VERSION_11, mined.outputs.size()));
  };

  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer payment{recipient.wallet.getAddress(), static_cast<int64_t>(12345000)};
  expectNotesAndFloor(sender, sender.wallet.sendTransaction(transactionSecret, payment, currency.minimumFee(), "", 0));

  const HeatMintQuote quote = quoteHeatMint(*inode, kMintBurnXfg);
  ASSERT_GT(quote.heatToMinter, 0u);
  expectNotesAndFloor(sender, sender.wallet.mintHeatV10(kMintBurnXfg, quote.heatToMinter, currency.minimumFee(), 0));
  const uint64_t heat = sender.wallet.actualHeatBalance();
  ASSERT_GT(heat, 0u);
  expectNotesAndFloor(sender, sender.wallet.sendHeatV10(addressOf(recipient), payable(heat / 3), currency.minimumFee(), 0));
}

TEST_F(HeatWalletScenario, EveryNoteOutputHoldsOnlyValuesTheWalletSet) {
  PoisonedHeap poisonedHeap;
  poisonTheStack();
  ScenarioWallet& actor = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  enterAliasEra();
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);

  poisonTheStack();
  const uint64_t minted = mintFor(actor, kMintBurnXfg);
  ASSERT_GT(minted, 0u);
  Crypto::SecretKey transactionSecret;
  poisonTheStack();
  WalletLegacyTransfer payment{recipient.wallet.getAddress(), static_cast<int64_t>(12345000)};
  expectSent(actor, actor.wallet.sendTransaction(transactionSecret, payment, currency.minimumFee(), "", 0));
  confirm();
  poisonTheStack();
  expectSent(actor, actor.wallet.sendHeatV10(addressOf(recipient), payable(minted / 4), currency.minimumFee(), 0));
  confirm();

  const uint64_t sold = payable(minted / 4);
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, sold);
  ASSERT_GT(xfgOut, 0u);
  poisonTheStack();
  expectSent(actor, actor.wallet.ammSwapV10(1, sold, xfgOut, xfgOut, currency.minimumFee(), 0));
  confirm();

  const uint64_t bought = payable(quoteSwapOutput(*inode, 0, 20 * parameters::COIN));
  ASSERT_GT(bought, 0u);
  poisonTheStack();
  expectSent(actor, actor.wallet.ammSwapV10(0, 20 * parameters::COIN, bought, bought, currency.minimumFee(), 0));
  confirm();

  const ICore::AmmPoolInfo poolBefore = pool();
  const uint64_t heatIn = payable(minted / 8);
  const uint64_t xfgIn = static_cast<uint64_t>(
      (static_cast<uint128_t>(heatIn) * poolBefore.reserveXfg) / poolBefore.reserveHeat);
  const uint64_t shares = quoteLpAddShares(*inode, xfgIn, heatIn);
  ASSERT_GT(shares, 0u);
  poisonTheStack();
  expectSent(actor, actor.wallet.lpAddV10(xfgIn, heatIn, shares, currency.minimumFee(), 0));
  confirm();
  const LpRemovePayout payout = quoteLpRemovePayout(*inode, shares);
  poisonTheStack();
  expectSent(actor, actor.wallet.lpRemoveV10(shares, payout.xfg, payout.heat, currency.minimumFee(), 0));
  confirm();

  const NoteScan scan = scanChainNotes();
  EXPECT_GT(scan.notes, 0u);
  EXPECT_TRUE(scan.terms.count(parameters::HEAT_TERM)) << "no HEAT note was mined";
  EXPECT_TRUE(scan.terms.count(parameters::DEPOSIT_TERM_LP)) << "no LP share note was mined";
}

// walletd (WalletGreen) on the scenario node. It runs on this thread's
// dispatcher, so waiting for it sleeps on that dispatcher.
class GreenScenarioWallet {
public:
  GreenScenarioWallet(const Currency& currency, INode& node, Logging::ILogger& logger, const std::string& path)
      : timer(dispatcher), wallet(dispatcher, currency, node, logger), api(wallet) {
    api.initialize(path, "pass");
    address = api.createAddress();
    eventReader.spawn([this] { readEvents(); });
  }
  ~GreenScenarioWallet() {
    eventReader.interrupt();
    eventReader.wait();
    api.shutdown();
  }

  bool waitSyncedTo(uint32_t blockCount) {
    for (int attempt = 0; attempt < kGreenSyncAttempts; ++attempt) {
      if (api.getBlockCount() >= blockCount && creditedBlockCount >= blockCount) {
        return true;
      }
      timer.sleep(std::chrono::milliseconds(50));
    }
    return false;
  }

  uint64_t xfg() const { return api.getActualBalance() + api.getPendingBalance(); }
  uint64_t heat() const { return api.getUnlockedHeatBalance() + api.getLockedHeatBalance(); }

  System::Dispatcher dispatcher;
  System::Timer timer;
  WalletGreen wallet;
  IWallet& api;
  std::string address;

private:
  static const int kGreenSyncAttempts = 1200;

  // The wallet counts a block before it credits the block's payments; its
  // progress event comes after both.
  void readEvents() {
    try {
      while (true) {
        const WalletEvent event = api.getEvent();
        if (event.type == WalletEventType::SYNC_PROGRESS_UPDATED) {
          creditedBlockCount = std::max(creditedBlockCount, event.synchronizationProgressUpdated.processedBlockCount);
        }
      }
    } catch (const System::InterruptedException&) {
    }
  }

  uint32_t creditedBlockCount = 0;
  System::ContextGroup eventReader{dispatcher};
};

// walletd funded by a console wallet: each walletd scenario starts here.
class WalletdScenario : public HeatWalletScenario {
protected:
  std::unique_ptr<GreenScenarioWallet> fundedWalletd(uint64_t xfg) {
    ScenarioWallet& funder = fundedActor(kActorFunding);
    std::unique_ptr<GreenScenarioWallet> green(
        new GreenScenarioWallet(currency, *inode, logger, dataDir + "/walletd.wallet"));
    Crypto::SecretKey transactionSecret;
    WalletLegacyTransfer funding{green->address, static_cast<int64_t>(xfg)};
    expectSent(funder, funder.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
    confirmWith(*green);
    EXPECT_EQ(xfg, green->xfg());
    return green;
  }

  uint64_t recordedFeeOfLast(GreenScenarioWallet& green) {
    return green.api.getTransaction(green.api.getTransactionCount() - 1).fee;
  }

  void confirmWith(GreenScenarioWallet& green) {
    confirm();
    ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  }

  // XFG the wallet put into the transaction beyond `spent`, plus what commitments paid it, less what came back
  // as notes: the miner's fee and any change too small to be a note.
  uint64_t feeOfXfgTransaction(const std::string& hex, uint64_t spent, uint64_t received) {
    const Transaction tx = minedTransaction(hashOf(hex));
    const uint64_t inflow = keyInputTotal(tx) + received;
    const uint64_t outflow = keyOutputTotal(tx) + spent;
    EXPECT_GE(inflow, outflow);
    const uint64_t fee = inflow - outflow;
    EXPECT_GE(fee, currency.minimumFee(BLOCK_MAJOR_VERSION_11, tx.outputs.size()));
    return fee;
  }

  uint64_t feesOfPayoutsSince(GreenScenarioWallet& green, size_t firstTransaction, uint64_t declared) {
    uint64_t inflow = declared;
    uint64_t outflow = 0;
    uint64_t floor = 0;
    for (size_t index = firstTransaction; index < green.api.getTransactionCount(); ++index) {
      const Transaction tx = minedTransaction(green.api.getTransaction(index).hash);
      inflow += keyInputTotal(tx);
      outflow += keyOutputTotal(tx);
      floor += currency.minimumFee(BLOCK_MAJOR_VERSION_11, tx.outputs.size());
    }
    EXPECT_GE(inflow, outflow + floor);
    return inflow - outflow;
  }

  Crypto::Hash placedOrderId(const std::string& placementHash) {
    Transaction placement;
    EXPECT_TRUE(nodeCore().getTransaction(hashOf(placementHash), placement, true));
    std::vector<TransactionExtraField> fields;
    parseTransactionExtra(placement.extra, fields);
    for (const auto& field : fields) {
      if (field.type() == typeid(TransactionExtraLimitDeposit)) {
        return boost::get<TransactionExtraLimitDeposit>(field).orderId;
      }
    }
    ADD_FAILURE() << "the placement carries no limit deposit";
    return Crypto::Hash{};
  }

  // What walletd's auto-withdraw does after each sync (WalletService).
  size_t autoWithdrawEndedOrders(GreenScenarioWallet& green) {
    const auto due = limitOrdersDueForWithdraw(walletOrderHistory(green.api), nodeHeight() + 1);
    for (const auto& orderId : due) {
      std::string withdrawal;
      green.wallet.cancelLimitOrderV13(orderId, currency.minimumFee(), 0, withdrawal, false);
    }
    return due.size();
  }
};

// walletd buys HEAT on Hearth and sells it back; each side pays exactly the
// curve's quote, and walletd's XFG balance never counts HEAT.
TEST_F(WalletdScenario, BuysAndSellsHeatAtTheQuote) {
  const uint64_t funding = 300 * parameters::COIN;
  auto green = fundedWalletd(funding);
  const uint64_t spent = 50 * parameters::COIN;
  const uint64_t heatOut = payable(quoteSwapOutput(*inode, 0, spent));
  ASSERT_GT(heatOut, 0u);
  std::string buy;
  green->wallet.ammSwapV10(0, spent, heatOut, heatOut, currency.minimumFee(), 0, buy);
  confirmWith(*green);
  EXPECT_EQ(heatOut, green->heat());
  const uint64_t xfgAfterBuy = funding - spent - feeOfXfgTransaction(buy, spent, 0);
  EXPECT_EQ(xfgAfterBuy, green->xfg());

  const uint64_t heatSold = payable(heatOut / 2);
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, heatSold);
  ASSERT_GT(xfgOut, 0u);
  std::string sell;
  green->wallet.ammSwapV10(1, heatSold, xfgOut, xfgOut, currency.minimumFee(), 0, sell);
  confirmWith(*green);
  EXPECT_EQ(heatOut - heatSold, green->heat());
  EXPECT_EQ(xfgAfterBuy + xfgOut - feeOfXfgTransaction(sell, 0, xfgOut), green->xfg());
  EXPECT_EQ(feeOfXfgTransaction(sell, 0, xfgOut), recordedFeeOfLast(*green));
}

TEST_F(WalletdScenario, WalletdNoteOutputsHoldOnlyValuesTheWalletSet) {
  PoisonedHeap poisonedHeap;
  poisonTheStack();
  auto green = fundedWalletd(300 * parameters::COIN);
  enterAliasEra();
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(green->waitSyncedTo(nodeHeight()));
  const uint64_t spent = 50 * parameters::COIN;
  const uint64_t heatOut = payable(quoteSwapOutput(*inode, 0, spent));
  ASSERT_GT(heatOut, 0u);
  std::string buy;
  poisonTheStack();
  green->wallet.ammSwapV10(0, spent, heatOut, heatOut, currency.minimumFee(), 0, buy);
  confirmWith(*green);
  const uint64_t heatSold = payable(heatOut / 2);
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, heatSold);
  ASSERT_GT(xfgOut, 0u);
  std::string sell;
  poisonTheStack();
  green->wallet.ammSwapV10(1, heatSold, xfgOut, xfgOut, currency.minimumFee(), 0, sell);
  confirmWith(*green);
  std::string placement;
  poisonTheStack();
  green->wallet.placeLimitOrderV13(1, 10 * parameters::COIN, poolPriceTimes(1000), nodeHeight() + 200,
                                   currency.minimumFee(), 0, placement);
  confirmWith(*green);

  const NoteScan scan = scanChainNotes();
  EXPECT_GT(scan.notes, 0u);
  EXPECT_TRUE(scan.terms.count(parameters::HEAT_TERM)) << "no HEAT note was mined";
}

// walletd SELL_XFG order priced under the pool fills; withdrawing pays the HEAT
// proceeds and any unfilled XFG. An order priced over the pool is stopped and
// found by walletd's auto-withdraw, which returns its escrow.
TEST_F(WalletdScenario, LimitOrdersFillStopAndWithdraw) {
  auto green = fundedWalletd(300 * parameters::COIN);
  enterAliasEra();
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(green->waitSyncedTo(nodeHeight()));
  const uint64_t escrow = 10 * parameters::COIN;

  std::string filledPlacement;
  green->wallet.placeLimitOrderV13(1, escrow, poolPriceTimes(90), nodeHeight() + 200, currency.minimumFee(), 0,
                                   filledPlacement);
  confirmWith(*green);
  const Crypto::Hash filledId = placedOrderId(filledPlacement);
  const ICore::LimitOrderEntry filled = nodeOrder(filledId);
  ASSERT_GT(filled.proceedsHeat, 0u) << "the order filled against the pool";
  const uint64_t xfgBefore = green->xfg();
  const uint64_t heatBefore = green->heat();
  std::string withdrawal;
  green->wallet.cancelLimitOrderV13(filledId, currency.minimumFee(), 0, withdrawal, false);
  confirmWith(*green);
  EXPECT_TRUE(nodeOrder(filledId).withdrawn);
  EXPECT_EQ(heatBefore + payable(filled.proceedsHeat), green->heat());
  EXPECT_EQ(xfgBefore + filled.amount + filled.proceedsXfg - feeOfXfgTransaction(withdrawal, 0, filled.amount + filled.proceedsXfg), green->xfg());

  std::string restingPlacement;
  green->wallet.placeLimitOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0,
                                   restingPlacement);
  confirmWith(*green);
  const Crypto::Hash restingId = placedOrderId(restingPlacement);
  EXPECT_EQ(0u, nodeOrder(restingId).proceedsHeat);
  const uint64_t xfgWhileResting = green->xfg();
  const size_t firstRestingTransaction = green->api.getTransactionCount();
  std::string stop;
  green->wallet.cancelLimitOrderV13(restingId, currency.minimumFee(), 0, stop, true);
  confirmWith(*green);
  EXPECT_EQ(1u, autoWithdrawEndedOrders(*green));
  confirmWith(*green);
  EXPECT_TRUE(nodeOrder(restingId).withdrawn);
  EXPECT_EQ(xfgWhileResting + escrow - feesOfPayoutsSince(*green, firstRestingTransaction, escrow), green->xfg());
  EXPECT_EQ(0u, autoWithdrawEndedOrders(*green)) << "a withdrawn order is not withdrawn again";
}

// An escrow that is not a whole number of notes pays out in notes; the remainder
// goes to the miner, and the recorded fee of the withdrawal must include it.
TEST_F(WalletdScenario, WithdrawalRecordsTheUnpaidRemainderAsFee) {
  auto green = fundedWalletd(300 * parameters::COIN);
  enterAliasEra();
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(green->waitSyncedTo(nodeHeight()));
  const uint64_t remainder = 234;
  const uint64_t escrow = 10 * parameters::COIN + 1000 + remainder;
  std::string placement;
  green->wallet.placeLimitOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0,
                                   placement);
  confirmWith(*green);
  const Crypto::Hash orderId = placedOrderId(placement);
  ASSERT_EQ(escrow, nodeOrder(orderId).amount);
  ASSERT_EQ(0u, nodeOrder(orderId).proceedsHeat);

  std::string withdrawal;
  green->wallet.cancelLimitOrderV13(orderId, currency.minimumFee(), 0, withdrawal, false);
  confirmWith(*green);
  ASSERT_TRUE(nodeOrder(orderId).withdrawn);
  const Transaction tx = minedTransaction(hashOf(withdrawal));
  const uint64_t surplus = keyInputTotal(tx) + escrow - keyOutputTotal(tx);
  EXPECT_GE(surplus, remainder + currency.minimumFee(BLOCK_MAJOR_VERSION_11, tx.outputs.size()));
  EXPECT_EQ(surplus, recordedFeeOfLast(*green));
}

// walletd dev_donate: the donation is burned and counted for the quarter re-mint.
TEST_F(WalletdScenario, DevDonationIsBurned) {
  const uint64_t funding = 100 * parameters::COIN;
  auto green = fundedWalletd(funding);
  const uint64_t amount = 25 * parameters::COIN;
  const uint64_t burnedBefore = nodeCore().getHeatMetrics().remintBurnedXfg;
  Crypto::Hash donation;
  const std::error_code donated = green->wallet.devDonate(amount, donation);
  ASSERT_FALSE(donated) << donated.message();
  confirmWith(*green);
  EXPECT_EQ(burnedBefore + amount, nodeCore().getHeatMetrics().remintBurnedXfg);
  EXPECT_EQ(funding - amount - feeOfXfgTransaction(Common::podToHex(donation), amount, 0), green->xfg());
}

// walletd holding only smallest notes pays from them from v11.
TEST_F(WalletdScenario, OnlySmallestNotesStillPayFromV11) {
  ScenarioWallet& funder = fundedActor(kActorFunding);
  GreenScenarioWallet green(currency, *inode, logger, dataDir + "/walletd-small-notes.wallet");
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  const size_t noteCount = 20;
  const uint64_t note = smallestNote(AssetType::XFG);
  Crypto::SecretKey transactionSecret;
  std::vector<WalletLegacyTransfer> notes = smallestNotesTo(green.address, noteCount);
  expectSent(funder, funder.wallet.sendTransaction(transactionSecret, notes, 0, "", 0));
  confirmWith(green);
  ASSERT_EQ(noteCount * note, green.xfg());

  TransactionParameters payment;
  payment.destinations.push_back({funder.wallet.getAddress(), note});
  payment.fee = currency.minimumFee();
  payment.mixIn = 0;
  Crypto::SecretKey paymentSecret;
  const size_t sent = green.api.transfer(payment, paymentSecret);
  confirmWith(green);
  const WalletTransaction record = green.api.getTransaction(sent);
  EXPECT_GE(record.fee, currency.minimumFee());
  EXPECT_EQ(noteCount * note - note - record.fee, green.xfg());
  expectEveryKeyOutputIsANote(minedTransaction(record.hash));
}

// A rolled-over CD is a new CD, so the chain wants its creation fee declared and
// paid; the rollover used to omit it and no block would carry the transaction.
TEST_F(WalletdScenario, RolledOverCdIsMinedAtV12) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(sender, kMintBurnXfg);
  // A CD needs a funded yield pool: a Hearth swap fee, minted into the pool at
  // the next epoch boundary, which the climb to v12 crosses.
  const uint64_t swapped = 50 * parameters::COIN;
  const uint64_t swapOutput = payable(quoteSwapOutput(*inode, 0, swapped));
  expectSent(sender, sender.wallet.ammSwapV10(0, swapped, swapOutput, swapOutput, currency.minimumFee(), 0));
  confirm();
  enterAliasEra();
  GreenScenarioWallet green(currency, *inode, logger, dataDir + "/walletd-rollover.wallet");
  AccountPublicAddress greenAddress;
  bool isSubaddress = false;
  ASSERT_TRUE(currency.parseAccountAddressString(green.address, greenAddress, isSubaddress));
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer feeMoney{green.address, static_cast<int64_t>(20 * parameters::COIN)};
  expectSent(sender, sender.wallet.sendTransaction(transactionSecret, feeMoney, currency.minimumFee(), "", 0));
  const uint64_t heatSent = payable(minted / 2);
  expectSent(sender, sender.wallet.sendHeatV10(greenAddress, heatSent, currency.minimumFee(), 0, false));
  confirmWith(green);
  ASSERT_EQ(heatSent, green.heat());

  const uint32_t termEpochs = 1;
  const uint32_t termBlocks = static_cast<uint32_t>(termEpochs * parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  std::string created;
  green.wallet.heatDepositV10(payable(heatSent / 2), termEpochs, 0, currency.minimumFee(), 0, created);
  confirmWith(green);
  ASSERT_TRUE(mineBlocks(minerAddress, termBlocks + kConfirmationBlocks));
  ASSERT_TRUE(syncAll());
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));

  const size_t depositsBefore = green.api.getWalletDepositCount();
  DepositId maturedCd = WALLET_INVALID_DEPOSIT_ID;
  for (DepositId id = 0; id < depositsBefore; ++id) {
    if (green.api.getDeposit(id).term == termBlocks) {
      maturedCd = id;
    }
  }
  ASSERT_NE(WALLET_INVALID_DEPOSIT_ID, maturedCd);

  std::string rolled;
  ASSERT_TRUE(green.wallet.rolloverDeposit(maturedCd, termBlocks, uint64_t(0), rolled));
  confirmWith(green);
  Transaction mined;
  EXPECT_TRUE(nodeCore().getTransaction(hashOf(rolled), mined, false)) << "the rollover was not mined";
  EXPECT_GT(green.api.getWalletDepositCount(), depositsBefore);
}

TEST_F(WalletdScenario, ANoteFusionIsRefusedUntilTheNextBlockIsV11) {
  std::unique_ptr<GreenScenarioWallet> green(
      new GreenScenarioWallet(currency, *inode, logger, dataDir + "/walletd.wallet"));
  ASSERT_LE(nodeHeight() + 1, currency.upgradeHeight(BLOCK_MAJOR_VERSION_11));
  ASSERT_GE(rules(), BLOCK_MAJOR_VERSION_11);
  const std::string refusal = v11OnlyFormRefusal(currency, "A note fusion");
  try {
    static_cast<IFusionManager&>(green->wallet).createFusionTransaction(parameters::COIN, 0, {}, green->address);
    ADD_FAILURE() << "the fusion was not refused";
  } catch (const std::system_error& refused) {
    EXPECT_NE(std::string::npos, std::string(refused.what()).find(refusal)) << refused.what();
  }
}

// walletd donating the whole balance pays only the floor as fee, and records the
// burn together with the fee it pays.
TEST_F(WalletdScenario, DonatingTheWholeBalanceNeedsOnlyTheFloorAsFee) {
  const uint64_t funding = 100 * parameters::COIN;
  auto green = fundedWalletd(funding);
  const uint64_t floor = currency.minimumFee();
  const uint64_t amount = funding - 2 * floor;
  Crypto::Hash donation;
  const std::error_code donated = green->wallet.devDonate(amount, donation);
  ASSERT_FALSE(donated) << donated.message();
  const uint64_t recorded = recordedFeeOfLast(*green);
  confirmWith(*green);
  EXPECT_EQ(floor, green->xfg());
  EXPECT_EQ(floor, feeOfXfgTransaction(Common::podToHex(donation), amount, 0));
  EXPECT_EQ(amount + floor, recorded);
}

// walletd receives XFG and HEAT on a funsa subaddress and spends that HEAT.
TEST_F(WalletdScenario, FunsaSubaddressReceivesAndSpendsXfgAndHeat) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(sender, kMintBurnXfg);
  GreenScenarioWallet green(currency, *inode, logger, dataDir + "/walletd-funsa.wallet");
  const std::string funsa = green.wallet.createSubAddress(0, 1);
  AccountPublicAddress funsaAddress;
  bool isSubaddress = false;
  ASSERT_TRUE(currency.parseAccountAddressString(funsa, funsaAddress, isSubaddress));
  ASSERT_TRUE(isSubaddress);

  const uint64_t xfgSent = 20 * parameters::COIN;
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer toFunsa{funsa, static_cast<int64_t>(xfgSent)};
  expectSent(sender, sender.wallet.sendTransaction(transactionSecret, toFunsa, currency.minimumFee(), "", 0));
  const uint64_t heatSent = payable(minted / 4);
  expectSent(sender, sender.wallet.sendHeatV10(funsaAddress, heatSent, currency.minimumFee(), 0, true));
  confirmWith(green);
  ASSERT_EQ(xfgSent, green.xfg());
  ASSERT_EQ(heatSent, green.heat());

  const uint64_t heatReturned = payable(heatSent / 2);
  const uint64_t senderHeatBefore = heatOf(sender);
  std::string returned;
  green.wallet.sendHeatV10(sender.wallet.getAddress(), heatReturned, currency.minimumFee(), 0, returned);
  confirmWith(green);
  EXPECT_EQ(senderHeatBefore + heatReturned, heatOf(sender));
  EXPECT_EQ(heatSent - heatReturned, green.heat());
  EXPECT_EQ(xfgSent - feeOfXfgTransaction(returned, 0, 0), green.xfg());
}

// walletd: HEAT sent to one funsa subaddress takes the single-key form and the
// recipient is credited; the sender keeps its HEAT change.
TEST_F(HeatWalletScenario, WalletdHeatToFunsaReadsLikeAnyPayment) {
  ScenarioWallet& funder = fundedActor(kActorFunding);
  GreenScenarioWallet green(currency, *inode, logger, dataDir + "/green.wallet");
  const uint64_t greenFunding = 300 * parameters::COIN;
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer funding{green.address, static_cast<int64_t>(greenFunding)};
  expectSent(funder, funder.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
  confirm();
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  ASSERT_EQ(greenFunding, green.xfg());

  const uint64_t burned = 200 * parameters::COIN;
  const HeatMintQuote quote = quoteHeatMint(*inode, burned);
  std::string mintHash;
  const uint8_t rules = walletRulesVersion(currency, static_cast<uint32_t>(nodeHeight() + 1));
  const uint64_t minted = payableHeat(quote.heatToMinter, rules);
  green.wallet.mintHeatV10(burned, quote.heatToMinter, currency.minimumFee(), 0, mintHash);
  confirm();
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  ASSERT_EQ(minted, green.heat());

  ScenarioWallet& recipient = addWallet();
  const std::string funsa = recipient.wallet.registerSubAddress(0, 1);
  ASSERT_TRUE(syncAll());
  const uint64_t heatSent = payableHeat(minted / 3, rules);
  std::string sendHash;
  green.wallet.sendHeatV10(funsa, heatSent, currency.minimumFee(), 0, sendHash);
  Crypto::Hash sendId;
  ASSERT_TRUE(Common::podFromHex(sendHash, sendId));
  expectReadsLikeAnyPayment(sendId);
  confirm();
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  EXPECT_EQ(heatSent, heatOf(recipient));
  EXPECT_EQ(minted - heatSent, green.heat());
}

// walletd alias registration: the alias is owned by a fresh subaddress whose key
// hash is the registration's owner hash, so it confirms and resolves by address.
TEST_F(HeatWalletScenario, WalletdAliasIsOwnedByAFreshSubaddress) {
  ScenarioWallet& funder = fundedActor(kActorFunding);
  enterAliasEra();
  GreenScenarioWallet green(currency, *inode, logger, dataDir + "/green-alias.wallet");
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer funding{green.address, static_cast<int64_t>(50 * parameters::COIN)};
  expectSent(funder, funder.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
  confirm();
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));

  const size_t addressesBefore = green.api.getAddressCount();
  Crypto::Hash refused;
  EXPECT_EQ(make_error_code(error::CHANGE_ADDRESS_NOT_FOUND), green.wallet.registerAlias("foreignc", funder.wallet.getAddress(), refused))
      << "change may only go to this wallet";
  EXPECT_EQ(addressesBefore, green.api.getAddressCount()) << "a registration that is not sent adds no subaddress";
  GreenScenarioWallet unfunded(currency, *inode, logger, dataDir + "/green-unfunded.wallet");
  ASSERT_TRUE(unfunded.waitSyncedTo(nodeHeight()));
  const size_t unfundedAddresses = unfunded.api.getAddressCount();
  EXPECT_EQ(make_error_code(error::WRONG_AMOUNT), unfunded.wallet.registerAlias("nofunds1", unfunded.address, refused));
  EXPECT_EQ(unfundedAddresses, unfunded.api.getAddressCount()) << "a registration it cannot pay adds no subaddress";

  const std::string alias = "greenali";
  Crypto::Hash registration;
  const std::error_code registered = green.wallet.registerAlias(alias, green.address, registration);
  ASSERT_FALSE(registered) << registered.message();
  Transaction pooled;
  ASSERT_TRUE(nodeCore().getTransaction(registration, pooled, true)) << "the node admitted the registration";
  confirm();

  const auto entry = nodeCore().getAliasByName(alias);
  ASSERT_TRUE(entry.has_value());
  EXPECT_NE(green.address, entry->ownerAddress);
  const auto byAddress = nodeCore().getAliasByAddress(entry->ownerAddress);
  ASSERT_TRUE(byAddress.has_value());
  EXPECT_EQ(alias, byAddress->alias);
  ASSERT_EQ(addressesBefore + 1, green.api.getAddressCount());
  EXPECT_EQ(entry->ownerAddress, green.api.getAddress(addressesBefore));
  EXPECT_THROW(green.wallet.createSubAddress(ALIAS_SUBADDRESS_MAJOR, ALIAS_MINOR_BASE), std::system_error)
      << "the first alias is owned by subaddress (ALIAS_SUBADDRESS_MAJOR, ALIAS_MINOR_BASE), which a restored wallet can find";

  const size_t addressesAfter = green.api.getAddressCount();
  EXPECT_EQ(std::make_error_code(std::errc::address_in_use), green.wallet.registerAlias(alias, green.address, refused))
      << "a taken alias is refused before any subaddress is added";
  EXPECT_EQ(addressesAfter, green.api.getAddressCount());
}

// Each holder's only XFG sits on a funsa subaddress, so the mint, swap, order
// placement and order withdraw below can only be paid from subaddress outputs,
// which must be signed with that subaddress's key.
TEST_F(HeatWalletScenario, FunsaHeldXfgPaysForMintSwapAndOrders) {
  ScenarioWallet& funder = fundedActor(kActorFunding);
  ScenarioWallet& minter = addWallet();
  ScenarioWallet& swapper = addWallet();
  ScenarioWallet& orderer = addWallet();
  const uint64_t orderEscrow = 10 * parameters::COIN;
  const uint64_t swapSpent = 50 * parameters::COIN;
  const uint64_t feeHeadroom = 5 * currency.minimumFee();
  auto fundFunsa = [&](ScenarioWallet& holder, uint64_t amount) {
    const uint64_t before = xfgOf(holder);
    Crypto::SecretKey transactionSecret;
    WalletLegacyTransfer toFunsa{holder.wallet.registerSubAddress(0, 1), static_cast<int64_t>(amount)};
    expectSent(funder, funder.wallet.sendTransaction(transactionSecret, toFunsa, currency.minimumFee(), "", 0));
    confirm();
    ASSERT_EQ(before + amount, xfgOf(holder));
  };
  fundFunsa(minter, kMintBurnXfg + feeHeadroom);
  fundFunsa(swapper, swapSpent + feeHeadroom);
  fundFunsa(orderer, orderEscrow + feeHeadroom);

  const uint64_t minted = mintFor(minter, kMintBurnXfg);
  EXPECT_EQ(minted, heatOf(minter));
  EXPECT_EQ(feeHeadroom - recordedFee(minter, minter.wallet.getTransactionCount() - 1), xfgOf(minter));

  const uint64_t heatOut = payable(quoteSwapOutput(*inode, 0, swapSpent));
  expectSent(swapper, swapper.wallet.ammSwapV10(0, swapSpent, heatOut, heatOut, currency.minimumFee(), 0));
  confirm();
  EXPECT_EQ(heatOut, heatOf(swapper));

  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const TransactionId placement =
      orderer.wallet.placeOrderV13(1, orderEscrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(orderer, placement);
  confirm();
  EXPECT_EQ(feeHeadroom - recordedFee(orderer, placement), xfgOf(orderer));
  const Crypto::Hash orderId = placedOrderId(orderer, placement);
  fundFunsa(orderer, parameters::COIN);
  const uint64_t xfgBeforeCancel = xfgOf(orderer);
  const TransactionId cancellation = orderer.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false);
  expectSent(orderer, cancellation);
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(xfgBeforeCancel + orderEscrow - recordedFee(orderer, cancellation), xfgOf(orderer));
}

// dev_donate: the donation is burned (withheld from the miner) and re-minted to the
// dev fund by the coinbase at the next FCI quarter boundary.
TEST_F(HeatWalletScenario, DevDonationIsBurnedAndRemintedAtTheQuarter) {
  ScenarioWallet& donor = fundedActor(kActorFunding);
  const uint64_t amount = 25 * parameters::COIN;
  const auto before = nodeCore().getHeatMetrics();
  const uint64_t xfgBefore = xfgOf(donor);
  const TransactionId donation = send(donor, planDevDonation(currency, donor.wallet.getAddress(), amount));
  WalletLegacyTransaction sent;
  ASSERT_TRUE(donor.wallet.getTransaction(donation, sent));
  confirm();
  EXPECT_EQ(before.remintBurnedXfg + amount, nodeCore().getHeatMetrics().remintBurnedXfg);
  EXPECT_GE(sent.fee, amount + currency.minimumFee());
  EXPECT_EQ(xfgBefore - sent.fee, xfgOf(donor));

  const uint32_t quarterBlocks = parameters::FCI_EPOCHS_PER_QUARTER * static_cast<uint32_t>(parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  ASSERT_TRUE(mineTo(minerAddress, (nodeHeight() / quarterBlocks + 1) * quarterBlocks + 2));
  const auto after = nodeCore().getHeatMetrics();
  EXPECT_EQ(after.remintBurnedXfg, after.remintedXfg) << "the quarter coinbase re-mints every burned XFG";
}

// Alias registration: the alias resolves to the subaddress derived for it, never to
// the wallet's master address.
TEST_F(HeatWalletScenario, RegisteredAliasResolvesToItsSubaddress) {
  ScenarioWallet& holder = fundedActor(kActorFunding);
  enterAliasEra();
  const std::string aliasAddress = holder.wallet.registerSubAddress(0, ALIAS_MINOR_BASE);
  const std::string alias = "firenode";
  ASSERT_FALSE(nodeCore().aliasExists(alias));
  EXPECT_FALSE(hasPendingAliasRegistration(holder.wallet));
  send(holder, planAliasRegistration(currency, alias, aliasAddress, BLOCK_MAJOR_VERSION_12));
  EXPECT_TRUE(hasPendingAliasRegistration(holder.wallet));
  confirm();
  EXPECT_FALSE(hasPendingAliasRegistration(holder.wallet));

  const auto entry = nodeCore().getAliasByName(alias);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(aliasAddress, entry->ownerAddress);
  EXPECT_NE(holder.wallet.getAddress(), entry->ownerAddress);
  const auto byAddress = nodeCore().getAliasByAddress(aliasAddress);
  ASSERT_TRUE(byAddress.has_value()) << "the funsa owner finds its alias";
  EXPECT_EQ(alias, byAddress->alias);
  EXPECT_FALSE(nodeCore().getAliasByAddress(holder.wallet.getAddress()).has_value());
  EXPECT_THROW(planAliasRegistration(currency, "Firenode", aliasAddress, BLOCK_MAJOR_VERSION_12), std::invalid_argument);
}

// Two registrations of one alias wait in the pool together: the block takes one,
// and only that registration's burn is kept. The other never confirms.
TEST_F(HeatWalletScenario, RacingAliasRegistrationsBurnOnlyForTheWinner) {
  ScenarioWallet& first = fundedActor(kActorFunding);
  enterAliasEra();
  ScenarioWallet& second = addWallet();
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer funding{second.wallet.getAddress(), static_cast<int64_t>(100 * parameters::COIN)};
  expectSent(first, first.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
  confirm();

  const std::string alias = "racealia";
  auto registrationWithBurn = [&](ScenarioWallet& holder) {
    WalletSendPlan plan = planAliasRegistration(currency, alias, holder.wallet.registerSubAddress(0, ALIAS_MINOR_BASE), BLOCK_MAJOR_VERSION_12);
    std::vector<uint8_t> extra(plan.extra.begin(), plan.extra.end());
    addRemintBurnToExtra(extra, parameters::ALIAS_REGISTRATION_FEE);
    plan.extra.assign(extra.begin(), extra.end());
    plan.fee += parameters::ALIAS_REGISTRATION_FEE;
    return plan;
  };
  const uint64_t burnedBefore = nodeCore().getHeatMetrics().remintBurnedXfg;
  const WalletSendPlan firstPlan = registrationWithBurn(first);
  const WalletSendPlan secondPlan = registrationWithBurn(second);
  send(first, firstPlan);
  send(second, secondPlan);
  confirm();

  const auto entry = nodeCore().getAliasByName(alias);
  ASSERT_TRUE(entry.has_value());
  const bool firstWon = entry->ownerAddress == firstPlan.transfers[0].address;
  EXPECT_TRUE(firstWon || entry->ownerAddress == secondPlan.transfers[0].address);
  EXPECT_EQ(burnedBefore + parameters::ALIAS_REGISTRATION_FEE, nodeCore().getHeatMetrics().remintBurnedXfg);

  ScenarioWallet& loser = firstWon ? second : first;
  WalletLegacyTransaction lost;
  ASSERT_TRUE(loser.wallet.getTransaction(loser.wallet.getTransactionCount() - 1, lost));
  EXPECT_EQ(WALLET_LEGACY_UNCONFIRMED_TRANSACTION_HEIGHT, lost.blockHeight);
  Transaction unused;
  EXPECT_FALSE(nodeCore().getTransaction(lost.hash, unused, false)) << "the losing registration is not in the chain";
}

// SELL_XFG limit order priced under the pool fills in the call auction or the
// backstop; withdrawing pays the HEAT proceeds and returns any unfilled XFG.
TEST_F(HeatWalletScenario, SellXfgOrderFillsAndWithdrawPaysTheProceeds) {
  ScenarioWallet& seller = fundedActor(kActorFunding);
  enterAliasEra();
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = 10 * parameters::COIN;
  const TransactionId placement = seller.wallet.placeOrderV13(1, escrow, poolPriceTimes(90), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(seller, placement);
  confirm();
  const Crypto::Hash orderId = placedOrderId(seller, placement);
  const ICore::LimitOrderEntry filled = nodeOrder(orderId);
  ASSERT_GT(filled.proceedsHeat, 0u) << "the order filled against the pool";

  const uint64_t xfgBefore = xfgOf(seller);
  const uint64_t heatBefore = heatOf(seller);
  const TransactionId withdrawal = seller.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false);
  expectSent(seller, withdrawal);
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(heatBefore + payable(filled.proceedsHeat), heatOf(seller));
  EXPECT_EQ(xfgBefore + filled.amount + filled.proceedsXfg - recordedFee(seller, withdrawal), xfgOf(seller));
}

// BUY_XFG limit order (HEAT escrow) priced over the pool fills; withdrawing pays
// the XFG proceeds and returns any unfilled HEAT.
TEST_F(HeatWalletScenario, BuyXfgOrderFillsAndWithdrawPaysTheProceeds) {
  ScenarioWallet& buyer = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(buyer, kMintBurnXfg);
  enterAliasEra();
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = payable(minted / 2);
  const TransactionId placement = buyer.wallet.placeOrderV13(0, escrow, poolPriceTimes(110), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(buyer, placement);
  confirm();
  const Crypto::Hash orderId = placedOrderId(buyer, placement);
  const ICore::LimitOrderEntry filled = nodeOrder(orderId);
  ASSERT_GT(filled.proceedsXfg, 0u) << "the order filled against the pool";
  EXPECT_EQ(minted - escrow, heatOf(buyer));

  const uint64_t xfgBefore = xfgOf(buyer);
  const TransactionId withdrawal = buyer.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false);
  expectSent(buyer, withdrawal);
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(minted - escrow + payable(filled.amount + filled.proceedsHeat), heatOf(buyer));
  EXPECT_EQ(xfgBefore + filled.proceedsXfg - recordedFee(buyer, withdrawal), xfgOf(buyer));
}

// A stopped order no longer fills; the auto-withdraw finds it and returns its escrow.
TEST_F(HeatWalletScenario, StoppedOrderIsAutoWithdrawn) {
  ScenarioWallet& owner = fundedActor(kActorFunding);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = 10 * parameters::COIN;
  const uint64_t xfgBefore = xfgOf(owner);
  const TransactionId firstOwnTransaction = owner.wallet.getTransactionCount();
  const TransactionId placement = owner.wallet.placeOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(owner, placement);
  confirm();
  const Crypto::Hash orderId = placedOrderId(owner, placement);
  EXPECT_EQ(0u, nodeOrder(orderId).proceedsHeat) << "priced far over the pool, it does not fill";

  expectSent(owner, owner.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, true));
  confirm();
  EXPECT_EQ(1u, autoWithdrawEndedOrders(owner));
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(xfgBefore - feesPaidSince(owner, firstOwnTransaction), xfgOf(owner));
  EXPECT_EQ(0u, autoWithdrawEndedOrders(owner)) << "a withdrawn order is not withdrawn again";
}

// An order that expires is found by the auto-withdraw, which returns its escrow.
TEST_F(HeatWalletScenario, ExpiredOrderIsAutoWithdrawn) {
  ScenarioWallet& owner = fundedActor(kActorFunding);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = 10 * parameters::COIN;
  const uint64_t xfgBefore = xfgOf(owner);
  const TransactionId firstOwnTransaction = owner.wallet.getTransactionCount();
  const TransactionId placement = owner.wallet.placeOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 6, currency.minimumFee(), 0);
  expectSent(owner, placement);
  confirm();
  const Crypto::Hash orderId = placedOrderId(owner, placement);
  ASSERT_TRUE(mineBlocks(minerAddress, 8));
  ASSERT_TRUE(syncAll());
  EXPECT_EQ(1u, autoWithdrawEndedOrders(owner));
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(xfgBefore - feesPaidSince(owner, firstOwnTransaction), xfgOf(owner));
}

