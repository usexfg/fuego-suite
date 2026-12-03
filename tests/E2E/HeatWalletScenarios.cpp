// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// End-to-end HEAT scenarios: a real node (core, P2P, in-process INode), real
// WalletLegacy wallets, blocks mined with proof of work, and every result checked
// against the node's own state. Each layer has unit tests; these cover the path
// between them, where the 2026-10-22 readiness check had none.

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/filesystem.hpp>

#include "gtest/gtest.h"

#include "Common/Int128.h"
#include "Common/StringTools.h"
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
const uint32_t kNodeStartAttempts = 5;

uint16_t askOsForFreeLoopbackPort() {
  boost::asio::io_context io;
  boost::asio::ip::tcp::acceptor probe(io, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
  return probe.local_endpoint().port();
}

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
    cfg.rpcPort = 0;
    cfg.dataDir = dataDir;
    ASSERT_TRUE(startNodeOnFreePort(cfg));
    ASSERT_TRUE(node->makeINode(inode));
  }

  bool startNodeOnFreePort(Tests::TestNodeConfiguration& cfg) {
    for (uint32_t attempt = 0; attempt < kNodeStartAttempts; ++attempt) {
      cfg.p2pPort = askOsForFreeLoopbackPort();
      try {
        node.reset(new Tests::InProcTestNode(cfg, currency));
        return true;
      } catch (const std::exception&) {
      }
    }
    return false;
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

  // A wallet's change stays locked for a few blocks and its input selection may
  // spend any one output, so the unlocked balance can be far below the total.
  // Mine, bounded, until the wallet is synced to the tip and holds `needed` unlocked.
  void mineUntilUnlocked(ScenarioWallet& actor, uint64_t needed) {
    const uint32_t maximumExtraBlocks = 20;
    for (uint32_t mined = 0; actor.wallet.actualBalance() < needed && mined < maximumExtraBlocks; ++mined) {
      ASSERT_TRUE(mineBlocks(minerAddress, 1));
      ASSERT_TRUE(syncAll());
    }
    ASSERT_GE(actor.wallet.actualBalance(), needed) << "unlocked XFG within " << maximumExtraBlocks << " extra blocks";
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

  uint64_t mintFor(ScenarioWallet& actor, uint64_t xfgBurned) {
    const HeatMintQuote quote = quoteHeatMint(*inode, xfgBurned);
    expectSent(actor, actor.wallet.mintHeatV10(xfgBurned, quote.heatToMinter, currency.minimumFee(), 0));
    confirm();
    return quote.heatToMinter;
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

  void send(ScenarioWallet& sender, const WalletSendPlan& plan) {
    Crypto::SecretKey transactionSecret;
    std::vector<WalletLegacyTransfer> transfers = plan.transfers;
    expectSent(sender, sender.wallet.sendTransaction(transactionSecret, transfers, plan.fee, plan.extra, 0));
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
  const uint64_t supplyBefore = nodeCore().getHeatMetrics().heatSupply;

  const TransactionId mint = minter.wallet.mintHeatV10(kMintBurnXfg, quote.heatToMinter, currency.minimumFee(), 0);
  ASSERT_NE(WALLET_LEGACY_INVALID_TRANSACTION_ID, mint);
  ASSERT_FALSE(minter.events.waitSendResult(mint));

  ASSERT_TRUE(mineBlocks(address, 2));
  ASSERT_TRUE(syncAll());

  EXPECT_EQ(quote.heatToMinter, minter.wallet.actualHeatBalance() + minter.wallet.pendingHeatBalance());
  const uint64_t supplyAfter = nodeCore().getHeatMetrics().heatSupply;
  EXPECT_EQ(quote.heatToMinter + quote.premiumHeat, supplyAfter - supplyBefore);
}

// Send HEAT: the recipient's wallet shows exactly the amount sent, and the
// sender keeps the rest of its HEAT.
TEST_F(HeatWalletScenario, SentHeatArrivesInTheOtherWallet) {
  ScenarioWallet& sender = fundedActor(kActorFunding);
  ScenarioWallet& recipient = addWallet();
  ASSERT_TRUE(syncAll());
  const uint64_t minted = mintFor(sender, kMintBurnXfg);
  ASSERT_EQ(minted, sender.wallet.actualHeatBalance());

  const uint64_t sent = minted / 3;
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

  const uint64_t sold = minted / 2;
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, sold);
  ASSERT_GT(xfgOut, 0u);
  expectSent(seller, seller.wallet.ammSwapV10(1, sold, xfgOut, xfgOut, currency.minimumFee(), 0));
  confirm();

  EXPECT_EQ(minted - sold, seller.wallet.actualHeatBalance() + seller.wallet.pendingHeatBalance());
  EXPECT_EQ(xfgBefore + xfgOut - currency.minimumFee(), seller.wallet.actualBalance() + seller.wallet.pendingBalance());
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

  const uint64_t heatIn = minted / 2;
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
  expectSent(provider, provider.wallet.lpRemoveV10(shares, payout.xfg, payout.heat, currency.minimumFee(), 0));
  confirm();
  EXPECT_EQ(providerSharesBefore, providerLpShares());
  EXPECT_EQ(minted - heatIn + payout.heat, provider.wallet.actualHeatBalance() + provider.wallet.pendingHeatBalance());
  EXPECT_EQ(xfgBeforeRemove + payout.xfg - currency.minimumFee(),
            provider.wallet.actualBalance() + provider.wallet.pendingBalance());
}

TEST_F(HeatWalletScenario, AddingLiquidityWithoutEnoughHeatThrowsASystemError) {
  ScenarioWallet& provider = fundedActor(kActorFunding);
  ASSERT_EQ(0u, heatOf(provider));
  const ICore::AmmPoolInfo poolBefore = pool();
  const uint64_t heatIn = parameters::COIN;
  const uint64_t xfgIn = static_cast<uint64_t>(
      (static_cast<uint128_t>(heatIn) * poolBefore.reserveXfg) / poolBefore.reserveHeat);
  EXPECT_THROW(provider.wallet.lpAddV10(xfgIn, heatIn, 1, currency.minimumFee(), 0), std::system_error);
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
  expectSent(holder, holder.wallet.sendHeatV10(addressOf(recipient), minted / 4, currency.minimumFee(), 0));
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
  const uint64_t heatOut = quoteSwapOutput(*inode, 0, spent);
  ASSERT_GT(heatOut, 0u);
  expectSent(buyer, buyer.wallet.ammSwapV10(0, spent, heatOut, heatOut, currency.minimumFee(), 0));
  confirm();
  EXPECT_EQ(heatOut, heatOf(buyer));
  EXPECT_EQ(xfgBefore - spent - currency.minimumFee(), xfgOf(buyer));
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
  const uint64_t heatSent = minted / 4;
  const TransactionId heatSend = sender.wallet.sendHeatV10(funsaAddress, heatSent, currency.minimumFee(), 0, true);
  expectSent(sender, heatSend);
  expectReadsLikeAnyPayment(sender, heatSend);
  confirm();

  EXPECT_EQ(xfgSent, xfgOf(recipient));
  ASSERT_EQ(heatSent, heatOf(recipient));

  const uint64_t heatReturned = heatSent / 2;
  const uint64_t senderHeatBefore = heatOf(sender);
  AccountPublicAddress senderAddress;
  ASSERT_TRUE(currency.parseAccountAddressString(sender.wallet.getAddress(), senderAddress, isSubaddress));
  expectSent(recipient, recipient.wallet.sendHeatV10(senderAddress, heatReturned, currency.minimumFee(), 0, false));
  confirm();
  EXPECT_EQ(senderHeatBefore + heatReturned, heatOf(sender));
  EXPECT_EQ(heatSent - heatReturned, heatOf(recipient));
  EXPECT_EQ(xfgSent - currency.minimumFee(), xfgOf(recipient));
}

TEST_F(HeatWalletScenario, FunsaHeldFundsStayInTheBalanceAfterTheWalletSendsFromItsMainAddress) {
  ScenarioWallet& payer = fundedActor(kActorFunding);
  ScenarioWallet& holder = addWallet();
  const uint64_t minted = mintFor(payer, kMintBurnXfg);
  const std::string funsa = holder.wallet.registerSubAddress(0, 1);
  AccountPublicAddress funsaAddress;
  AccountPublicAddress holderAddress = addressOf(holder);
  bool isSubaddress = false;
  ASSERT_TRUE(currency.parseAccountAddressString(funsa, funsaAddress, isSubaddress));

  const uint64_t mainXfg = 100 * parameters::COIN;
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer toMain{holder.wallet.getAddress(), static_cast<int64_t>(mainXfg)};
  expectSent(payer, payer.wallet.sendTransaction(transactionSecret, toMain, currency.minimumFee(), "", 0));
  confirm();
  expectSent(payer, payer.wallet.sendHeatV10(holderAddress, minted / 10, currency.minimumFee(), 0, false));
  confirm();

  const uint64_t funsaXfg = 5 * parameters::COIN;
  const uint64_t funsaHeat = minted / 20;
  WalletLegacyTransfer toFunsa{funsa, static_cast<int64_t>(funsaXfg)};
  expectSent(payer, payer.wallet.sendTransaction(transactionSecret, toFunsa, currency.minimumFee(), "", 0));
  confirm();
  expectSent(payer, payer.wallet.sendHeatV10(funsaAddress, funsaHeat, currency.minimumFee(), 0, true));
  confirm();
  ASSERT_EQ(mainXfg + funsaXfg, xfgOf(holder));
  ASSERT_EQ(minted / 10 + funsaHeat, heatOf(holder));

  const uint64_t xfgBack = 2 * parameters::COIN;
  WalletLegacyTransfer toPayer{payer.wallet.getAddress(), static_cast<int64_t>(xfgBack)};
  expectSent(holder, holder.wallet.sendTransaction(transactionSecret, toPayer, currency.minimumFee(), "", 4));
  confirm();

  EXPECT_EQ(mainXfg + funsaXfg - xfgBack - currency.minimumFee(), xfgOf(holder));
  EXPECT_EQ(minted / 10 + funsaHeat, heatOf(holder));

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
  ASSERT_FALSE(reopenedEvents.waitInitialised());
  ASSERT_EQ(funsa, reopened.registerSubAddress(0, 1));
  const uint64_t expectedXfg = mainXfg + funsaXfg - xfgBack - currency.minimumFee();
  const uint64_t expectedHeat = minted / 10 + funsaHeat;
  const auto reopenedXfg = [&] { return reopened.actualBalance() + reopened.pendingBalance(); };
  const auto reopenedHeat = [&] { return reopened.actualHeatBalance() + reopened.pendingHeatBalance(); };
  EXPECT_TRUE(eventually([&] { return reopenedXfg() == expectedXfg && reopenedHeat() == expectedHeat; }));
  EXPECT_EQ(expectedXfg, reopenedXfg());
  EXPECT_EQ(expectedHeat, reopenedHeat());

  reopened.reset();
  EXPECT_TRUE(eventually([&] { return reopenedXfg() == expectedXfg && reopenedHeat() == expectedHeat; }));
  EXPECT_EQ(expectedXfg, reopenedXfg());
  EXPECT_EQ(expectedHeat, reopenedHeat());
  reopened.removeObserver(&reopenedEvents);
  reopened.shutdown();
}

// walletd (WalletGreen) on the scenario node. It runs on this thread's
// dispatcher, so waiting for it sleeps on that dispatcher.
class GreenScenarioWallet {
public:
  GreenScenarioWallet(const Currency& currency, INode& node, Logging::ILogger& logger, const std::string& path)
      : timer(dispatcher), wallet(dispatcher, currency, node, logger), api(wallet) {
    api.initialize(path, "pass");
    address = api.createAddress();
  }
  ~GreenScenarioWallet() { api.shutdown(); }

  bool waitSyncedTo(uint32_t blockCount) {
    for (int attempt = 0; attempt < kGreenSyncAttempts; ++attempt) {
      if (api.getBlockCount() >= blockCount) {
        return true;
      }
      timer.sleep(std::chrono::milliseconds(50));
    }
    return false;
  }

  uint64_t xfg() const { return api.getActualBalance() + api.getPendingBalance(); }
  uint64_t unlockedXfg() const { return api.getActualBalance(); }
  uint64_t heat() const { return api.getUnlockedHeatBalance() + api.getLockedHeatBalance(); }

  System::Dispatcher dispatcher;
  System::Timer timer;
  WalletGreen wallet;
  IWallet& api;
  std::string address;

private:
  static const int kGreenSyncAttempts = 1200;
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

  void confirmWith(GreenScenarioWallet& green) {
    confirm();
    ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  }

  void mineUntilUnlockedXfg(GreenScenarioWallet& green, uint64_t needed) {
    const uint32_t maximumExtraBlocks = 20;
    for (uint32_t mined = 0; green.unlockedXfg() < needed && mined < maximumExtraBlocks; ++mined) {
      ASSERT_TRUE(mineBlocks(minerAddress, 1));
      ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
    }
    ASSERT_GE(green.unlockedXfg(), needed);
  }

  Crypto::Hash hashOf(const std::string& hex) {
    Crypto::Hash hash;
    EXPECT_TRUE(Common::podFromHex(hex, hash));
    return hash;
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
  const uint64_t heatOut = quoteSwapOutput(*inode, 0, spent);
  ASSERT_GT(heatOut, 0u);
  std::string buy;
  green->wallet.ammSwapV10(0, spent, heatOut, heatOut, currency.minimumFee(), 0, buy);
  confirmWith(*green);
  EXPECT_EQ(heatOut, green->heat());
  EXPECT_EQ(funding - spent - currency.minimumFee(), green->xfg());

  const uint64_t heatSold = heatOut / 2;
  const uint64_t xfgOut = quoteSwapOutput(*inode, 1, heatSold);
  ASSERT_GT(xfgOut, 0u);
  std::string sell;
  green->wallet.ammSwapV10(1, heatSold, xfgOut, xfgOut, currency.minimumFee(), 0, sell);
  confirmWith(*green);
  EXPECT_EQ(heatOut - heatSold, green->heat());
  EXPECT_EQ(funding - spent - currency.minimumFee() + xfgOut - currency.minimumFee(), green->xfg());
}

// walletd SELL_XFG order priced under the pool fills; withdrawing pays the HEAT
// proceeds and any unfilled XFG. An order priced over the pool is stopped and
// found by walletd's auto-withdraw, which returns its escrow.
TEST_F(WalletdScenario, LimitOrdersFillStopAndWithdraw) {
  auto green = fundedWalletd(300 * parameters::COIN);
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
  EXPECT_EQ(heatBefore + filled.proceedsHeat, green->heat());
  EXPECT_EQ(xfgBefore + filled.amount + filled.proceedsXfg - currency.minimumFee(), green->xfg());

  std::string restingPlacement;
  green->wallet.placeLimitOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0,
                                   restingPlacement);
  confirmWith(*green);
  const Crypto::Hash restingId = placedOrderId(restingPlacement);
  EXPECT_EQ(0u, nodeOrder(restingId).proceedsHeat);
  const uint64_t xfgWhileResting = green->xfg();
  std::string stop;
  green->wallet.cancelLimitOrderV13(restingId, currency.minimumFee(), 0, stop, true);
  confirmWith(*green);
  EXPECT_EQ(1u, autoWithdrawEndedOrders(*green));
  confirmWith(*green);
  EXPECT_TRUE(nodeOrder(restingId).withdrawn);
  EXPECT_EQ(xfgWhileResting + escrow - 2 * currency.minimumFee(), green->xfg());
  EXPECT_EQ(0u, autoWithdrawEndedOrders(*green)) << "a withdrawn order is not withdrawn again";
}

// walletd BUY order that rests while a larger SELL crosses it is the auction's
// maker; its withdraw pays the rebate in HEAT with the escrow and XFG proceeds.
TEST_F(WalletdScenario, BuyMakerRebateIsPaidAsHeatOnWithdraw) {
  ScenarioWallet& seller = fundedActor(kActorFunding);
  GreenScenarioWallet green(currency, *inode, logger, dataDir + "/walletd-buy.wallet");
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer funding{green.address, static_cast<int64_t>(300 * parameters::COIN)};
  expectSent(seller, seller.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
  confirmWith(green);
  const uint64_t burned = 50 * parameters::COIN;
  const uint64_t heatOut = quoteSwapOutput(*inode, 0, burned);
  std::string swap;
  green.wallet.ammSwapV10(0, burned, heatOut, heatOut, currency.minimumFee(), 0, swap);
  confirmWith(green);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));

  mineUntilUnlockedXfg(green, currency.minimumFee());
  const uint64_t buyEscrow = green.heat() / 20;
  std::string buyPlacement;
  green.wallet.placeLimitOrderV13(0, buyEscrow, poolPriceTimes(110), nodeHeight() + 200, currency.minimumFee(), 0,
                                  buyPlacement);
  const TransactionId sellPlacement =
      seller.wallet.placeOrderV13(1, 200 * parameters::COIN, poolPriceTimes(90), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(seller, sellPlacement);
  confirmWith(green);
  const Crypto::Hash buyId = placedOrderId(buyPlacement);
  const ICore::LimitOrderEntry filled = nodeOrder(buyId);
  ASSERT_GT(filled.proceedsHeat, 0u) << "the BUY maker was credited a rebate";

  mineUntilUnlockedXfg(green, currency.minimumFee());
  const uint64_t xfgBefore = green.xfg();
  const uint64_t heatBefore = green.heat();
  std::string withdrawal;
  green.wallet.cancelLimitOrderV13(buyId, currency.minimumFee(), 0, withdrawal, false);
  confirmWith(green);
  EXPECT_TRUE(nodeOrder(buyId).withdrawn);
  EXPECT_EQ(heatBefore + filled.amount + filled.proceedsHeat, green.heat());
  EXPECT_EQ(xfgBefore + filled.proceedsXfg - currency.minimumFee(), green.xfg());
}

// walletd dev_donate refuses until the v12 re-mint payout rule lands: nothing is burned.
TEST_F(WalletdScenario, DevDonationIsRefused) {
  const uint64_t funding = 100 * parameters::COIN;
  auto green = fundedWalletd(funding);
  const uint64_t burnedBefore = nodeCore().getHeatMetrics().remintBurnedXfg;
  Crypto::Hash donation;
  const std::error_code donated = green->wallet.devDonate(25 * parameters::COIN, donation);
  EXPECT_EQ(make_error_code(error::REMINT_BURN_INACTIVE), donated);
  EXPECT_EQ(std::string(REMINT_BURN_INACTIVE_MESSAGE), donated.message());
  EXPECT_EQ(burnedBefore, nodeCore().getHeatMetrics().remintBurnedXfg);
  EXPECT_EQ(funding, green->xfg());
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
  const uint64_t heatSent = minted / 4;
  expectSent(sender, sender.wallet.sendHeatV10(funsaAddress, heatSent, currency.minimumFee(), 0, true));
  confirmWith(green);
  ASSERT_EQ(xfgSent, green.xfg());
  ASSERT_EQ(heatSent, green.heat());

  const uint64_t heatReturned = heatSent / 2;
  const uint64_t senderHeatBefore = heatOf(sender);
  std::string returned;
  green.wallet.sendHeatV10(sender.wallet.getAddress(), heatReturned, currency.minimumFee(), 0, returned);
  confirmWith(green);
  EXPECT_EQ(senderHeatBefore + heatReturned, heatOf(sender));
  EXPECT_EQ(heatSent - heatReturned, green.heat());
  EXPECT_EQ(xfgSent - currency.minimumFee(), green.xfg());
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
  green.wallet.mintHeatV10(burned, quote.heatToMinter, currency.minimumFee(), 0, mintHash);
  confirm();
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  ASSERT_EQ(quote.heatToMinter, green.heat());

  ScenarioWallet& recipient = addWallet();
  const std::string funsa = recipient.wallet.registerSubAddress(0, 1);
  ASSERT_TRUE(syncAll());
  const uint64_t heatSent = quote.heatToMinter / 3;
  std::string sendHash;
  green.wallet.sendHeatV10(funsa, heatSent, currency.minimumFee(), 0, sendHash);
  Crypto::Hash sendId;
  ASSERT_TRUE(Common::podFromHex(sendHash, sendId));
  expectReadsLikeAnyPayment(sendId);
  confirm();
  ASSERT_TRUE(green.waitSyncedTo(nodeHeight()));
  EXPECT_EQ(heatSent, heatOf(recipient));
  EXPECT_EQ(quote.heatToMinter - heatSent, green.heat());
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
  auto fundFunsa = [&](ScenarioWallet& holder, uint64_t amount) {
    Crypto::SecretKey transactionSecret;
    WalletLegacyTransfer toFunsa{holder.wallet.registerSubAddress(0, 1), static_cast<int64_t>(amount)};
    expectSent(funder, funder.wallet.sendTransaction(transactionSecret, toFunsa, currency.minimumFee(), "", 0));
    confirm();
    ASSERT_EQ(amount, xfgOf(holder));
  };
  fundFunsa(minter, kMintBurnXfg + currency.minimumFee());
  fundFunsa(swapper, swapSpent + currency.minimumFee());
  fundFunsa(orderer, orderEscrow + currency.minimumFee());

  const uint64_t minted = mintFor(minter, kMintBurnXfg);
  EXPECT_EQ(minted, heatOf(minter));
  EXPECT_EQ(0u, xfgOf(minter));

  const uint64_t heatOut = quoteSwapOutput(*inode, 0, swapSpent);
  expectSent(swapper, swapper.wallet.ammSwapV10(0, swapSpent, heatOut, heatOut, currency.minimumFee(), 0));
  confirm();
  EXPECT_EQ(heatOut, heatOf(swapper));

  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const TransactionId placement =
      orderer.wallet.placeOrderV13(1, orderEscrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(orderer, placement);
  confirm();
  EXPECT_EQ(0u, xfgOf(orderer));
  const Crypto::Hash orderId = placedOrderId(orderer, placement);
  fundFunsa(orderer, parameters::COIN);
  expectSent(orderer, orderer.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false));
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(orderEscrow + parameters::COIN - currency.minimumFee(), xfgOf(orderer));
}

// dev_donate: no donation transaction is built, and a quarter boundary re-mints nothing.
TEST_F(HeatWalletScenario, DevDonationIsRefusedAndNothingIsRemintedAtTheQuarter) {
  ScenarioWallet& donor = fundedActor(kActorFunding);
  const uint64_t xfgBefore = xfgOf(donor);
  try {
    planDevDonation(currency, donor.wallet.getAddress(), 25 * parameters::COIN);
    FAIL() << "planDevDonation built a transaction";
  } catch (const std::runtime_error& refusal) {
    EXPECT_EQ(std::string(REMINT_BURN_INACTIVE_MESSAGE), refusal.what());
  }
  EXPECT_EQ(xfgBefore, xfgOf(donor));

  const uint32_t quarterBlocks = parameters::FCI_EPOCHS_PER_QUARTER * static_cast<uint32_t>(parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  ASSERT_TRUE(mineTo(minerAddress, (nodeHeight() / quarterBlocks + 1) * quarterBlocks + 2));
  const auto after = nodeCore().getHeatMetrics();
  EXPECT_EQ(0u, after.remintBurnedXfg);
  EXPECT_EQ(0u, after.remintedXfg);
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

// Two registrations of one alias wait in the pool together: the block takes one
// and the other never confirms. Testnet registrations carry no fee, so no burn is involved.
TEST_F(HeatWalletScenario, RacingAliasRegistrationsConfirmOnlyTheWinner) {
  ScenarioWallet& first = fundedActor(kActorFunding);
  enterAliasEra();
  ScenarioWallet& second = addWallet();
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer funding{second.wallet.getAddress(), static_cast<int64_t>(100 * parameters::COIN)};
  expectSent(first, first.wallet.sendTransaction(transactionSecret, funding, currency.minimumFee(), "", 0));
  confirm();

  const std::string alias = "racealia";
  auto registration = [&](ScenarioWallet& holder) {
    return planAliasRegistration(currency, alias, holder.wallet.registerSubAddress(0, ALIAS_MINOR_BASE), BLOCK_MAJOR_VERSION_12);
  };
  const WalletSendPlan firstPlan = registration(first);
  const WalletSendPlan secondPlan = registration(second);
  send(first, firstPlan);
  send(second, secondPlan);
  confirm();

  const auto entry = nodeCore().getAliasByName(alias);
  ASSERT_TRUE(entry.has_value());
  const bool firstWon = entry->ownerAddress == firstPlan.transfers[0].address;
  EXPECT_TRUE(firstWon || entry->ownerAddress == secondPlan.transfers[0].address);
  EXPECT_EQ(0u, nodeCore().getHeatMetrics().remintBurnedXfg);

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
  expectSent(seller, seller.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false));
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(heatBefore + filled.proceedsHeat, heatOf(seller));
  EXPECT_EQ(xfgBefore + filled.amount + filled.proceedsXfg - currency.minimumFee(), xfgOf(seller));
}

// BUY_XFG limit order (HEAT escrow) priced over the pool fills; withdrawing pays
// the XFG proceeds and returns any unfilled HEAT.
TEST_F(HeatWalletScenario, BuyXfgOrderFillsAndWithdrawPaysTheProceeds) {
  ScenarioWallet& buyer = fundedActor(kActorFunding);
  const uint64_t minted = mintFor(buyer, kMintBurnXfg);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = minted / 2;
  const TransactionId placement = buyer.wallet.placeOrderV13(0, escrow, poolPriceTimes(110), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(buyer, placement);
  confirm();
  const Crypto::Hash orderId = placedOrderId(buyer, placement);
  const ICore::LimitOrderEntry filled = nodeOrder(orderId);
  ASSERT_GT(filled.proceedsXfg, 0u) << "the order filled against the pool";
  EXPECT_EQ(minted - escrow, heatOf(buyer));

  const uint64_t xfgBefore = xfgOf(buyer);
  expectSent(buyer, buyer.wallet.cancelOrderV13(orderId, currency.minimumFee(), 0, false));
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(minted - escrow + filled.amount + filled.proceedsHeat, heatOf(buyer));
  EXPECT_EQ(xfgBefore + filled.proceedsXfg - currency.minimumFee(), xfgOf(buyer));
}

// A BUY order that rests while a SELL crosses it is the auction's maker and is
// credited the taker's rebate in HEAT; its withdraw pays that rebate with the
// remaining escrow and the XFG proceeds.
TEST_F(HeatWalletScenario, BuyMakerRebateIsPaidAsHeatOnWithdraw) {
  ScenarioWallet& trader = fundedActor(kActorFunding);
  const uint64_t sellEscrow = 200 * parameters::COIN;
  ScenarioWallet& seller = addWallet();
  Crypto::SecretKey transactionSecret;
  WalletLegacyTransfer sellerFunding{seller.wallet.getAddress(), static_cast<int64_t>(sellEscrow + 10 * parameters::COIN)};
  expectSent(trader, trader.wallet.sendTransaction(transactionSecret, sellerFunding, currency.minimumFee(), "", 0));
  confirm();
  const uint64_t minted = mintFor(trader, kMintBurnXfg);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t buyEscrow = minted / 20;
  mineUntilUnlocked(trader, currency.minimumFee());
  mineUntilUnlocked(seller, sellEscrow + currency.minimumFee());
  const TransactionId buyPlacement = trader.wallet.placeOrderV13(0, buyEscrow, poolPriceTimes(110), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(trader, buyPlacement);
  const TransactionId sellPlacement = seller.wallet.placeOrderV13(1, sellEscrow, poolPriceTimes(90), nodeHeight() + 200, currency.minimumFee(), 0);
  expectSent(seller, sellPlacement);
  confirm();
  const Crypto::Hash buyId = placedOrderId(trader, buyPlacement);
  const ICore::LimitOrderEntry filled = nodeOrder(buyId);
  ASSERT_GT(filled.proceedsHeat, 0u) << "the BUY maker was credited a rebate";

  const Crypto::Hash sellId = placedOrderId(seller, sellPlacement);
  mineUntilUnlocked(seller, currency.minimumFee());
  expectSent(seller, seller.wallet.cancelOrderV13(sellId, currency.minimumFee(), 0, false));
  confirm();
  mineUntilUnlocked(trader, currency.minimumFee());
  const uint64_t xfgBefore = xfgOf(trader);
  const uint64_t heatBefore = heatOf(trader);
  expectSent(trader, trader.wallet.cancelOrderV13(buyId, currency.minimumFee(), 0, false));
  confirm();
  EXPECT_TRUE(nodeOrder(buyId).withdrawn);
  EXPECT_EQ(heatBefore + filled.amount + filled.proceedsHeat, heatOf(trader));
  EXPECT_EQ(xfgBefore + filled.proceedsXfg - currency.minimumFee(), xfgOf(trader));
}

// A stopped order no longer fills; the auto-withdraw finds it and returns its escrow.
TEST_F(HeatWalletScenario, StoppedOrderIsAutoWithdrawn) {
  ScenarioWallet& owner = fundedActor(kActorFunding);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = 10 * parameters::COIN;
  const uint64_t xfgBefore = xfgOf(owner);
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
  EXPECT_EQ(xfgBefore - 3 * currency.minimumFee(), xfgOf(owner));
  EXPECT_EQ(0u, autoWithdrawEndedOrders(owner)) << "a withdrawn order is not withdrawn again";
}

// An order that expires is found by the auto-withdraw, which returns its escrow.
TEST_F(HeatWalletScenario, ExpiredOrderIsAutoWithdrawn) {
  ScenarioWallet& owner = fundedActor(kActorFunding);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(syncAll());
  const uint64_t escrow = 10 * parameters::COIN;
  const uint64_t xfgBefore = xfgOf(owner);
  const TransactionId placement = owner.wallet.placeOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 6, currency.minimumFee(), 0);
  expectSent(owner, placement);
  confirm();
  const Crypto::Hash orderId = placedOrderId(owner, placement);
  ASSERT_TRUE(mineBlocks(minerAddress, 8));
  ASSERT_TRUE(syncAll());
  EXPECT_EQ(1u, autoWithdrawEndedOrders(owner));
  confirm();
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(xfgBefore - 2 * currency.minimumFee(), xfgOf(owner));
}


// Two limit orders placed at once from one wallet with a single funding output:
// the second waits for the first, finds the output spent, and builds nothing.
TEST_F(WalletdScenario, ConcurrentOrdersDoNotSelectTheSameInput) {
  auto green = fundedWalletd(300 * parameters::COIN);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(green->waitSyncedTo(nodeHeight()));
  const size_t transactionsBefore = green->api.getTransactionCount();
  const uint64_t escrow = 10 * parameters::COIN;

  std::vector<std::error_code> failures(2);
  std::vector<std::string> placements(2);
  System::ContextGroup racers(green->dispatcher);
  for (size_t racer = 0; racer < failures.size(); ++racer) {
    racers.spawn([&, racer]() {
      try {
        green->wallet.placeLimitOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0,
                                         placements[racer]);
      } catch (const std::system_error& error) {
        failures[racer] = error.code();
      }
    });
  }
  racers.wait();

  const size_t failed = (failures[0] ? 1 : 0) + (failures[1] ? 1 : 0);
  EXPECT_EQ(1u, failed);
  EXPECT_EQ(transactionsBefore + 1, green->api.getTransactionCount());
  const std::error_code& refusal = failures[0] ? failures[0] : failures[1];
  EXPECT_EQ(make_error_code(error::WRONG_AMOUNT), refusal);
  confirmWith(*green);
  EXPECT_EQ(300 * parameters::COIN - escrow - currency.minimumFee(), green->xfg());
}

// A second withdraw for an order whose first withdraw is still unconfirmed is refused.
TEST_F(WalletdScenario, SecondWithdrawForAnOrderIsRefusedWhileTheFirstIsPending) {
  auto green = fundedWalletd(300 * parameters::COIN);
  ASSERT_TRUE(mineTo(minerAddress, auctionHeight()));
  ASSERT_TRUE(green->waitSyncedTo(nodeHeight()));
  const uint64_t escrow = 10 * parameters::COIN;
  std::string placement;
  green->wallet.placeLimitOrderV13(1, escrow, poolPriceTimes(1000), nodeHeight() + 200, currency.minimumFee(), 0,
                                   placement);
  confirmWith(*green);
  const Crypto::Hash orderId = placedOrderId(placement);
  const uint64_t xfgWhileResting = green->xfg();
  std::string stop;
  green->wallet.cancelLimitOrderV13(orderId, currency.minimumFee(), 0, stop, true);
  confirmWith(*green);
  ASSERT_EQ(1u, autoWithdrawEndedOrders(*green));
  const size_t transactionsWithFirstWithdraw = green->api.getTransactionCount();

  std::string second;
  try {
    green->wallet.cancelLimitOrderV13(orderId, currency.minimumFee(), 0, second, false);
    ADD_FAILURE() << "a second withdraw was built for the order";
  } catch (const std::system_error& error) {
    EXPECT_EQ(make_error_code(error::WRONG_PARAMETERS), error.code());
  }
  EXPECT_EQ(transactionsWithFirstWithdraw, green->api.getTransactionCount());

  confirmWith(*green);
  EXPECT_TRUE(nodeOrder(orderId).withdrawn);
  EXPECT_EQ(xfgWhileResting + escrow - 2 * currency.minimumFee(), green->xfg());
}

// A plain XFG send is not a deposit transaction: it names no deposit, pending or confirmed.
TEST_F(WalletdScenario, PlainSendRecordsNoDeposit) {
  auto green = fundedWalletd(300 * parameters::COIN);
  TransactionParameters send;
  send.destinations.push_back({addWallet().wallet.getAddress(), 5 * parameters::COIN});
  send.fee = currency.minimumFee();
  send.mixIn = 0;
  Crypto::SecretKey transactionSecret;
  const size_t sendId = green->api.transfer(send, transactionSecret);
  EXPECT_EQ(0u, green->api.getTransaction(sendId).depositCount);
  EXPECT_EQ(WALLET_INVALID_DEPOSIT_ID, green->api.getTransaction(sendId).firstDepositId);
  confirmWith(*green);
  EXPECT_EQ(0u, green->api.getTransaction(sendId).depositCount);
  EXPECT_EQ(WALLET_INVALID_DEPOSIT_ID, green->api.getTransaction(sendId).firstDepositId);
}
