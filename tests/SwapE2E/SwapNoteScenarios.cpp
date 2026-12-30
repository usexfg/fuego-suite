// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>
#include <gtest/gtest.h>

#include "Common/StringTools.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteProtocol/CryptoNoteProtocolHandler.h"
#include "IWalletLegacy.h"
#include "IntegrationTestLib/InProcTestNode.h"
#include "Logging/ConsoleLogger.h"
#include "P2p/NetNode.h"
#include "Rpc/RpcServer.h"
#include "CryptoNoteCore/SwapOfferRelay.h"
#include "SwapDaemon/NoteSwapSession.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/ChainRegistry.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapFee.h"
#include "SwapDaemon/SwapP2P.h"
#include "System/Dispatcher.h"
#include "System/Event.h"
#include "Wallet/WalletRpcServer.h"
#include "WalletLegacy/WalletLegacy.h"
#include "crypto/crypto.h"
#include "NewNoteSwap.h"
#include "ScriptedChain.h"
#include "SwapDaemon/RpcServer.h"
#include "Logging/LoggerGroup.h"
// httplib's classes differ with this definition, and the libraries have it.
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#error "compile with CPPHTTPLIB_OPENSSL_SUPPORT, as the linked libraries are"
#endif
#include <HTTP/httplib.h>
#include <arpa/inet.h>
#include <atomic>
#include <csignal>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <random>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;

using namespace CryptoNote;
using namespace XfgSwap;

namespace XfgSwap {

struct SwapDaemonTestAccess {
  static SwapDatabase& db(SwapDaemon& daemon) { return daemon.m_db; }
  static void registerChain(SwapDaemon& daemon, SwapPair pair, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(pair, std::move(client));
  }
  static void openPair(SwapDaemon& daemon, SwapPair pair, bool open = true) {
    if (open) daemon.m_pairsOpenedForTest.insert(static_cast<uint8_t>(pair));
    else daemon.m_pairsOpenedForTest.erase(static_cast<uint8_t>(pair));
  }
  static void listen(SwapDaemon& daemon, uint16_t port) {
    daemon.m_p2p = std::make_unique<SwapP2P>(port, "127.0.0.1", daemon.m_logger);
    daemon.m_p2p->setMessageCallback([&daemon](const SwapMessage& message) { daemon.onP2pMessage(message); });
    ASSERT_TRUE(daemon.m_p2p->start());
  }
  static void silence(SwapDaemon& daemon) {
    if (daemon.m_p2p) daemon.m_p2p->stop();
    daemon.m_p2p.reset();
  }
  static std::string amountRefusal(SwapDaemon& daemon, const SwapParams& params) {
    return daemon.noteSwapAmountRefusal(params);
  }
  static auto& logger(SwapDaemon& daemon) { return daemon.m_logger; }
  static FuegoRpcClient& rpc(SwapDaemon& daemon) { return daemon.m_rpc; }
  static void usePrices(SwapDaemon& daemon, PriceFeed& primary, PriceFeed& secondary) {
    daemon.m_priceWorker.~PriceWorker();
    new (&daemon.m_priceWorker) PriceWorker(&primary, &secondary, daemon.m_pricePolicy);
  }
  static double xfgUsd(SwapDaemon& daemon) {
    daemon.refreshHearthPrice();
    if (daemon.m_oracle.getLiveXfgUsd() <= 0.0) daemon.m_oracle.setLiveXfgUsd(1.0);
    return daemon.m_oracle.getLiveXfgUsd();
  }
  static bool mayStart(SwapDaemon& daemon, SwapPair pair, std::string& reason) {
    return daemon.canStartNewSwap(pair, SwapRole::BOB, &reason, true);
  }
  static bool deliver(SwapDaemon& daemon, const PeerMessage& message) { return daemon.handlePeerMessage(message); }
  static bool sign(SwapDaemon& daemon, PeerMessage& message, const SwapParams& sender) {
    (void)daemon;
    return signPeerMessage(message, sender.ourSwapPubKey, sender.ourSwapSecKey);
  }
  static bool claimFor(SwapDaemon& daemon, SwapParams& params, const Crypto::SecretKey& secret) {
    std::vector<CryptoNote::Transaction> claims;
    if (!daemon.noteSession(params, false).claimTransactions(&secret, claims)) return false;
    saveSpends(params, claims);
    return true;
  }
  static void saveSpends(SwapParams& params, const std::vector<CryptoNote::Transaction>& txs) {
    for (size_t i = 0; i < txs.size(); ++i) {
      params.noteEscrow.notes[i].spendTxHex = Common::toHex(toBinaryArray(txs[i]));
      params.noteEscrow.notes[i].spendTxId = Common::podToHex(getObjectHash(txs[i]));
    }
  }
  static bool cooperativeRefundFor(SwapDaemon& daemon, SwapStateMachine& sm) {
    std::vector<CryptoNote::Transaction> refunds;
    if (!daemon.advanceNoteRound(sm, true) || !daemon.noteSession(sm.params(), true).claimTransactions(nullptr, refunds))
      return false;
    saveSpends(sm.params(), refunds);
    sm.params().escrowRefundBroadcast = true;
    return daemon.m_db.saveSwap(sm);
  }
  static bool noteRings(SwapDaemon& daemon, const NoteEscrowRecord& record, std::vector<SwapNoteRingMembers>& rings) {
    return daemon.buildNoteRings(record, rings);
  }
  static std::string newSwapRefusal(SwapDaemon& daemon) { return daemon.newSwapRefusalFromNode(); }
  static bool refundFor(SwapDaemon& daemon, SwapParams& params, const AccountPublicAddress& payout) {
    CryptoNote::Transaction refund;
    if (!daemon.noteSession(params, false).refundTransaction(payout, daemon.noteMinimumFee(), refund)) return false;
    params.escrowRefundTxHex = Common::toHex(toBinaryArray(refund));
    params.escrowRefundTxId = Common::podToHex(getObjectHash(refund));
    params.escrowRefundBroadcast = true;
    return true;
  }
  static std::vector<RandomOutputEntry> outputsOf(SwapDaemon& daemon, uint64_t amount) {
    std::vector<RandomOutputEntry> outputs;
    EXPECT_TRUE(daemon.m_rpc.getRandomOutputs(amount, 1000, outputs));
    return outputs;
  }
  static bool hasDecoys(SwapDaemon& daemon, const NoteEscrowRecord& record, uint64_t amount) {
    std::vector<RandomOutputEntry> decoys;
    return daemon.noteDecoys(record, amount, decoys);
  }
  static std::string lockRefusal(SwapDaemon& daemon, SwapStateMachine& machine) {
    return daemon.noteLockRefusal(machine);
  }
};

}  // namespace XfgSwap

namespace {
struct NodePool {
  using Member = CryptoNote::tx_memory_pool CryptoNote::core::*;
  friend Member memberOf(NodePool);
};
template <typename Tag, typename Tag::Member member>
struct Reach {
  friend typename Tag::Member memberOf(Tag) { return member; }
};
template struct Reach<NodePool, &CryptoNote::core::m_mempool>;
}  // namespace

namespace CryptoNote {
// A wallet that is not this one: the same swap-note funding, time locked.
struct WalletLegacyTestAccess {
  static TransactionId sendLockedSwapNotes(WalletLegacy& wallet, const std::vector<std::pair<std::string, uint64_t>>& notes,
                                           uint64_t fee, uint64_t mixin, uint64_t unlockTime) {
    std::vector<WalletLegacyTransfer> transfers;
    std::vector<Crypto::PublicKey> keys;
    for (const auto& note : notes) {
      WalletLegacyTransfer transfer;
      transfer.address = wallet.getAddress();
      transfer.amount = static_cast<int64_t>(note.second);
      transfers.push_back(transfer);
      keys.emplace_back();
      Common::podFromHex(note.first, keys.back());
    }
    static Crypto::SecretKey secret;  // written when the transaction is built, after this returns
    TransactionId id = 0;
    std::unique_ptr<WalletRequest> request;
    std::deque<std::unique_ptr<WalletLegacyEvent>> events;
    {
      std::unique_lock<std::mutex> lock(wallet.m_cacheMutex);
      request = wallet.m_sender->makeSendRequest(secret, false, id, events, transfers, fee, "", mixin, unlockTime,
                                                 std::vector<TransactionMessage>(), 0, &keys);
    }
    wallet.notifyClients(events);
    if (request) {
      wallet.m_asyncContextCounter.addAsyncContext();
      request->perform(wallet.m_node, std::bind(&WalletLegacy::sendTransactionCallback, &wallet, std::placeholders::_1,
                                                std::placeholders::_2));
    }
    return id;
  }
};
}  // namespace CryptoNote

namespace {

const std::chrono::seconds kWaitLimit(120);
const uint16_t kFirstPort = 27400;
const uint64_t kChainClockLeadSeconds = 20 * 60 * 60;
const size_t kRingMinimum = 8;
const uint64_t kSwapAmount = 1500000;
const uint64_t kOtherSwapAmount = 4500000;
const uint32_t kRefundAfterBlocks = 260;
// The pool forgets a transaction after 12 hours of 480 s blocks; 10 more for a reorganisation.
const uint32_t kClearAfterBlocks = 100;
const char* const kRpcUser = "swap";
const char* const kRpcPassword = "swap-e2e-password";

class SynchronizedProtocolHandler : public CryptoNoteProtocolHandler {
public:
  using CryptoNoteProtocolHandler::CryptoNoteProtocolHandler;
  bool isSynchronized() const override { return true; }
  uint32_t getObservedHeight() const override {
    return std::max(CryptoNoteProtocolHandler::getObservedHeight(), networkHeight ? networkHeight->load() : 0);
  }
  const std::atomic<uint32_t>* networkHeight = nullptr;
};

// The test node has no connections of its own; getinfo reports these.
class PeeredNodeServer : public NodeServer {
public:
  using NodeServer::NodeServer;
  uint64_t get_connections_count() override { return peers ? peers->load() : 0; }
  const std::atomic<uint64_t>* peers = nullptr;
};

// Stands before a wallet server: `answer` may hold a request up or answer it itself.
class WalletProxy {
public:
  using Answer = std::function<bool(const std::string& body, httplib::Response& response)>;
  WalletProxy(uint16_t wallet, Answer answer) {
    m_server.Post(".*", [wallet, answer](const httplib::Request& request, httplib::Response& response) {
      if (answer(request.body, response)) return;
      httplib::Client real("127.0.0.1", wallet);
      real.set_read_timeout(120, 0);
      const auto reply = real.Post(request.path,
                                   httplib::Headers{{"Authorization", request.get_header_value("Authorization")}},
                                   request.body, "application/json");
      response.status = reply ? reply->status : 500;
      if (reply) response.set_content(reply->body, "application/json");
    });
    m_port = static_cast<uint16_t>(m_server.bind_to_any_port("127.0.0.1"));
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    while (!m_server.is_running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ~WalletProxy() {
    m_server.stop();
    m_thread.join();
  }
  uint16_t port() const { return m_port; }

private:
  httplib::Server m_server;
  std::thread m_thread;
  uint16_t m_port = 0;
};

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

class FixedFeed : public PriceFeed {
public:
  FixedFeed(const std::string& feed, double ethUsd) : m_feed(feed), m_ethUsd(ethUsd) {}
  const char* name() const override { return m_feed.c_str(); }
  std::vector<std::string> assets() const override { return {"ETH"}; }
  FeedResult fetch(const PricePolicy&) override {
    FeedResult result;
    result.feedName = m_feed;
    result.transportOk = true;
    AssetPrice& price = result.assets["ETH"];
    price.ok = true;
    price.observation.price = m_ethUsd;
    price.observation.providerTimestamp = std::time(nullptr);
    price.observation.fetchTimestamp = std::time(nullptr);
    return result;
  }

private:
  std::string m_feed;
  double m_ethUsd;
};

class Served {
public:
  using Body = std::function<void(System::Dispatcher&, std::promise<void>&, System::Event&)>;
  explicit Served(Body body) {
    std::promise<void> started;
    std::future<void> ready = started.get_future();
    m_thread = std::thread([this, body, &started] {
      System::Dispatcher dispatcher;
      System::Event stop(dispatcher);
      m_dispatcher = &dispatcher;
      m_stop = &stop;
      body(dispatcher, started, stop);
    });
    ready.get();
  }
  ~Served() {
    System::Event* stop = m_stop;
    m_dispatcher->remoteSpawn([stop] { stop->set(); });
    m_thread.join();
  }

private:
  std::thread m_thread;
  System::Dispatcher* m_dispatcher = nullptr;
  System::Event* m_stop = nullptr;
};

struct ScenarioWallet {
  ScenarioWallet(Currency& currency, INode& node, Logging::ILogger& logger) : wallet(currency, node, logger) {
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

// Lets a test act between a record's version check and the rename that commits it.
std::function<void(const std::string& from, const std::string& to)> beforeRename;
}

extern "C" int rename(const char* from, const char* to) noexcept {
  static const auto real = reinterpret_cast<int (*)(const char*, const char*)>(dlsym(RTLD_NEXT, "rename"));
  if (beforeRename) beforeRename(from, to);
  return real(from, to);
}

namespace {

class SwapNoteScenario : public ::testing::Test {
protected:
  SwapNoteScenario() : SwapNoteScenario(true) {}
  explicit SwapNoteScenario(bool testnet)
      : logger(Logging::ERROR),
        currency(CurrencyBuilder(logger).testnet(testnet).testnetMinMixin(kRingMinimum).currency()) {}

  struct Party {
    std::string dataDir;
    uint16_t peerPort = 0;
    uint16_t walletPort = 0;
    ScenarioWallet* wallet = nullptr;
    std::unique_ptr<Served> walletRpc;
    std::unique_ptr<SwapDaemon> daemon;
    Crypto::SecretKey makerSecret;
    Crypto::PublicKey makerPublic;
    uint16_t nodePort = 0;
  };

  void SetUp() override {
    dataDir = (boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("swap-e2e-%%%%%%%%")).string();
    boost::filesystem::create_directories(dataDir);
    Tests::TestNodeConfiguration cfg;
    cfg.nodeType = Tests::NodeType::InProcess;
    cfg.testnet = true;
    cfg.p2pPort = kFirstPort;
    cfg.rpcPort = 0;
    cfg.dataDir = dataDir + "/node";
    boost::filesystem::create_directories(cfg.dataDir);
    node.reset(new Tests::InProcTestNode(cfg, currency));
    ASSERT_TRUE(node->makeINode(inode));

    nodeRpc.reset(new Served([this](System::Dispatcher& dispatcher, std::promise<void>& started, System::Event& stop) {
      SynchronizedProtocolHandler protocol(currency, dispatcher, core_(), nullptr, logger);
      protocol.networkHeight = &networkHeight;
      PeeredNodeServer p2p(dispatcher, protocol, logger);
      p2p.peers = &networkPeers;
      CryptoNote::RpcServer server(dispatcher, logger, core_(), p2p, protocol);
      server.start("127.0.0.1", kRpcPort);
      started.set_value();
      stop.wait();
      server.stop();
    }));

    miner.reset(new ScenarioWallet(currency, *inode, logger));
    minerAddress = miner->wallet.getAddress();
  }

  void TearDown() override {
    for (Party* party : {&alice, &bob}) {
      if (party->daemon) SwapDaemonTestAccess::silence(*party->daemon);
      party->daemon.reset();
      party->walletRpc.reset();
    }
    aliceWallet.reset();
    bobWallet.reset();
    miner.reset();
    nodeRpc.reset();
    inode.reset();
    if (node) {
      node->stopDaemon();
      node.reset();
    }
    boost::system::error_code ignored;
    if (!::getenv("SWAP_E2E_KEEP")) boost::filesystem::remove_all(dataDir, ignored);
  }

  core& core_() { return node->getCore(); }
  uint32_t height() { return core_().get_current_blockchain_height(); }

  void mineBlock() {
    Block block;
    uint64_t difficulty = 0;
    ASSERT_TRUE(node->getBlockTemplate(minerAddress, block, difficulty));
    const uint32_t tipHeight = height() - 1;
    Block tip;
    ASSERT_TRUE(core_().getBlockByHash(core_().getBlockIdByHeight(tipHeight), tip));
    block.timestamp = std::max<uint64_t>(tip.timestamp + currency.difficultyTarget(), chainClockStart);
    if (block.majorVersion >= BLOCK_MAJOR_VERSION_2) {
      TransactionExtraMergeMiningTag tag = boost::value_initialized<TransactionExtraMergeMiningTag>();
      ASSERT_TRUE(get_aux_block_header_hash(block, tag.merkleRoot));
      block.parentBlock.baseTransaction.extra.clear();
      ASSERT_TRUE(appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag));
    }
    Crypto::cn_context context;
    Crypto::Hash proofOfWork;
    for (block.nonce = 0; !currency.checkProofOfWork(context, block, difficulty, proofOfWork); ++block.nonce) {
    }
    const uint32_t before = height();
    ASSERT_TRUE(node->submitBlock(Common::toHex(toBinaryArray(block))));
    ASSERT_EQ(before + 1, height()) << "the node refused the block";
  }

  void mine(uint32_t count) {
    for (uint32_t i = 0; i < count && !HasFatalFailure(); ++i) mineBlock();
  }

  // As if the requested fundings were long enough ago to be cleared.
  void age(Party& party, const std::string& swapId) {
    ASSERT_GT(height(), kClearAfterBlocks + 1);
    const uint32_t old = height() - 1 - kClearAfterBlocks;
    edit(party, swapId, [old](SwapParams& params) {
      NoteEscrowRecord& record = params.noteEscrow;
      if (record.fundingIntentHeight != 0) record.fundingIntentHeight = std::min(record.fundingIntentHeight, old);
      if (record.feeFundingIntentHeight != 0)
        record.feeFundingIntentHeight = std::min(record.feeFundingIntentHeight, old);
    });
  }

  std::vector<std::string> escrowKeys(const std::string& swapId) {
    std::vector<std::string> keys;
    for (const auto& entry : record(bob, swapId).params().noteEscrow.notes) {
      if (!entry.fee) keys.push_back(Common::podToHex(entry.note.key));
    }
    return keys;
  }

  // Transactions on the chain or in the pool that pay the escrow keys.
  size_t escrowPayments(const std::string& swapId) {
    std::vector<SwapPayment> found;
    EXPECT_TRUE(SwapDaemonTestAccess::rpc(*bob.daemon).findSwapPayments("", escrowKeys(swapId), 1, found));
    return found.size();
  }

  bool waitFor(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
  }

  void send(ScenarioWallet& from, std::vector<WalletLegacyTransfer> transfers) {
    WalletLegacyTransaction tx;
    for (int attempt = 0; attempt < 5 && !HasFatalFailure(); ++attempt) {
      Crypto::SecretKey secret;
      std::vector<WalletLegacyTransfer> wanted = transfers;
      const TransactionId id = from.wallet.sendTransaction(secret, wanted, currency.minimumFee(), "", kRingMinimum);
      ASSERT_NE(WALLET_LEGACY_INVALID_TRANSACTION_ID, id);
      ASSERT_TRUE(waitFor([&] {
        return from.wallet.getTransaction(id, tx) && tx.state != WalletLegacyTransactionState::Sending;
      }));
      ASSERT_TRUE(from.wallet.getTransaction(id, tx));
      if (tx.state == WalletLegacyTransactionState::Active) return;
      mine(10);
    }
    ASSERT_EQ(WalletLegacyTransactionState::Active, tx.state);
  }

  void fundFunder() {
    mine(200);
    const std::string bobAddress = bob.wallet->wallet.getAddress();
    std::vector<uint64_t> notes;
    ASSERT_TRUE(planSwapNotes(kSwapAmount, notes));
    for (const uint64_t amount : {kSwapAmount, kOtherSwapAmount}) {
      std::vector<uint64_t> feeNotes;
      ASSERT_TRUE(planSwapFeeNotes(swapProtocolFee(amount), currency.minimumFee(), feeNotes));
      notes.insert(notes.end(), feeNotes.begin(), feeNotes.end());
      std::vector<uint64_t> escrowNotes;
      ASSERT_TRUE(planSwapNotes(amount, escrowNotes));
      if (amount == kOtherSwapAmount) notes.insert(notes.end(), escrowNotes.begin(), escrowNotes.end());
    }
    std::sort(notes.begin(), notes.end());
    notes.erase(std::unique(notes.begin(), notes.end()), notes.end());
    std::vector<WalletLegacyTransfer> transfers;
    for (int copy = 0; copy < 16; ++copy) {
      for (uint64_t amount : notes) transfers.push_back({minerAddress, static_cast<int64_t>(amount)});
      if (funderPieces.empty()) transfers.push_back({bobAddress, static_cast<int64_t>(kSwapAmount * 4)});
    }
    uint64_t pieces = 0;
    for (const uint64_t piece : funderPieces) {
      transfers.push_back({bobAddress, static_cast<int64_t>(piece)});
      pieces += piece;
    }
    ASSERT_TRUE(waitFor([&] { return miner->wallet.actualBalance() >= kSwapAmount * 80; }));
    send(*miner, transfers);
    mine(20);
    const uint64_t expected = funderPieces.empty() ? kSwapAmount * 64 : pieces;
    ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.actualBalance() >= expected; }));
  }

  // What the seller's money arrives in; empty for plenty of outputs.
  std::vector<uint64_t> funderPieces;

  void startWalletRpc(Party& party) {
    ScenarioWallet* wallet = party.wallet;
    const uint16_t port = party.walletPort;
    party.walletRpc.reset(new Served(
        [this, wallet, port](System::Dispatcher& dispatcher, std::promise<void>& started, System::Event& stop) {
          Tools::wallet_rpc_server server(dispatcher, daemonLogger, wallet->wallet, *inode, currency, dataDir + "/wallet");
          server.configure("127.0.0.1", port, kRpcUser, kRpcPassword);
          dispatcher.remoteSpawn([&started] { started.set_value(); });
          System::Event running(dispatcher);
          dispatcher.remoteSpawn([&] {
            stop.wait();
            server.send_stop_signal();
            running.set();
          });
          server.run();
          running.wait();
        }));
  }

  void startDaemon(Party& party) {
    party.daemon.reset(new SwapDaemon("127.0.0.1", party.nodePort ? party.nodePort : kRpcPort, party.dataDir, daemonLogger, std::string("testnet"),
                                      std::string("testnet")));
    party.daemon->setWalletRpc("127.0.0.1", party.walletPort, kRpcUser, kRpcPassword);
    party.daemon->setMakerKeys(party.makerSecret, party.makerPublic);
    SwapDaemonTestAccess::registerChain(*party.daemon, SwapPair::ETH, std::make_unique<ScriptedClient>(chain));
    // Ethereum is closed for new swaps; these scenarios open it for themselves.
    SwapDaemonTestAccess::openPair(*party.daemon, SwapPair::ETH, ethOpen);
    SwapDaemonTestAccess::listen(*party.daemon, party.peerPort);
  }

  bool ethOpen = true;

  void closeEth() {
    ethOpen = false;
    for (Party* party : {&alice, &bob}) SwapDaemonTestAccess::openPair(*party->daemon, SwapPair::ETH, false);
  }

  void restart(Party& party) {
    SwapDaemonTestAccess::silence(*party.daemon);
    party.daemon.reset();
    startDaemon(party);
  }

  void startParties() {
    bobWallet.reset(new ScenarioWallet(currency, *inode, logger));
    aliceWallet.reset(new ScenarioWallet(currency, *inode, logger));
    bob.wallet = bobWallet.get();
    alice.wallet = aliceWallet.get();
    uint16_t port = kFirstPort + 10;
    for (Party* party : {&alice, &bob}) {
      party->dataDir = dataDir + (party == &alice ? "/alice" : "/bob");
      boost::filesystem::create_directories(party->dataDir);
      party->peerPort = port++;
      party->walletPort = port++;
      Crypto::generate_keys(party->makerPublic, party->makerSecret);
    }
    fundFunder();
    if (HasFatalFailure()) return;
    for (Party* party : {&alice, &bob}) {
      startWalletRpc(*party);
      startDaemon(*party);
    }
  }

  void createSwap(const std::string& swapId, uint64_t amount = kSwapAmount, uint32_t refundHeight = 0) {
    NewNoteSwap swap;
    swap.swapId = swapId;
    swap.xfgAmount = amount;
    swap.xfgRefundHeight = refundHeight ? refundHeight : height() + kRefundAfterBlocks;
    swap.counterSeconds = kCounterLock;
    swap.buyerPeerPort = alice.peerPort;
    swap.sellerPeerPort = bob.peerPort;
    const std::array<SwapStateMachine, 2> records = newNoteSwapRecords(swap);
    ASSERT_TRUE(SwapDaemonTestAccess::db(*alice.daemon).saveSwap(records[0]));
    ASSERT_TRUE(SwapDaemonTestAccess::db(*bob.daemon).saveSwap(records[1]));
  }

  SwapStateMachine record(Party& party, const std::string& swapId) {
    SwapStateMachine machine;
    if (SwapDaemonTestAccess::db(*party.daemon).loadSwap(swapId, machine)) return machine;
    std::ifstream archived(party.dataDir + "/archive/" + swapId + ".json", std::ios::binary);
    EXPECT_TRUE(archived.is_open()) << "no record of " << swapId;
    std::ostringstream json;
    json << archived.rdbuf();
    return SwapStateMachine::deserialize(json.str());
  }

  // Both funding transactions of a swap, sent by the same pass, and the swap completed.
  void expectBothFundingsAtOnce(const std::string& swapId) {
    const auto funded = [&](bool fee) {
      const SwapParams& params = record(bob, swapId).params();
      return (fee ? params.noteEscrow.feeFundingTxHash : params.escrowTxHash) != Crypto::Hash{};
    };
    for (int i = 0; i < 20 && !funded(true); ++i) {
      tick(alice, swapId);
      tick(bob, swapId);
    }
    ASSERT_TRUE(funded(true)) << describe(swapId);
    EXPECT_TRUE(funded(false)) << "the escrow funding waited for the fee funding's change";
    ASSERT_TRUE(runUntil(swapId, [&] {
      return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
    }, 120)) << describe(swapId);
  }

  SwapState state(Party& party, const std::string& swapId) { return record(party, swapId).currentState(); }

  void tick(Party& party, const std::string& swapId) {
    if (!record(party, swapId).isTerminal()) party.daemon->processSwap(swapId);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }

  void turn(const std::string& swapId) {
    if (restartEveryTurn) {
      restart(alice);
      restart(bob);
    }
    for (Party* party : {&alice, &bob}) tick(*party, swapId);
    mine(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }

  bool restartEveryTurn = false;

  void expectFunderPaidOnlyNetworkFees(uint64_t before) {
    const uint64_t fees = 2 * currency.minimumFee(BLOCK_MAJOR_VERSION_11, 2 * MAX_SWAP_NOTES);
    EXPECT_TRUE(waitFor([&] { return balance(*bob.wallet) + fees >= before; }))
        << before << " before, " << balance(*bob.wallet) << " after";
    EXPECT_LE(balance(*bob.wallet), before);
  }

  bool runUntil(const std::string& swapId, const std::function<bool()>& done, int turns = 60) {
    for (int i = 0; i < turns && !done() && !HasFatalFailure(); ++i) turn(swapId);
    return done();
  }

  std::vector<NoteEscrowNote> allNotesOf(Party& party, const std::string& swapId) {
    return record(party, swapId).params().noteEscrow.notes;
  }

  std::string describe(const std::string& swapId) {
    const auto of = [&](Party& party) {
      return std::string(party.daemon ? swapStateToString(state(party, swapId)) : "stopped");
    };
    return "alice " + of(alice) + ", bob " + of(bob);
  }

  void edit(Party& party, const std::string& swapId, const std::function<void(SwapParams&)>& change) {
    ASSERT_TRUE(SwapDaemonTestAccess::db(*party.daemon).updateSwap(swapId, [&](SwapStateMachine& machine) {
      change(machine.params());
      return true;
    }));
  }

  // `xfg-swapd refund` as a user runs it: a process of its own on the seller's directory.
  pid_t startRefundCommand(const std::string& swapId, const std::string& preload = std::string()) {
    return startCommand({}, {"refund", swapId}, preload);
  }

  pid_t startCommand(const std::vector<std::string>& options, const std::vector<std::string>& command,
                     const std::string& preload = std::string()) {
    const std::string config = dataDir + "/cli.json";
    std::ofstream(config) << "{\"network\":\"testnet\",\"xfg_secret_key\":\"" << Common::podToHex(bob.makerSecret) << "\"}";
    std::vector<std::string> words = {SWAP_XFGSWAPD, "--testnet", "--fuegod-port", std::to_string(kRpcPort),
                                      "--data-dir", bob.dataDir, "--swap-config", config};
    words.insert(words.end(), options.begin(), options.end());
    words.insert(words.end(), command.begin(), command.end());
    std::vector<char*> argv;
    for (std::string& word : words) argv.push_back(&word[0]);
    argv.push_back(nullptr);
    std::vector<char*> env;
    for (char** entry = environ; *entry; ++entry) env.push_back(*entry);
    std::string preloaded = "LD_PRELOAD=" + preload;
    if (!preload.empty()) env.push_back(&preloaded[0]);
    std::string password = std::string("XFG_SWAPD_WALLET_RPC_PASSWORD=") + kRpcPassword;
    env.push_back(&password[0]);
    env.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 1, commandLog().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&actions, 1, 2);
    pid_t child = -1;
    EXPECT_EQ(0, posix_spawn(&child, SWAP_XFGSWAPD, &actions, nullptr, argv.data(), env.data()));
    posix_spawn_file_actions_destroy(&actions);
    return child;
  }

  std::string commandLog() const { return dataDir + "/command.log"; }

  std::string commandOutput() const {
    std::ostringstream text;
    text << std::ifstream(commandLog()).rdbuf();
    return text.str();
  }

  uint64_t balance(ScenarioWallet& wallet) { return wallet.wallet.actualBalance() + wallet.wallet.pendingBalance(); }

  static std::string feeTransactionOf(const SwapStateMachine& machine) {
    for (const NoteEscrowNote& entry : machine.params().noteEscrow.notes) {
      if (entry.fee) return entry.spendTxId;
    }
    return "";
  }

  bool paid(const SwapStateMachine& machine) {
    Crypto::Hash hash;
    Transaction tx;
    return Common::podFromHex(feeTransactionOf(machine), hash) && core_().getTransaction(hash, tx, false);
  }

  size_t savedRefundInputs(const std::string& swapId) {
    BinaryArray blob;
    Transaction refund;
    if (!Common::fromHex(record(bob, swapId).params().escrowRefundTxHex, blob) || !fromBinaryArray(refund, blob)) return 0;
    return refund.inputs.size();
  }

  uint64_t feesCollected() { return core_().get_blockchain_storage().getTotalAuntPolFeesCollected(); }

  uint64_t networkFeeOf(const Transaction& tx) {
    uint64_t in = 0, out = 0;
    for (const auto& input : tx.inputs) {
      if (input.type() == typeid(KeyInput)) in += boost::get<KeyInput>(input).amount;
      if (input.type() == typeid(TransactionInputSwapNoteRefund))
        in += boost::get<TransactionInputSwapNoteRefund>(input).amount;
    }
    for (const auto& output : tx.outputs) out += output.amount;
    std::vector<TransactionExtraField> fields;
    EXPECT_TRUE(parseTransactionExtra(tx.extra, fields));
    TransactionExtraAuntPolFee fee;
    if (findTransactionExtraFieldByType(fields, fee)) out += fee.amount;
    return in - out;
  }

  static std::vector<int> extraShape(const Transaction& tx) {
    std::vector<TransactionExtraField> fields;
    EXPECT_TRUE(parseTransactionExtra(tx.extra, fields));
    std::vector<int> shape;
    for (const auto& field : fields) shape.push_back(field.which());
    return shape;
  }

  void expectShapedLike(const Transaction& payment, const Transaction& tx) {
    EXPECT_EQ(payment.version, tx.version);
    EXPECT_EQ(payment.unlockTime, tx.unlockTime);
    EXPECT_EQ(extraShape(payment), extraShape(tx));
    const std::set<size_t> walletRingSizes{9, 17, 33};
    std::set<size_t> used;
    for (const auto& input : tx.inputs) {
      ASSERT_TRUE(input.type() == typeid(KeyInput));
      used.insert(boost::get<KeyInput>(input).outputIndexes.size());
    }
    EXPECT_EQ(1u, used.size()) << "inputs of one payment share a ring size";
    EXPECT_EQ(1u, walletRingSizes.count(*used.begin())) << "ring of " << *used.begin();
    for (const auto& output : tx.outputs) EXPECT_TRUE(output.target.type() == typeid(KeyOutput));
    const auto ascending = [](const Transaction& transaction) {
      return std::is_sorted(transaction.outputs.begin(), transaction.outputs.end(),
                            [](const TransactionOutput& a, const TransactionOutput& b) { return a.amount < b.amount; });
    };
    EXPECT_TRUE(ascending(payment));
    EXPECT_TRUE(ascending(tx));
  }

  Transaction transactionOf(const std::string& hashHex) {
    Crypto::Hash hash;
    EXPECT_TRUE(Common::podFromHex(hashHex, hash));
    Transaction tx;
    EXPECT_TRUE(core_().getTransaction(hash, tx, true));
    return tx;
  }

  // The escrow notes; the fee notes come after them in the record.
  std::vector<NoteEscrowNote> notesOf(Party& party, const std::string& swapId) {
    std::vector<NoteEscrowNote> escrow;
    const SwapStateMachine machine = record(party, swapId);
    for (const NoteEscrowNote& entry : machine.params().noteEscrow.notes) {
      if (!entry.fee) escrow.push_back(entry);
    }
    return escrow;
  }

  std::vector<std::string> spendIds(Party& party, const std::string& swapId) {
    std::vector<std::string> ids;
    for (const NoteEscrowNote& entry : notesOf(party, swapId)) ids.push_back(entry.spendTxId);
    return ids;
  }

  std::vector<std::string> spendHexes(Party& party, const std::string& swapId) {
    std::vector<std::string> txs;
    for (const NoteEscrowNote& entry : notesOf(party, swapId)) txs.push_back(entry.spendTxHex);
    return txs;
  }

  // In a block or waiting in the pool.
  bool known(const std::string& hashHex) {
    Crypto::Hash hash;
    if (!Common::podFromHex(hashHex, hash)) return false;
    Transaction tx;
    if (core_().getTransaction(hash, tx, false)) return true;
    for (const Transaction& waiting : core_().getPoolTransactions())
      if (getObjectHash(waiting) == hash) return true;
    return false;
  }

  size_t knownOf(const std::vector<std::string>& ids) {
    return std::count_if(ids.begin(), ids.end(), [&](const std::string& id) { return known(id); });
  }

  // Runs the swap until the buyer has signed and saved every claim and sent
  // none, then gives the notes after the first the due height `later`.
  void untilTheBuyerClaims(const std::string& swapId) {
    for (int i = 0; i < 60 && state(alice, swapId) != SwapState::ADAPTOR_SECRET_REVEALED; ++i) tick(alice, swapId);
    ASSERT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(alice, swapId)) << describe(swapId);
  }

  void saveTheClaimsUnsent(const std::string& swapId, uint32_t later) {
    createSwap(swapId);
    ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; }, 120)) << describe(swapId);
    const Crypto::SecretKey secret = record(bob, swapId).params().adaptorSecret;
    edit(alice, swapId, [&](SwapParams& params) {
      ASSERT_TRUE(params.noteEscrow.notes.front().spendTxHex.empty());
      ASSERT_TRUE(SwapDaemonTestAccess::claimFor(*alice.daemon, params, secret));
      for (NoteEscrowNote& entry : params.noteEscrow.notes) entry.spendDueHeight = later;
      params.noteEscrow.notes.front().spendDueHeight = height();
    });
    untilTheBuyerClaims(swapId);
  }

  // Every transaction of the funder's in this swap, and the balance they leave.
  void expectNoFeeAndAllReturned(const std::string& swapId, uint64_t before, uint64_t collected) {
    const SwapParams params = record(bob, swapId).params();
    std::set<std::string> ids{Common::podToHex(params.escrowTxHash),
                              Common::podToHex(params.noteEscrow.feeFundingTxHash), params.escrowRefundTxId};
    for (const NoteEscrowNote& entry : params.noteEscrow.notes) ids.insert(entry.spendTxId);
    ids.erase("");
    ids.erase(std::string(64, '0'));
    uint64_t fees = 0;
    for (const std::string& id : ids) {
      Crypto::Hash hash;
      Transaction tx;
      if (Common::podFromHex(id, hash) && core_().getTransaction(hash, tx, false)) fees += networkFeeOf(tx);
    }
    EXPECT_EQ(collected, feesCollected()) << "a swap that did not complete paid a fee";
    EXPECT_TRUE(waitFor([&] { return balance(*bob.wallet) == before - fees; }))
        << before - balance(*bob.wallet) << " gone, network fees " << fees;
  }

  // The fee transaction as `party` can assemble it from its own record.
  Transaction feeTransactionFrom(Party& party, const std::string& swapId, const Crypto::SecretKey* secret) {
    SwapParams params = record(party, swapId).params();
    const Currency* parser = &currency;
    NoteSwapSession session(params, [parser](const std::string& text, AccountPublicAddress& address) {
      return parser->parseAccountAddressString(text, address);
    });
    std::vector<Transaction> txs;
    EXPECT_TRUE(session.claimTransactions(secret, txs));
    return txs.empty() ? Transaction() : txs.back();
  }

  bool submit(const Transaction& tx) {
    SwapDaemonTestAccess::rpc(*alice.daemon).sendRawTransaction(Common::toHex(toBinaryArray(tx)));
    return known(Common::podToHex(getObjectHash(tx)));
  }

  void refundAfterTheTimeout(const std::string& swapId) {
    const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
    if (height() < refundHeight) mine(refundHeight - height());
    for (int i = 0; i < 40 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
      restart(bob);
      bob.daemon->processSwap(swapId);
      mine(1);
    }
    EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  }

  static const uint16_t kRpcPort = kFirstPort + 5;

  Logging::ConsoleLogger logger;
  Logging::ConsoleLogger daemonLogger{Logging::INFO};
  Currency currency;
  std::string dataDir;
  std::string minerAddress;
  const uint64_t chainClockStart = static_cast<uint64_t>(std::time(nullptr)) - kChainClockLeadSeconds;
  std::unique_ptr<Tests::InProcTestNode> node;
  std::unique_ptr<INode> inode;
  std::atomic<uint32_t> networkHeight{0};
  std::atomic<uint64_t> networkPeers{1};
  std::unique_ptr<Served> nodeRpc;
  std::unique_ptr<ScenarioWallet> miner;
  std::unique_ptr<ScenarioWallet> bobWallet;
  std::unique_ptr<ScenarioWallet> aliceWallet;
  ScriptedChain chain;
  Party alice;
  Party bob;
};

TEST_F(SwapNoteScenario, M1ACompletedSwapCreditsTheFeeOnceAndBothSidesPayOnePercent) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "1111111111111111111111111111111111111111111111111111111111111111";
  createSwap(swapId);
  const uint64_t bobBefore = bob.wallet->wallet.actualBalance() + bob.wallet->wallet.pendingBalance();

  const uint64_t collected = feesCollected();
  const uint64_t aliceBefore = balance(*alice.wallet);
  restartEveryTurn = true;
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 100)) << describe(swapId);
  EXPECT_EQ(1u, chain.lockCalls);
  EXPECT_EQ(1u, chain.claimCalls);
  AtomicAmount locked;
  ASSERT_TRUE(counterChainLockAmount(kCounterAmount, locked));
  EXPECT_EQ(locked, chain.locks.begin()->second.amount);

  const SwapParams aliceParams = record(alice, swapId).params();
  const SwapParams bobParams = record(bob, swapId).params();
  const uint64_t fee = swapProtocolFee(kSwapAmount);
  EXPECT_EQ(kSwapAmount / 50, fee);
  EXPECT_EQ(collected + fee, feesCollected()) << "the fee was not credited exactly once";

  const Transaction feeTx = transactionOf(feeTransactionOf(record(alice, swapId)));
  EXPECT_EQ(feeTransactionOf(record(alice, swapId)), feeTransactionOf(record(bob, swapId)));
  EXPECT_NEAR(static_cast<double>(aliceParams.noteEscrow.notes.back().spendDueHeight),
              static_cast<double>(bobParams.noteEscrow.notes.back().spendDueHeight), 2.0);
  EXPECT_TRUE(feeTx.outputs.empty());
  const Transaction funding = transactionOf(Common::podToHex(bobParams.escrowTxHash));
  const Transaction feeFunding = transactionOf(Common::podToHex(bobParams.noteEscrow.feeFundingTxHash));
  std::set<std::string> fundingImages;
  for (const auto& input : funding.inputs) fundingImages.insert(Common::podToHex(boost::get<KeyInput>(input).keyImage));
  for (const auto& input : feeFunding.inputs)
    EXPECT_EQ(0u, fundingImages.count(Common::podToHex(boost::get<KeyInput>(input).keyImage))) << "a shared input";
  EXPECT_NE(0, std::memcmp(&bobParams.escrowTxHash, &bobParams.noteEscrow.feeFundingTxHash, sizeof(Crypto::Hash)));

  uint64_t feeNotes = 0;
  std::set<std::string> ids;
  std::set<std::string> feeImages;
  uint64_t claimFees = 0;
  std::vector<Transaction> spends{funding, feeFunding, feeTx};
  for (const NoteEscrowNote& entry : aliceParams.noteEscrow.notes) {
    if (entry.fee) {
      feeNotes += entry.note.terms.amount;
      feeImages.insert(Common::podToHex(entry.note.keyImage));
      continue;
    }
    ids.insert(entry.spendTxId);
    const Transaction claim = transactionOf(entry.spendTxId);
    ASSERT_EQ(1u, claim.inputs.size()) << "a claim spends more than one note";
    EXPECT_EQ(0, std::memcmp(&boost::get<KeyInput>(claim.inputs.front()).keyImage, &entry.note.keyImage,
                             sizeof(Crypto::KeyImage)));
    claimFees += networkFeeOf(claim);
    spends.push_back(claim);
  }
  EXPECT_EQ(4u, ids.size());
  ASSERT_EQ(feeImages.size(), feeTx.inputs.size());
  for (const auto& input : feeTx.inputs)
    EXPECT_EQ(1u, feeImages.count(Common::podToHex(boost::get<KeyInput>(input).keyImage)));
  EXPECT_EQ(feeNotes - fee, networkFeeOf(feeTx));
  EXPECT_GE(networkFeeOf(feeTx), currency.minimumFee());
  EXPECT_LT(networkFeeOf(feeTx), currency.minimumFee() + 1000);
  for (const Transaction& spend : spends) {
    for (const auto& input : spend.inputs) {
      ASSERT_TRUE(input.type() == typeid(KeyInput));
      EXPECT_GE(boost::get<KeyInput>(input).outputIndexes.size(), kRingMinimum);
    }
  }
  const uint64_t bobCost = kSwapAmount + feeNotes + networkFeeOf(funding) + networkFeeOf(feeFunding);
  EXPECT_TRUE(waitFor([&] { return balance(*bob.wallet) == bobBefore - bobCost; }))
      << bobBefore - balance(*bob.wallet) << " spent, expected " << bobCost;
  EXPECT_TRUE(waitFor([&] { return balance(*alice.wallet) == aliceBefore + kSwapAmount - claimFees; }))
      << balance(*alice.wallet) - aliceBefore << " received";
}

TEST_F(SwapNoteScenario, FundingAndClaimAreShapedLikeAnOrdinaryPayment) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "4444444444444444444444444444444444444444444444444444444444444444";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT; }, 120))
      << describe(swapId);
  Crypto::SecretKey secret;
  std::vector<WalletLegacyTransfer> transfers{{alice.wallet->wallet.getAddress(), static_cast<int64_t>(kSwapAmount)}};
  const TransactionId id = bob.wallet->wallet.sendTransaction(
      secret, transfers, currency.minimumFee(BLOCK_MAJOR_VERSION_11, 32), "", kRingMinimum);
  ASSERT_TRUE(waitFor([&] {
    WalletLegacyTransaction tx;
    return bob.wallet->wallet.getTransaction(id, tx) && tx.state != WalletLegacyTransactionState::Sending;
  }));
  WalletLegacyTransaction sent;
  ASSERT_TRUE(bob.wallet->wallet.getTransaction(id, sent));
  mine(2);
  const Transaction payment = transactionOf(Common::podToHex(sent.hash));
  {
    SCOPED_TRACE("funding");
    expectShapedLike(payment, transactionOf(Common::podToHex(record(bob, swapId).params().escrowTxHash)));
  }
  for (const std::string& id : spendIds(alice, swapId)) {
    SCOPED_TRACE("claim");
    expectShapedLike(payment, transactionOf(id));
  }
}

TEST_F(SwapNoteScenario, APaymentWhoseAnswerWasLostIsFoundAndNeverSentAgain) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "5555555555555555555555555555555555555555555555555555555555555555";
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);

  tick(alice, swapId);
  tick(bob, swapId);
  ASSERT_FALSE(record(bob, swapId).params().noteEscrow.notes.empty());
  ASSERT_TRUE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{});
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = height() - 1; });
  for (int i = 0; i < 8; ++i) turn(swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{});
  EXPECT_EQ(before, balance(*bob.wallet));
  age(bob, swapId);
  ASSERT_TRUE(bob.daemon->clearPaymentIntent(swapId));

  ASSERT_TRUE(runUntil(swapId, [&] { return !(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}); }))
      << describe(swapId);
  const Crypto::Hash funding = record(bob, swapId).params().escrowTxHash;
  const Crypto::Hash feeFunding = record(bob, swapId).params().noteEscrow.feeFundingTxHash;
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId));
  const size_t sent = bob.wallet->wallet.getTransactionCount();
  edit(bob, swapId, [](SwapParams& params) {
    params.escrowTxHash = Crypto::Hash{};
    params.noteEscrow.feeFundingTxHash = Crypto::Hash{};
  });
  restart(bob);
  tick(bob, swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == funding);
  EXPECT_TRUE(record(bob, swapId).params().noteEscrow.feeFundingTxHash == feeFunding);
  EXPECT_EQ(sent, bob.wallet->wallet.getTransactionCount());

  edit(alice, swapId, [](SwapParams& params) { params.noteEscrow.ctrLockIntended = true; });
  for (int i = 0; i < 20; ++i) turn(swapId);
  EXPECT_EQ(0u, chain.lockCalls);
  ASSERT_TRUE(alice.daemon->clearPaymentIntent(swapId));

  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
  EXPECT_EQ(1u, chain.lockCalls);
  EXPECT_EQ(1u, chain.claimCalls);
  EXPECT_LE(before - balance(*bob.wallet), kSwapAmount + swapProtocolFee(kSwapAmount) + 1000 +
                                               4 * currency.minimumFee(BLOCK_MAJOR_VERSION_11, 2 * MAX_SWAP_NOTES));
}

TEST_F(SwapNoteScenario, AFundingThatWasSentCannotBeClearedAndPaidTwice) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return !(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}); }))
      << describe(swapId);
  const Crypto::Hash funding = record(bob, swapId).params().escrowTxHash;
  const Crypto::Hash feeFunding = record(bob, swapId).params().noteEscrow.feeFundingTxHash;
  const size_t sent = bob.wallet->wallet.getTransactionCount();

  edit(bob, swapId, [](SwapParams& params) { params.escrowTxHash = Crypto::Hash{}; });
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "cleared although the escrow funding was sent";
  edit(bob, swapId, [](SwapParams& params) { params.noteEscrow.feeFundingTxHash = Crypto::Hash{}; });
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "cleared although the fee funding was sent";
  EXPECT_NE(0u, record(bob, swapId).params().noteEscrow.fundingIntentHeight);
  EXPECT_NE(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight);

  for (int i = 0; i < 4; ++i) turn(swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == funding);
  EXPECT_TRUE(record(bob, swapId).params().noteEscrow.feeFundingTxHash == feeFunding);
  EXPECT_EQ(sent, bob.wallet->wallet.getTransactionCount());
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
}

TEST_F(SwapNoteScenario, TheWalletNamesItsSendsThatPayTheNotes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  // No block is mined, so the funding stays in the pool and unconfirmed.
  for (int i = 0; i < 20 && record(bob, swapId).params().escrowTxHash == Crypto::Hash{}; ++i) {
    tick(alice, swapId);
    tick(bob, swapId);
  }
  ASSERT_FALSE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}) << describe(swapId);
  const std::vector<std::string> funding{Common::podToHex(record(bob, swapId).params().escrowTxHash)};
  const std::vector<std::string> keys = escrowKeys(swapId);
  const auto named = [&](const std::vector<std::string>& of) {
    std::vector<std::string> hashes{"no answer"};
    EXPECT_TRUE(SwapDaemonTestAccess::rpc(*bob.daemon).walletSendsPaying(of, hashes));
    return hashes;
  };
  EXPECT_EQ(funding, named(keys));
  EXPECT_EQ(std::vector<std::string>(), named({Common::podToHex(bob.makerPublic)}));
}

TEST_F(SwapNoteScenario, AConfirmedFundingIsStillNamedByTheWallet) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return !(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}); }))
      << describe(swapId);
  const Crypto::Hash funding = record(bob, swapId).params().escrowTxHash;
  mine(3);
  ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.pendingBalance() == 0; }));
  std::vector<std::string> hashes;
  ASSERT_TRUE(SwapDaemonTestAccess::rpc(*bob.daemon).walletSendsPaying(escrowKeys(swapId), hashes));
  EXPECT_EQ(std::vector<std::string>{Common::podToHex(funding)}, hashes);
}

TEST_F(SwapNoteScenario, AFundingIsClearedOnlyWhenTheWalletSaysItHoldsNone) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  tick(alice, swapId);
  tick(bob, swapId);
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = height() - 1; });
  mine(kClearAfterBlocks);

  std::mutex replyMutex;
  std::string reply = R"({"jsonrpc":"2.0","id":"0","error":{"code":-1,"message":"busy"}})";
  WalletProxy proxy(bob.walletPort, [&](const std::string& body, httplib::Response& response) {
    std::lock_guard<std::mutex> lock(replyMutex);
    if (reply.empty() || body.find("\"swap_note_sends\"") == std::string::npos) return false;
    response.set_content(reply, "application/json");
    return true;
  });
  bob.daemon->setWalletRpc("127.0.0.1", proxy.port(), kRpcUser, kRpcPassword);
  const auto answer = [&](const std::string& next) {
    std::lock_guard<std::mutex> lock(replyMutex);
    reply = next;
  };

  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "cleared without the wallet's answer";
  answer(R"({"jsonrpc":"2.0","id":"0","result":{"status":"OK","tx_hashes":[")" + std::string(64, 'a') + R"("]}})");
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "cleared although the wallet holds a payment";
  EXPECT_NE(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight);
  answer("");
  EXPECT_TRUE(bob.daemon->clearPaymentIntent(swapId));
}

TEST_F(SwapNoteScenario, AFundingThatPaidOnlySomeOfTheNotesCountsAsSent) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  tick(alice, swapId);
  tick(bob, swapId);
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.fundingIntentHeight = height() - 1; });
  mine(kClearAfterBlocks);
  std::vector<std::pair<std::string, uint64_t>> one;
  for (const auto& entry : record(bob, swapId).params().noteEscrow.notes) {
    if (!entry.fee && one.empty()) one.emplace_back(Common::podToHex(entry.note.key), entry.note.terms.amount);
  }
  ASSERT_EQ(1u, one.size());
  TransferResult sent;
  ASSERT_EQ(PaymentResult::SENT,
            SwapDaemonTestAccess::rpc(*bob.daemon).fundSwapNotes(one, kRingMinimum, sent, 0));

  // Only the node's answer is left to stop the clear.
  WalletProxy proxy(bob.walletPort, [](const std::string& body, httplib::Response& response) {
    if (body.find("\"swap_note_sends\"") == std::string::npos) return false;
    response.set_content(R"({"jsonrpc":"2.0","id":"0","result":{"status":"OK"}})", "application/json");
    return true;
  });
  bob.daemon->setWalletRpc("127.0.0.1", proxy.port(), kRpcUser, kRpcPassword);
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId));
  EXPECT_NE(0u, record(bob, swapId).params().noteEscrow.fundingIntentHeight);
}

// The wallet gets the request only after the daemon stopped waiting for it.
TEST_F(SwapNoteScenario, AFundingTheWalletHasNotYetReceivedIsNotClearedAndPaidTwice) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  std::atomic<int> fundings{0};
  std::atomic<bool> open{false};
  WalletProxy proxy(bob.walletPort, [&](const std::string& body, httplib::Response&) {
    if (body.find("\"fund_swap_notes\"") != std::string::npos && ++fundings == 2) {
      while (!open) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  });
  const std::shared_ptr<void> release(nullptr, [&](void*) { open = true; });
  bob.daemon->setWalletRpc("127.0.0.1", proxy.port(), kRpcUser, kRpcPassword);
  ASSERT_TRUE(runUntil(swapId, [&] { return fundings == 2; })) << describe(swapId);

  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId));
  open = true;
  for (int i = 0; i < 6; ++i) turn(swapId);
  mine(3);
  EXPECT_EQ(1u, escrowPayments(swapId));
}

TEST_F(SwapNoteScenario, AFundingReorganisedBelowItsRequestHeightIsStillFound) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  mine(6);
  ASSERT_TRUE(runUntil(swapId, [&] { return !(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}); }))
      << describe(swapId);
  const Crypto::Hash funding = record(bob, swapId).params().escrowTxHash;
  const uint32_t intent = record(bob, swapId).params().noteEscrow.fundingIntentHeight;
  Crypto::Hash blockId;
  uint32_t minedAt = 0;
  for (int i = 0; i < 5 && !core_().getBlockContainingTx(funding, blockId, minedAt); ++i) mine(1);
  edit(bob, swapId, [](SwapParams& params) { params.escrowTxHash = Crypto::Hash{}; });
  ASSERT_TRUE(core_().rollback_chain_to(intent - 4));
  mine(12);
  ASSERT_TRUE(core_().getBlockContainingTx(funding, blockId, minedAt));
  ASSERT_LT(minedAt, intent);
  mine(kClearAfterBlocks);

  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId));
  tick(bob, swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == funding);
  EXPECT_EQ(1u, escrowPayments(swapId));
}

TEST_F(SwapNoteScenario, AFundingIsNotClearedWhileTheNodeIsBehindTheNetwork) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  tick(alice, swapId);
  tick(bob, swapId);
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = height() - 1; });
  mine(kClearAfterBlocks - 1);
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "a transaction in some pool can still be mined";
  mine(1);
  const uint32_t deepEnough = record(bob, swapId).params().noteEscrow.feeFundingIntentHeight;

  networkHeight = height() + 5;
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "the network is ahead of the node";
  networkHeight = 0;
  networkPeers = 0;
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "the node has no peer to be behind of";
  networkPeers = 1;
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = height() + 20; });
  EXPECT_FALSE(bob.daemon->clearPaymentIntent(swapId)) << "the node has not reached the height of the request";
  EXPECT_NE(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight);

  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = deepEnough; });
  EXPECT_TRUE(bob.daemon->clearPaymentIntent(swapId));
  EXPECT_EQ(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight);
}

TEST_F(SwapNoteScenario, AReorganisedFundingIsSignedAgainBeforeAnythingIsLocked) {
  restartEveryTurn = true;
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "9999999999999999999999999999999999999999999999999999999999999999";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_PRESIGS_READY; }))
      << describe(swapId);
  const std::string firstBlock = record(alice, swapId).params().noteEscrow.fundingBlockHash;
  const Crypto::Hash funding = record(bob, swapId).params().escrowTxHash;
  Crypto::Hash blockId;
  uint32_t fundedAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(funding, blockId, fundedAt));
  ASSERT_EQ(0u, chain.lockCalls);
  ASSERT_TRUE(core_().rollback_chain_to(fundedAt - 1));
  mine(1);

  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 150)) << describe(swapId);
  EXPECT_NE(firstBlock, record(alice, swapId).params().noteEscrow.fundingBlockHash);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == funding);
  EXPECT_EQ(1u, chain.lockCalls);
}

TEST_F(SwapNoteScenario, NothingIsFundedOrLockedUntilEveryConditionHolds) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "abababababababababababababababababababababababababababababababab";
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  tick(alice, swapId);
  for (int i = 0; i < 4; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}) << "funded without the claimer's images";
  EXPECT_EQ(before, balance(*bob.wallet));

  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_PRESIGS_READY; }))
      << describe(swapId);
  const auto lockRefusal = [&](const std::function<void(SwapParams&)>& change) {
    SwapStateMachine machine = record(alice, swapId);
    change(machine.params());
    return SwapDaemonTestAccess::lockRefusal(*alice.daemon, machine);
  };
  const auto unchanged = [](SwapParams&) {};
  EXPECT_EQ("the funding is not confirmed deeply enough", lockRefusal(unchanged));
  for (int i = 0; i < 60 && !lockRefusal(unchanged).empty(); ++i) {
    tick(bob, swapId);
    mine(1);
  }
  ASSERT_EQ("", lockRefusal(unchanged));
  EXPECT_EQ("the claim rings were drawn too recently",
            lockRefusal([&](SwapParams& p) { p.noteEscrow.claimRingHeight = height() - 6; }));
  EXPECT_EQ("", lockRefusal([&](SwapParams& p) { p.noteEscrow.claimRingHeight = height() - 7; }));
  EXPECT_EQ("this swap was given up", lockRefusal([](SwapParams& p) { p.noteEscrow.abandoned = true; }));
  // Testnet's next upgrade is at 1000; a claim must be minable before it.
  const uint32_t lastRefund = parameters::TESTNET_UPGRADE_HEIGHT_V12 - MIN_CLAIM_RUNWAY_HEIGHT_TICKS;
  EXPECT_EQ("a network upgrade at height 1000 comes before this swap could end",
            lockRefusal([&](SwapParams& p) { p.noteEscrow.refundHeight = lastRefund; }));
  EXPECT_NE("a network upgrade at height 1000 comes before this swap could end",
            lockRefusal([&](SwapParams& p) { p.noteEscrow.refundHeight = lastRefund - 1; }));
  EXPECT_EQ("a ring member is no longer on the chain", lockRefusal([](SwapParams& p) {
    SwapNoteRingMembers& ring = p.noteEscrow.notes[0].ring;
    ring.keys[ring.realIndex == 0 ? 1 : 0] = p.ourSwapPubKey;
  }));
  EXPECT_EQ("the presignatures are not complete",
            lockRefusal([](SwapParams& p) { p.noteEscrow.notes[0].peerResponseReceived = false; }));
  EXPECT_EQ("the presignatures are not complete",
            lockRefusal([](SwapParams& p) { p.noteEscrow.notes.back().peerResponseReceived = false; }));
  EXPECT_EQ("not enough time is left for a lock",
            lockRefusal([](SwapParams& p) { p.ctrDeadline = kCounterHeight + 1000000; }));
  EXPECT_EQ("the counterparty lock would run for more than 12 hours",
            lockRefusal([](SwapParams& p) { p.ctrDeadline = kCounterHeight + 43201; }));
  EXPECT_EQ("", lockRefusal([](SwapParams& p) { p.ctrDeadline = kCounterHeight + 43200; }));
  EXPECT_EQ("the counterparty deadline leaves too little time to claim",
            lockRefusal([](SwapParams& p) { p.ctrDeadline = kCounterHeight + 14399; }));
  EXPECT_EQ("", lockRefusal([](SwapParams& p) { p.ctrDeadline = kCounterHeight + 14400; }));
  EXPECT_EQ("not enough time is left for a lock", lockRefusal([&](SwapParams& p) {
              p.noteEscrow.refundHeight = height() + 60;
              p.xfgTimeoutHeight = p.noteEscrow.refundHeight;
            }));
  EXPECT_EQ(0u, chain.lockCalls);

  edit(alice, swapId, [](SwapParams& p) { p.crossCurveProofVerified = false; });
  for (int i = 0; i < 3; ++i) tick(alice, swapId);
  EXPECT_FALSE(record(alice, swapId).params().noteEscrow.ctrLockIntended);
  EXPECT_EQ(0u, chain.lockCalls);
  edit(alice, swapId, [](SwapParams& p) { p.crossCurveProofVerified = true; });
  tick(alice, swapId);
  EXPECT_EQ(1u, chain.lockCalls);
  EXPECT_EQ(SwapState::ADAPTOR_CTR_LOCKED, state(alice, swapId));
}

TEST_F(SwapNoteScenario, TheFunderStillClaimsOneBlockBeforeTheMargin) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'd');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }))
      << describe(swapId);
  ASSERT_EQ(0u, chain.claimCalls);
  mine(record(bob, swapId).params().xfgTimeoutHeight - NOTE_LOCK_MARGIN_BLOCKS - 1 - height());
  for (int i = 0; i < 6 && chain.claimCalls == 0; ++i) tick(bob, swapId);
  EXPECT_EQ(1u, chain.claimCalls) << describe(swapId);
}

TEST_F(SwapNoteScenario, ASellerWhoNamesNoTimeoutsMakesAnOfferTheBuyerCanTake) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  for (Party* party : {&alice, &bob}) SwapDaemonTestAccess::usePrices(*party->daemon, primary, secondary);
  SwapParams offer;
  offer.pair = SwapPair::ETH;
  offer.role = SwapRole::BOB;
  offer.xfgAmount = kSwapAmount;
  offer.ctrAmount = kCounterAmount;
  offer.ctrAddress = "0x0000000000000000000000000000000000000001";
  Crypto::generate_keys(offer.ourSwapPubKey, offer.ourSwapSecKey);
  ASSERT_TRUE(bob.daemon->initiate(offer));
  EXPECT_EQ(height() + 210, offer.xfgTimeoutHeight);
  EXPECT_EQ(kCounterHeight + 36000, offer.ctrDeadline);

  SwapParams joined;
  joined.swapId = offer.swapId;
  joined.pair = SwapPair::ETH;
  joined.role = SwapRole::ALICE;
  joined.xfgAmount = kSwapAmount;
  joined.ctrAmount = kCounterAmount;
  joined.ctrAddress = "0x0000000000000000000000000000000000000001";
  joined.xfgTimeoutHeight = offer.xfgTimeoutHeight;
  joined.ctrDeadline = offer.ctrDeadline;
  Crypto::generate_keys(joined.ourSwapPubKey, joined.ourSwapSecKey);
  joined.peerSwapPubKey = offer.ourSwapPubKey;
  joined.expectedPeerSwapPubKey = offer.ourSwapPubKey;
  EXPECT_TRUE(alice.daemon->initiate(joined));
}

// What a claim whose answer was lost leaves in the record.
static void claimWasSent(SwapParams& params) {
  params.ctrClaimAttempted = true;
  params.ctrClaimSlot = "slot";
}
static void claimWasNotSent(SwapParams& params) {
  params.ctrClaimAttempted = false;
  params.ctrClaimSlot.clear();
}

TEST_F(SwapNoteScenario, TheFunderNeitherClaimsTooLateNorRefundsAfterClaiming) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }))
      << describe(swapId);
  const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
  edit(bob, swapId, claimWasSent);
  ASSERT_LT(height(), refundHeight - NOTE_LOCK_MARGIN_BLOCKS);
  mine(refundHeight - NOTE_LOCK_MARGIN_BLOCKS - height());
  EXPECT_FALSE(bob.daemon->refund(swapId)) << "a refund after the counterparty leg was claimed";
  edit(bob, swapId, claimWasNotSent);
  for (int i = 0; i < 6; ++i) tick(bob, swapId);
  EXPECT_EQ(0u, chain.claimCalls) << "claimed with no time left for the claimer";

  mine(NOTE_LOCK_MARGIN_BLOCKS);
  edit(bob, swapId, claimWasSent);
  EXPECT_FALSE(bob.daemon->refund(swapId));
  EXPECT_TRUE(record(bob, swapId).params().escrowRefundTxHex.empty());
  edit(bob, swapId, claimWasNotSent);
  for (int i = 0; i < 30 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  EXPECT_EQ(0u, chain.claimCalls);
}

// A claim that was tried may already have published t, so the XFG height margin
// no longer holds it back.
TEST_F(SwapNoteScenario, ANotedClaimIsSentAgainAsPublicWithNoTimeLeftForTheClaimer) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'd');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }))
      << describe(swapId);
  const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
  mine(refundHeight - NOTE_LOCK_MARGIN_BLOCKS - height());
  edit(bob, swapId, claimWasSent);
  tick(bob, swapId);
  EXPECT_EQ(1u, chain.claimCalls);
  EXPECT_EQ(1u, chain.publicClaimCalls);
}

TEST_F(SwapNoteScenario, ASwapWhoseCounterpartyLockWouldRunTooLongIsNeverFunded) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'e');
  createSwap(swapId, kSwapAmount, height() + 400);
  for (Party* party : {&alice, &bob}) {
    edit(*party, swapId, [](SwapParams& p) { p.ctrDeadline = kCounterHeight + 43201; });
  }
  const uint64_t before = balance(*bob.wallet);
  for (int i = 0; i < 10; ++i) turn(swapId);
  EXPECT_FALSE(record(bob, swapId).params().noteEscrow.notes.empty());
  EXPECT_EQ(0u, record(bob, swapId).params().noteEscrow.fundingIntentHeight);
  EXPECT_EQ(before, balance(*bob.wallet));
}

TEST(NoteTimelock, DefaultWindowsForTheMainPairsLeaveRoomToSpare) {
  const uint64_t refundBlocks = NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS;
  for (SwapPair pair : {SwapPair::BTC, SwapPair::LTC, SwapPair::ETH}) {
    const uint64_t ctrBlocks = NOTE_DEFAULT_COUNTER_LOCK_MS / maxMsPerTick(pair);
    uint64_t minimum = 0;
    ASSERT_TRUE(minimumCounterpartyWindowTicks(pair, 6, minimum));
    EXPECT_GE(ctrBlocks, minimum + minimum / 2) << swapPairToString(pair);
    EXPECT_EQ("", notePairRefusal(pair, 6));
    EXPECT_EQ("", noteTimelockRefusal(pair, 6, 1000, 1000 + refundBlocks - 1, 5000, 5000 + ctrBlocks, 14));
    EXPECT_LT(ctrBlocks * maxMsPerTick(pair), NOTE_MAX_COUNTER_LOCK_MS);
  }
}

TEST(NoteTimelock, BothBoundsHoldAtTheirExactEdges) {
  EXPECT_EQ("", noteTimelockRefusal(SwapPair::BTC, 6, 1000, 1000 + 173, 5000, 5000 + 42));
  EXPECT_EQ("not enough time is left for a lock",
            noteTimelockRefusal(SwapPair::BTC, 6, 1000, 1000 + 172, 5000, 5000 + 42));
  EXPECT_EQ("the counterparty deadline leaves too little time to claim",
            noteTimelockRefusal(SwapPair::BTC, 6, 1000, 3000, 5000, 5000 + 41));
  EXPECT_EQ("", noteTimelockRefusal(SwapPair::BTC, 6, 1000, 3000, 5000, 5000 + 72));
  EXPECT_EQ("the counterparty lock would run for more than 12 hours",
            noteTimelockRefusal(SwapPair::BTC, 6, 1000, 3000, 5000, 5000 + 73));
}

TEST(NoteTimelock, WhatPassesAheadOfTimeStillPassesWhenTheTimeHasGone) {
  for (SwapPair pair : {SwapPair::BTC, SwapPair::LTC, SwapPair::ETH, SwapPair::ZKSYNC, SwapPair::ROOTSTOCK}) {
    const uint64_t longest = NOTE_MAX_COUNTER_LOCK_MS / maxMsPerTick(pair);
    for (uint64_t counter = 1; counter <= longest; counter += 1 + longest / 97) {
      for (uint64_t refund = 61; refund <= 200; ++refund) {
        if (!noteTimelockRefusal(pair, 6, 1000, 1000 + refund, 1000000, 1000000 + counter, 14).empty()) continue;
        for (uint32_t passed = 0; passed <= 14; ++passed) {
          for (uint64_t tickMs : {minMsPerTick(pair), maxMsPerTick(pair)}) {
            const uint64_t gone = passed * 480000ULL / tickMs;
            ASSERT_EQ("", noteTimelockRefusal(pair, 6, 1000 + passed, 1000 + refund, 1000000 + gone,
                                              1000000 + counter, 14 - passed))
                << swapPairToString(pair) << " counter " << counter << " refund " << refund << " passed " << passed;
          }
        }
      }
    }
  }
}

TEST(NoteTimelock, LongWindowsWithLittleToSpareAreRefused) {
  EXPECT_NE("", noteTimelockRefusal(SwapPair::BTC, 6, 1000, 1000 + 210, 5000, 5000 + 144)) << "XFG 28 h against BTC 24 h";
  EXPECT_NE("", noteTimelockRefusal(SwapPair::BTC, 6, 1000, 1000 + 1290, 5000, 5000 + 1008)) << "a week plus 4 h";
}

TEST(NoteTimelock, NoOpenablePairNeedsMoreThanTwelveHours) {
  std::set<std::string> refused;
  for (int id = 0; id <= 41; ++id) {
    const auto* descriptor = swapPairDescriptor(static_cast<SwapPair>(id));
    if (!descriptor || (descriptor->support != SwapPairSupport::ACTIVE &&
                        descriptor->support != SwapPairSupport::ADAPTER &&
                        descriptor->support != SwapPairSupport::GATED))
      continue;
    if (!notePairRefusal(static_cast<SwapPair>(id), 6).empty()) refused.insert(descriptor->key);
  }
  EXPECT_EQ(std::set<std::string>{}, refused);
}

class EarlyRefund : public SwapNoteScenario {
protected:
  bool untilFundingIsInThePool(const std::string& swapId) {
    for (int i = 0; i < 40; ++i) {
      tick(alice, swapId);
      tick(bob, swapId);
      if (!(record(bob, swapId).params().escrowTxHash == Crypto::Hash{})) return true;
      mine(1);
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return false;
  }

  void expectNoRefundWasStarted(const std::string& swapId) {
    const SwapParams params = record(bob, swapId).params();
    EXPECT_TRUE(params.noteEscrow.fundingBlockHash.empty());
    EXPECT_TRUE(params.escrowRefundTxHex.empty());
    for (const NoteEscrowNote& entry : params.noteEscrow.notes) {
      EXPECT_FALSE(entry.refundRound.ringAgreed);
      EXPECT_FALSE(entry.refundRound.signer.prepared);
    }
  }
};

TEST_F(EarlyRefund, AskedBeforeTheFundingIsInABlockWithTheBuyerAwayItRunsAtTheRefundHeight) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'c');
  const uint32_t refundHeight = height() + 200;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilFundingIsInThePool(swapId));
  SwapDaemonTestAccess::silence(*alice.daemon);
  ASSERT_TRUE(bob.daemon->refund(swapId));
  tick(bob, swapId);
  expectNoRefundWasStarted(swapId);
  edit(bob, swapId, [&](SwapParams& p) { p.noteEscrow.refundHeight = height(); });
  EXPECT_TRUE(bob.daemon->refund(swapId));
  expectNoRefundWasStarted(swapId);
  edit(bob, swapId, [&](SwapParams& p) { p.noteEscrow.refundHeight = refundHeight; });
  while (height() < refundHeight && !HasFatalFailure()) {
    mine(5);
    tick(bob, swapId);
  }
  for (int i = 0; i < 30 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(EarlyRefund, AskedBeforeTheFundingIsInABlockWithBothOnlineItWaitsAndThenRuns) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'd');
  const uint32_t refundHeight = height() + 200;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilFundingIsInThePool(swapId));
  ASSERT_TRUE(bob.daemon->refund(swapId));
  tick(bob, swapId);
  expectNoRefundWasStarted(swapId);
  while (height() < refundHeight + 25 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED && !HasFatalFailure())
    turn(swapId);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  EXPECT_LT(height(), refundHeight) << "the refund the buyer could co-sign waited for the refund height";
  EXPECT_EQ(0u, chain.lockCalls);
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(EarlyRefund, ABuyerWhoGivesUpBeforeTheFundingIsInABlockStillSignsTheSellersRefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'f');
  const uint32_t refundHeight = height() + 200;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilFundingIsInThePool(swapId));
  ASSERT_TRUE(alice.daemon->refund(swapId));
  ASSERT_TRUE(bob.daemon->refund(swapId));
  while (height() < refundHeight + 25 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED && !HasFatalFailure())
    turn(swapId);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  EXPECT_LT(height(), refundHeight) << "the refund the buyer could co-sign waited for the refund height";
  EXPECT_EQ(0u, chain.lockCalls);
  expectFunderPaidOnlyNetworkFees(before);
}

class SavedRefund : public SwapNoteScenario {
protected:
  bool untilTheCooperativeRefundIsSignedAndUnsent(const std::string& swapId) {
    if (!runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_ESCROW_FUNDED; })) return false;
    if (!bob.daemon->refund(swapId)) return false;
    for (int i = 0; i < 60; ++i) {
      SwapStateMachine machine = record(bob, swapId);
      if (SwapDaemonTestAccess::cooperativeRefundFor(*bob.daemon, machine)) return true;
      tick(alice, swapId);
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return false;
  }

  static bool isTimeoutRefund(const Transaction& tx) {
    return !tx.inputs.empty() && tx.inputs.front().type() == typeid(TransactionInputSwapNoteRefund);
  }

  Transaction savedRefund(const std::string& swapId) {
    Transaction tx;
    BinaryArray blob = Common::fromHex(record(bob, swapId).params().escrowRefundTxHex);
    EXPECT_TRUE(fromBinaryArray(tx, blob));
    return tx;
  }

  void finishRefund(const std::string& swapId) {
    for (int i = 0; i < 30 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
      tick(bob, swapId);
      mine(1);
    }
    EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  }
};

TEST_F(SavedRefund, ADroppedRefundThatConfirmsLaterEndsTheSwap) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'd');
  createSwap(swapId, kSwapAmount, height() + 240);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilTheCooperativeRefundIsSignedAndUnsent(swapId));
  std::set<std::string> dropped;
  const SwapParams signed_ = record(bob, swapId).params();
  for (const NoteEscrowNote& entry : signed_.noteEscrow.notes) dropped.insert(entry.spendTxHex);
  const std::vector<std::string> droppedIds = spendIds(bob, swapId);
  Crypto::Hash blockId;
  uint32_t fundedAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(record(bob, swapId).params().escrowTxHash, blockId, fundedAt));
  ASSERT_TRUE(core_().rollback_chain_to(fundedAt - 1));
  mine(3);
  tick(bob, swapId);
  ASSERT_NE(droppedIds, spendIds(bob, swapId)) << "the saved refunds were kept";
  for (const std::string& tx : dropped) ASSERT_TRUE(SwapDaemonTestAccess::rpc(*bob.daemon).sendRawTransaction(tx));
  mine(1);
  for (int i = 0; i < 30 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(SavedRefund, AnUnsentCooperativeRefundGivesWayToTheTimeoutRefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '7');
  const uint32_t refundHeight = height() + 200;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilTheCooperativeRefundIsSignedAndUnsent(swapId));
  SwapDaemonTestAccess::silence(*alice.daemon);
  const std::vector<std::string> cooperative = spendHexes(bob, swapId);
  mine(refundHeight - height());
  tick(bob, swapId);
  EXPECT_TRUE(isTimeoutRefund(savedRefund(swapId))) << "the cooperative refund is still the saved one";
  finishRefund(swapId);
  for (const std::string& tx : cooperative)
    EXPECT_FALSE(SwapDaemonTestAccess::rpc(*bob.daemon).sendRawTransaction(tx)) << "two refunds were accepted";
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(SavedRefund, ACooperativeRefundThatConfirmsAfterAllEndsTheSwap) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '8');
  const uint32_t refundHeight = height() + 200;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilTheCooperativeRefundIsSignedAndUnsent(swapId));
  SwapDaemonTestAccess::silence(*alice.daemon);
  const std::vector<std::string> cooperative = spendHexes(bob, swapId);
  mine(refundHeight - height());
  for (const std::string& tx : cooperative) ASSERT_TRUE(SwapDaemonTestAccess::rpc(*bob.daemon).sendRawTransaction(tx));
  finishRefund(swapId);
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(SavedRefund, ACooperativeRefundWhoseNotesMovedIsBuiltAgain) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '9');
  const uint32_t refundHeight = height() + 200;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilTheCooperativeRefundIsSignedAndUnsent(swapId));
  Crypto::Hash blockId;
  uint32_t fundedAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(record(bob, swapId).params().escrowTxHash, blockId, fundedAt));
  const uint32_t indexBefore = record(bob, swapId).params().noteEscrow.notes[0].note.globalIndex;
  const std::vector<std::string> stale = spendHexes(bob, swapId);
  std::vector<uint64_t> amounts;
  ASSERT_TRUE(planSwapNotes(kSwapAmount, amounts));
  ASSERT_TRUE(core_().rollback_chain_to(fundedAt - 1));
  // The competing payment is mined first, so every note lands at a later index.
  std::vector<Transaction> fundings;
  for (const Crypto::Hash& hash : {record(bob, swapId).params().noteEscrow.feeFundingTxHash,
                                   record(bob, swapId).params().escrowTxHash}) {
    Transaction funding;
    size_t size = 0;
    uint64_t fee = 0;
    if ((core_().*memberOf(NodePool())).take_tx(hash, funding, size, fee)) fundings.push_back(funding);
  }
  ASSERT_FALSE(fundings.empty());
  std::vector<WalletLegacyTransfer> transfers;
  for (int copy = 0; copy < 4; ++copy)
    for (uint64_t amount : amounts) transfers.push_back({minerAddress, static_cast<int64_t>(amount)});
  WalletLegacyTransaction tx;
  Crypto::SecretKey secret;
  const TransactionId id = miner->wallet.sendTransaction(secret, transfers, currency.minimumFee() * 50, "", kRingMinimum);
  ASSERT_TRUE(waitFor([&] {
    return miner->wallet.getTransaction(id, tx) && tx.state != WalletLegacyTransactionState::Sending;
  }));
  mine(1);
  for (const Transaction& funding : fundings) submit(funding);
  mine(2);
  while (height() < refundHeight - 5 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED && !HasFatalFailure())
    turn(swapId);
  EXPECT_NE(indexBefore, record(bob, swapId).params().noteEscrow.notes[0].note.globalIndex);
  EXPECT_NE(stale, spendHexes(bob, swapId));
  EXPECT_TRUE(record(bob, swapId).params().escrowRefundTxHex.empty()) << "a timeout refund was needed";
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(SavedRefund, NotesLeftByAPartlyConfirmedCooperativeRefundGoBackAtTheTimeout) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'a');
  const uint32_t refundHeight = height() + 220;
  createSwap(swapId, kSwapAmount, refundHeight);
  const uint64_t before = balance(*bob.wallet);
  ASSERT_TRUE(untilTheCooperativeRefundIsSignedAndUnsent(swapId));
  SwapDaemonTestAccess::silence(*alice.daemon);
  const std::vector<std::string> cooperative = spendHexes(bob, swapId);
  ASSERT_EQ(4u, cooperative.size());
  mine(refundHeight - height());
  ASSERT_TRUE(SwapDaemonTestAccess::rpc(*bob.daemon).sendRawTransaction(cooperative[0]));
  mine(1);
  tick(bob, swapId);
  const Transaction rest = savedRefund(swapId);
  ASSERT_TRUE(isTimeoutRefund(rest));
  size_t feeNotes = 0;
  for (const NoteEscrowNote& entry : allNotesOf(bob, swapId)) feeNotes += entry.fee;
  EXPECT_EQ(3u + feeNotes, rest.inputs.size()) << "the timeout refund spends a note already refunded";
  finishRefund(swapId);
  expectFunderPaidOnlyNetworkFees(before);
}

class SellerAfterAClaimAttempt : public SwapNoteScenario {
protected:
  uint32_t refundHeight = 0;
  uint64_t bobBefore = 0;
  const std::string swapId = std::string(64, '6');

  void reachAClaimThatDoesNotConfirm() {
    startParties();
    ASSERT_FALSE(HasFatalFailure());
    refundHeight = height() + 220;
    createSwap(swapId, kSwapAmount, refundHeight);
    bobBefore = balance(*bob.wallet);
    chain.holdClaims = true;
    ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; })) << describe(swapId);
    for (int i = 0; i < 3; ++i) turn(swapId);
    ASSERT_EQ(SwapState::ADAPTOR_CTR_LOCKED, state(bob, swapId));
    ASSERT_TRUE(record(bob, swapId).params().ctrClaimAttempted);
    SwapDaemonTestAccess::silence(*alice.daemon);
  }

  void theLockGoesBack() {
    ChainAccess access(chain);
    for (auto& entry : chain.locks) entry.second.refunded = true;
  }

  void mineToTheRefundHeight() {
    ASSERT_LT(height(), refundHeight);
    mine(refundHeight - height() + 1);
  }

  void tickTheSeller(int times) {
    for (int i = 0; i < times && !record(bob, swapId).isTerminal(); ++i) {
      tick(bob, swapId);
      mine(1);
    }
  }

  void expectNoRefund() {
    EXPECT_TRUE(record(bob, swapId).params().escrowRefundTxHex.empty()) << describe(swapId);
    EXPECT_FALSE(bob.daemon->refund(swapId));
    EXPECT_TRUE(record(bob, swapId).params().escrowRefundTxHex.empty()) << describe(swapId);
  }
};

TEST_F(SellerAfterAClaimAttempt, TakesTheNotesBackByItselfOnceTheLockWentBackToTheBuyer) {
  reachAClaimThatDoesNotConfirm();
  ASSERT_FALSE(HasFatalFailure());
  theLockGoesBack();
  tickTheSeller(3);
  expectNoRefund();
  mineToTheRefundHeight();
  tickTheSeller(30);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  expectFunderPaidOnlyNetworkFees(bobBefore - swapProtocolFee(kSwapAmount));
}

TEST_F(SellerAfterAClaimAttempt, KeepsWaitingWhileTheChainCannotAnswerOrTheLockIsStillOpen) {
  reachAClaimThatDoesNotConfirm();
  ASSERT_FALSE(HasFatalFailure());
  mineToTheRefundHeight();
  tickTheSeller(4);
  expectNoRefund();
  theLockGoesBack();
  chain.unreadable = true;
  tickTheSeller(4);
  expectNoRefund();
  chain.unreadable = false;
  tickTheSeller(30);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
}

TEST_F(SellerAfterAClaimAttempt, LeavesTheNotesWhenTheClaimConfirmsLate) {
  reachAClaimThatDoesNotConfirm();
  ASSERT_FALSE(HasFatalFailure());
  mineToTheRefundHeight();
  tickTheSeller(3);
  {
    ChainAccess access(chain);
    for (auto& entry : chain.locks) entry.second.claimed = true;
  }
  tickTheSeller(4);
  EXPECT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(bob, swapId));
  expectNoRefund();
  theLockGoesBack();
  tickTheSeller(4);
  EXPECT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(bob, swapId));
  expectNoRefund();
  {
    ChainAccess access(chain);
    for (auto& entry : chain.locks) entry.second.claimed = false;
  }
  tickTheSeller(30);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << "the claim was reorganised away and the lock went back";
}

TEST_F(SellerAfterAClaimAttempt, ARefundAlreadySentEndsAsARefundEvenIfTheCounterpartyChainTurnsBack) {
  reachAClaimThatDoesNotConfirm();
  ASSERT_FALSE(HasFatalFailure());
  theLockGoesBack();
  mineToTheRefundHeight();
  tick(bob, swapId);
  ASSERT_FALSE(record(bob, swapId).params().escrowRefundTxHex.empty()) << describe(swapId);
  {
    ChainAccess access(chain);
    for (auto& entry : chain.locks) {
      entry.second.refunded = false;
      entry.second.claimed = true;
    }
  }
  for (int i = 0; i < 4; ++i) tick(bob, swapId);
  EXPECT_NE(SwapState::ADAPTOR_XFG_SPENT, state(bob, swapId)) << "our own refund was read as the buyer's claim";
  tickTheSeller(30);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
}

class SellerBeforeItsClaim : public SwapNoteScenario {
protected:
  const std::string swapId = std::string(64, 'b');
  uint32_t refundHeight = 0;

  void reachTheVerifiedLock() {
    startParties();
    ASSERT_FALSE(HasFatalFailure());
    refundHeight = height() + 220;
    createSwap(swapId, kSwapAmount, refundHeight);
    ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }))
        << describe(swapId);
    ASSERT_EQ(0u, chain.claimCalls);
  }

  void expectNoClaimAndBothRefund() {
    for (int i = 0; i < 6; ++i) turn(swapId);
    EXPECT_EQ(0u, chain.claimCalls);
    EXPECT_FALSE(record(bob, swapId).params().ctrClaimAttempted);
    chain.height = record(alice, swapId).params().ctrDeadline + 1;
    while (height() < refundHeight && !HasFatalFailure()) mine(5);
    for (int i = 0; i < 40 && !(record(bob, swapId).isTerminal() && record(alice, swapId).isTerminal()); ++i) {
      alice.daemon->checkTimeouts();
      turn(swapId);
    }
    EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
    EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(alice, swapId)) << describe(swapId);
    EXPECT_EQ(0u, chain.claimCalls);
  }
};

TEST_F(SellerBeforeItsClaim, DoesNotClaimOnceTheFundingMoved) {
  reachTheVerifiedLock();
  ASSERT_FALSE(HasFatalFailure());
  Crypto::Hash blockId;
  uint32_t fundedAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(record(bob, swapId).params().escrowTxHash, blockId, fundedAt));
  std::vector<uint64_t> amounts;
  ASSERT_TRUE(planSwapNotes(kSwapAmount, amounts));
  ASSERT_TRUE(core_().rollback_chain_to(fundedAt - 1));
  std::vector<WalletLegacyTransfer> transfers;
  for (int copy = 0; copy < 4; ++copy)
    for (uint64_t amount : amounts) transfers.push_back({minerAddress, static_cast<int64_t>(amount)});
  WalletLegacyTransaction tx;
  Crypto::SecretKey secret;
  const TransactionId id = miner->wallet.sendTransaction(secret, transfers, currency.minimumFee() * 50, "", kRingMinimum);
  ASSERT_TRUE(waitFor([&] {
    return miner->wallet.getTransaction(id, tx) && tx.state != WalletLegacyTransactionState::Sending;
  }));
  mine(3);
  expectNoClaimAndBothRefund();
}

TEST_F(SellerBeforeItsClaim, DoesNotClaimOnceARingMemberIsNotTheOneSigned) {
  reachTheVerifiedLock();
  ASSERT_FALSE(HasFatalFailure());
  edit(bob, swapId, [](SwapParams& p) {
    SwapNoteRingMembers& ring = p.noteEscrow.notes[0].ring;
    ring.keys[ring.realIndex == 0 ? 1 : 0] = p.ourSwapPubKey;
  });
  expectNoClaimAndBothRefund();
}

TEST_F(SellerBeforeItsClaim, DoesNotClaimWhenTheFundingSitsInAnotherBlockThanTheOneSigned) {
  reachTheVerifiedLock();
  ASSERT_FALSE(HasFatalFailure());
  edit(bob, swapId, [](SwapParams& p) { p.noteEscrow.fundingBlockHash = std::string(64, '1'); });
  expectNoClaimAndBothRefund();
}

class BuyerCounterpartyRefund : public SwapNoteScenario {
protected:
  const std::string swapId = std::string(64, 'a');
  const uint64_t retrySeconds = 7200;

  void lockAndLetItExpire() {
    startParties();
    ASSERT_FALSE(HasFatalFailure());
    createSwap(swapId);
    ASSERT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == 1; })) << describe(swapId);
    SwapDaemonTestAccess::silence(*bob.daemon);
    chain.height = record(alice, swapId).params().ctrDeadline;
  }

  void check() { alice.daemon->checkTimeouts(); }
};

TEST_F(BuyerCounterpartyRefund, IsTriedAgainOnTheNextPassThatCanReadTheChainAfterALostAnswer) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundsToFail = 2;
  check();
  chain.unreadable = true;
  check();
  EXPECT_EQ(1u, chain.refundCalls) << "sent again without knowing whether the lock is still open";
  chain.unreadable = false;
  restart(alice);
  check();
  EXPECT_EQ(2u, chain.refundCalls);
  check();
  EXPECT_EQ(3u, chain.refundCalls);
  EXPECT_EQ((std::vector<std::string>{"", "slot 1", "slot 2"}), chain.refundSlotsGiven)
      << "a retry is not told what the last attempt sent";
  check();
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(alice, swapId));
}

TEST_F(BuyerCounterpartyRefund, HasItsSlotStoredBeforeItIsSent) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  std::string stored;
  chain.afterSlotSaved = [&] { stored = record(alice, swapId).params().ctrRefundSlot; };
  check();
  EXPECT_EQ("slot 1", stored) << "a daemon that stopped during the send would not know what it sent";
}

TEST_F(BuyerCounterpartyRefund, IsTriedAgainAtOnceWhenNothingWasSent) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundsNotToSend = 1;
  check();
  check();
  EXPECT_EQ(2u, chain.refundCalls);
  check();
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(alice, swapId));
}

TEST_F(BuyerCounterpartyRefund, IsReadFromTheChainWhenTheAnswerWasLost) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundAnswersToLose = 1;
  check();
  check();
  EXPECT_EQ(1u, chain.refundCalls);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(alice, swapId));
}

TEST_F(BuyerCounterpartyRefund, IsSentAgainWhenTheTransactionNeverConfirms) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundsToDrop = 1;
  check();
  check();
  EXPECT_EQ(1u, chain.refundCalls);
  EXPECT_NE(SwapState::ADAPTOR_REFUNDED, state(alice, swapId)) << "refunded on the word of a transaction id";
  chain.height += retrySeconds;
  check();
  check();
  EXPECT_EQ(2u, chain.refundCalls);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(alice, swapId));
}

TEST_F(BuyerCounterpartyRefund, IsSentAgainOnTheNextPassWhenItReverted) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundsToDrop = 1;
  check();
  check();
  EXPECT_EQ(1u, chain.refundCalls);
  chain.refundReverted = true;
  check();
  EXPECT_EQ(2u, chain.refundCalls) << "a reverted refund waited for the retry spacing";
}

TEST_F(BuyerCounterpartyRefund, IsNotSettledByTheDepthOfAReceiptOnAnEvmChain) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundsToDrop = 1;
  chain.refundReceiptAlone = true;
  check();
  check();
  EXPECT_NE(SwapState::ADAPTOR_REFUNDED, state(alice, swapId)) << "refunded while the lock is still open";
}

TEST_F(BuyerCounterpartyRefund, IsNotSentAgainBeforeTheRetrySpacingHasPassed) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  chain.refundsToDrop = 2;
  check();
  chain.height += retrySeconds - 1;
  check();
  EXPECT_EQ(1u, chain.refundCalls) << "sent again while the first may still be waiting";
  chain.height += 1;
  check();
  EXPECT_EQ(2u, chain.refundCalls);
}

TEST_F(SwapNoteScenario, AnEvmClaimCountsOnlyOnceItIsFinal) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'c');
  createSwap(swapId);
  chain.claimsNotFinal = true;
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; })) << describe(swapId);
  for (int i = 0; i < 3; ++i) turn(swapId);
  EXPECT_FALSE(record(bob, swapId).params().adaptorSecretRevealedToPeer) << "a receipt's depth stood for finality";
  chain.claimsNotFinal = false;
  EXPECT_TRUE(runUntil(swapId, [&] { return record(bob, swapId).params().adaptorSecretRevealedToPeer; }))
      << describe(swapId);
}

TEST_F(SwapNoteScenario, AnEvmSwapDoesNotStartWithoutThePointTimelock) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  SwapDaemonTestAccess::usePrices(*alice.daemon, primary, secondary);
  SwapParams started;
  started.pair = SwapPair::ETH;
  started.role = SwapRole::ALICE;
  started.xfgAmount = kSwapAmount;
  started.ctrAmount = kCounterAmount;
  started.ctrAddress = "0x0000000000000000000000000000000000000001";
  started.xfgTimeoutHeight = height() + kRefundAfterBlocks;
  started.ctrDeadline = kCounterHeight + kCounterLock;
  Crypto::generate_keys(started.ourSwapPubKey, started.ourSwapSecKey);
  Crypto::SecretKey peerSecret;
  Crypto::generate_keys(started.peerSwapPubKey, peerSecret);
  started.expectedPeerSwapPubKey = started.peerSwapPubKey;
  chain.noPointLock = true;
  SwapParams refused = started;
  EXPECT_FALSE(alice.daemon->initiate(refused)) << "an EVM swap started with no point lock";
  chain.noPointLock = false;
  EXPECT_TRUE(alice.daemon->initiate(started)) << "the same swap starts once the registry is there";
}

TEST_F(SwapNoteScenario, ASavedSwapOnAClosedPairStillClaims) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'e');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == 1; })) << describe(swapId);
  closeEth();
  restart(alice);
  restart(bob);
  EXPECT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; })) << describe(swapId);
  EXPECT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT; }))
      << describe(swapId);
}

TEST_F(BuyerCounterpartyRefund, IsStillMadeOnAPairClosedToNewSwaps) {
  lockAndLetItExpire();
  ASSERT_FALSE(HasFatalFailure());
  closeEth();
  restart(alice);
  check();
  check();
  EXPECT_EQ(1u, chain.refundCalls);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(alice, swapId));
}

TEST_F(SwapNoteScenario, ARevertedClaimIsSentAgainAsAPublicSecret) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'b');
  createSwap(swapId);
  chain.holdClaims = true;
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; })) << describe(swapId);
  for (int i = 0; i < 3; ++i) turn(swapId);
  EXPECT_EQ(1u, chain.claimCalls) << "a claim still waiting was sent again";
  chain.claimReverted = true;
  turn(swapId);
  EXPECT_EQ(2u, chain.claimCalls) << describe(swapId);
  EXPECT_EQ(1u, chain.publicClaimCalls);
}

TEST_F(SwapNoteScenario, ALockThatCouldNotBeSavedIsSavedBeforeAnythingElse) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = std::string(64, '9');
  createSwap(swapId);
  boost::filesystem::path blocker;
  chain.afterLock = [&](const std::string&) {
    for (boost::filesystem::recursive_directory_iterator it(alice.dataDir), end; it != end; ++it) {
      if (it->path().filename().string() != swapId + ".json") continue;
      blocker = it->path().string() + ".tmp";
    }
    boost::filesystem::create_directory(blocker);
  };
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == 1; })) << describe(swapId);
  ASSERT_FALSE(blocker.empty());
  for (int i = 0; i < 4; ++i) turn(swapId);
  EXPECT_TRUE(record(alice, swapId).params().ctrLockTxId.empty());
  EXPECT_FALSE(alice.daemon->processSwap(swapId)) << "went on without the reference saved";
  chain.height = record(alice, swapId).params().ctrDeadline;
  alice.daemon->checkTimeouts();
  EXPECT_EQ(0u, chain.refundCalls);
  chain.height = kCounterHeight;
  boost::filesystem::remove(blocker);
  turn(swapId);
  EXPECT_EQ(1u, chain.lockCalls);
  EXPECT_EQ("lock" + swapId, record(alice, swapId).params().ctrLockTxId) << describe(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT; }))
      << describe(swapId);
}

TEST_F(SwapNoteScenario, ALongPaymentSearchLeavesTheNodeToOthersAndStillFinishes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  mine(1100 - height());
  uint32_t paidAt = 0;
  std::string key;
  for (uint32_t at = 1; at < height() && key.empty(); ++at) {
    Block block;
    ASSERT_TRUE(core_().getBlockByHash(core_().getBlockIdByHeight(at), block));
    if (block.transactionHashes.empty()) continue;
    Transaction paid;
    ASSERT_TRUE(core_().getTransaction(block.transactionHashes.front(), paid, false));
    paidAt = at;
    key = Common::podToHex(boost::get<KeyOutput>(paid.outputs.front().target).key);
  }
  ASSERT_FALSE(key.empty());
  const auto ask = [&] {
    const std::string body = "{\"from_height\":0,\"output_keys\":[\"" + key + "\"]}";
    boost::asio::ip::tcp::iostream stream("127.0.0.1", std::to_string(kRpcPort));
    stream << "POST /find_swap_payment HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
           << "Content-Length: " << body.size() << "\r\n\r\n" << body << std::flush;
    std::string protocol, code;
    stream >> protocol >> code;
    return code;
  };
  std::this_thread::sleep_for(std::chrono::seconds(2));
  EXPECT_EQ("200", ask());
  EXPECT_EQ("429", ask()) << "one address may scan again at once";

  FuegoRpcClient rpc("127.0.0.1", kRpcPort);
  for (int i = 0; i < 2; ++i) {
    std::vector<SwapPayment> found;
    ASSERT_TRUE(rpc.findSwapPayments("", {key}, 0, found)) << "search " << i;
    ASSERT_EQ(1u, found.size());
    EXPECT_EQ(paidAt, found.front().blockHeight);
  }
}

TEST_F(SwapNoteScenario, NoSwapStartsOnAPairThatIsNotOpen) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  for (Party* party : {&alice, &bob}) SwapDaemonTestAccess::usePrices(*party->daemon, primary, secondary);
  char which = 'a';
  // Ethereum runs twice: opened by the fixture, as the control, then closed as it ships.
  for (const auto& [pair, open] : {std::pair<SwapPair, bool>{SwapPair::ARB, false}, {SwapPair::BCH, false},
                                  {SwapPair::SOL, false}, {SwapPair::ETH, true}, {SwapPair::ETH, false}}) {
    if (pair == SwapPair::ETH && !open) closeEth();
    const std::string name = swapPairToString(pair);
    for (Party* party : {&alice, &bob})
      SwapDaemonTestAccess::registerChain(*party->daemon, pair, std::make_unique<ScriptedClient>(chain));

    std::string reason;
    EXPECT_EQ(open, SwapDaemonTestAccess::mayStart(*bob.daemon, pair, reason)) << name << ": " << reason;
    if (!open) {
      EXPECT_EQ("transport awaits its end-to-end gate", reason) << name;
    }

    SwapParams started;
    started.pair = pair;
    started.role = SwapRole::ALICE;
    started.xfgAmount = kSwapAmount;
    started.ctrAmount = kCounterAmount;
    started.ctrAddress = "0x0000000000000000000000000000000000000001";
    started.xfgTimeoutHeight = height() + kRefundAfterBlocks;
    started.ctrDeadline = kCounterHeight + kCounterLock;
    Crypto::generate_keys(started.ourSwapPubKey, started.ourSwapSecKey);
    Crypto::SecretKey peerSecret;
    Crypto::generate_keys(started.peerSwapPubKey, peerSecret);
    started.expectedPeerSwapPubKey = started.peerSwapPubKey;
    EXPECT_EQ(open, alice.daemon->initiate(started)) << name;

    const std::string swapId(64, which++);
    createSwap(swapId);
    edit(alice, swapId, [&](SwapParams& params) {
      params.pair = pair;
      params.peerSwapPubKey = params.expectedPeerSwapPubKey;
    });
    const SwapDaemon::AcceptResult accepted = alice.daemon->accept(swapId);
    EXPECT_EQ(open, accepted.success) << name << ": " << accepted.warning;

    const std::string inbound(64, which++);
    createSwap(inbound);
    edit(alice, inbound, [&](SwapParams& params) { params.pair = pair; });
    const SwapParams peer = record(bob, inbound).params();
    PeerMessage hello;
    hello.type = PeerMessageType::KEY_EXCHANGE;
    hello.swapId = inbound;
    hello.keyExchange.swapPubKey = peer.ourSwapPubKey;
    hello.keyExchange.amountProtocolVersion = peer.amountProtocolVersion;
    hello.keyExchange.pair = pair;
    hello.keyExchange.xfgAmount = peer.xfgAmount;
    hello.keyExchange.ctrAmount = peer.ctrAmount;
    ASSERT_TRUE(SwapDaemonTestAccess::sign(*bob.daemon, hello, peer));
    EXPECT_EQ(open, SwapDaemonTestAccess::deliver(*alice.daemon, hello)) << name;
    EXPECT_EQ(open ? SwapState::ADAPTOR_KEYS_EXCHANGED : SwapState::INITIATED, state(alice, inbound)) << name;
  }
}

TEST_F(SwapNoteScenario, TheOrderBookTakesNoOfferOrOrderForAPairThatIsNotOpen) {
  System::Dispatcher dispatcher;
  SynchronizedProtocolHandler protocol(currency, dispatcher, core_(), nullptr, logger);
  NodeServer p2p(dispatcher, protocol, logger);
  SwapOfferRelay relay(core_(), p2p);
  Crypto::PublicKey maker;
  Crypto::SecretKey secret;
  Crypto::generate_keys(maker, secret);
  const auto put = [](std::string& data, const auto& value) {
    data.append(reinterpret_cast<const char*>(&value), sizeof(value));
  };
  const auto sign = [&](const std::string& data, Crypto::Hash& hash) {
    Crypto::cn_fast_hash(data.data(), data.size(), hash);
    Crypto::Signature signature;
    Crypto::generate_signature(hash, maker, secret, signature);
    return signature;
  };
  for (const SwapPair pair : {SwapPair::ARB, SwapPair::BCH, SwapPair::SOL, SwapPair::ETH, SwapPair::BTC}) {
    const bool open = pair == SwapPair::BTC;
    Crypto::Hash hash;
    SwapOfferMsg offer;
    offer.offerId = std::string("offer-") + swapPairToString(pair);
    offer.pair = static_cast<uint8_t>(pair);
    offer.xfgAmount = kSwapAmount;
    offer.rateNum = 1;
    offer.isSoftOrder = false;
    offer.ttlBlocks = 100;
    offer.allowedSlippagePct = 0;
    offer.timestamp = static_cast<uint64_t>(std::time(nullptr));
    offer.makerPubKey = maker;
    std::string data = offer.offerId;
    put(data, offer.pair);
    put(data, offer.xfgAmount);
    put(data, offer.rateNum);
    data.append(1, '\0');
    put(data, offer.ttlBlocks);
    put(data, offer.allowedSlippagePct);
    put(data, offer.timestamp);
    offer.signature = sign(data, hash);
    EXPECT_EQ(open, relay.submitOffer(offer)) << swapPairToString(pair);

    SwapOrder order;
    order.makerPubKey = maker;
    order.side = SwapOrder::Side::ASK;
    order.pair = static_cast<uint8_t>(pair);
    order.price = 1;
    order.amount = kSwapAmount;
    order.nonce = 1;
    order.ttlBlocks = 100;
    std::string fields;
    put(fields, order.makerPubKey);
    put(fields, static_cast<uint8_t>(order.side));
    put(fields, order.pair);
    put(fields, order.price);
    put(fields, order.amount);
    put(fields, order.nonce);
    order.signature = sign(fields, hash);
    order.orderId = Common::podToHex(hash);
    EXPECT_EQ(open, relay.placeSignedOrder(order)) << swapPairToString(pair);
  }
}

TEST_F(SwapNoteScenario, APaymentSearchFinishesBesideNeighboursThatNeverPause) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  mine(600 - height());
  const std::string key(64, '1');
  std::atomic<bool> stop{false};
  std::vector<std::thread> neighbours;
  std::atomic<int> served{0};
  for (int n = 0; n < 2; ++n) neighbours.emplace_back([&] {
    const std::string body = "{\"from_height\":0,\"output_keys\":[\"" + key + "\"]}";
    while (!stop) {
      boost::asio::ip::tcp::iostream stream("127.0.0.1", std::to_string(kRpcPort));
      stream << "POST /find_swap_payment HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " << body.size() << "\r\n\r\n" << body << std::flush;
      std::string protocol, code; stream >> protocol >> code; if (code == "200") ++served;
    }
  });
  FuegoRpcClient rpc("127.0.0.1", kRpcPort);
  int ok = 0;
  const auto begun = std::chrono::steady_clock::now();
  for (int i = 0; i < 5; ++i) { std::vector<SwapPayment> found; ok += rpc.findSwapPayments("", {key}, 0, found); }
  const double spent = std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count();
  stop = true;
  for (auto& t : neighbours) t.join();
  EXPECT_EQ(5, ok) << "in " << spent << " s";
  EXPECT_GT(served.load(), 0) << "the neighbours are not shut out either";
}

TEST_F(SwapNoteScenario, ASwapWhoseRingsCannotBeFullIsNeverFunded) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "efefefefefefefefefefefefefefefefefefefefefefefefefefefefefefefef";
  createSwap(swapId, 700000000);
  const uint64_t before = balance(*bob.wallet);
  for (int i = 0; i < 10; ++i) turn(swapId);
  EXPECT_FALSE(record(bob, swapId).params().noteEscrow.notes.empty());
  EXPECT_EQ(0u, record(bob, swapId).params().noteEscrow.fundingIntentHeight);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{});
  EXPECT_EQ(before, balance(*bob.wallet));

  AtomicAmount total;
  ASSERT_TRUE(counterChainLockAmount(AtomicAmount(kCounterAmount), total));
  ::testing::internal::CaptureStdout();
  bob.daemon->showSwap(swapId);
  const std::string shown = ::testing::internal::GetCapturedStdout();
  EXPECT_NE(std::string::npos, shown.find("CTR amount:       " + AtomicAmount(kCounterAmount).str())) << shown;
  EXPECT_NE(std::string::npos,
            shown.find("CTR fee part:     " + counterChainFeePart(AtomicAmount(kCounterAmount)).str())) << shown;
  EXPECT_NE(std::string::npos, shown.find("CTR lock total:   " + total.str())) << shown;
}

TEST_F(SwapNoteScenario, AWalletSpendsANoteWhoseAmountHasFewOutputs) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  // Above the block reward, so no coinbase pays this note.
  const uint64_t amount = 100000000;
  ASSERT_TRUE(waitFor([&] { return miner->wallet.actualBalance() >= amount * 2; }));
  send(*miner, {{alice.wallet->wallet.getAddress(), static_cast<int64_t>(amount)}});
  mine(20);
  ASSERT_TRUE(waitFor([&] { return alice.wallet->wallet.actualBalance() == amount; }));
  const std::vector<RandomOutputEntry> onChain = SwapDaemonTestAccess::outputsOf(*bob.daemon, amount);
  ASSERT_GE(onChain.size(), 1u);
  ASSERT_LT(onChain.size(), kRingMinimum);

  send(*alice.wallet, {{minerAddress, static_cast<int64_t>(amount - currency.minimumFee() * 100)}});
  mine(1);
  EXPECT_TRUE(waitFor([&] { return alice.wallet->wallet.actualBalance() < amount; }));
  EXPECT_TRUE(waitFor([&] { return core_().get_pool_transactions_count() == 0; }));
}

TEST_F(SwapNoteScenario, SevenEligibleOutputsAreTooFewAndEightAreEnough) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  std::vector<uint64_t> notes;
  ASSERT_TRUE(planSwapNotes(kSwapAmount, notes));
  const uint64_t amount = notes.front();
  const std::vector<RandomOutputEntry> onChain = SwapDaemonTestAccess::outputsOf(*bob.daemon, amount);
  ASSERT_GE(onChain.size(), kRingMinimum);
  ASSERT_LE(onChain.size(), 64u);

  const auto withEligible = [&](size_t eligible) {
    NoteEscrowRecord record;
    for (size_t i = eligible; i < onChain.size(); ++i) {
      NoteEscrowNote own;
      own.note.key = onChain[i].outKey;
      record.notes.push_back(own);
    }
    return SwapDaemonTestAccess::hasDecoys(*bob.daemon, record, amount);
  };
  EXPECT_FALSE(withEligible(kRingMinimum - 1));
  EXPECT_TRUE(withEligible(kRingMinimum));
}

TEST_F(SwapNoteScenario, MoneroSwapsAreRefusedAndSaidToBeDropped) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  SwapParams params;
  params.pair = SwapPair::XMR;
  params.xfgAmount = kSwapAmount;
  params.ctrAmount = kCounterAmount;
  EXPECT_EQ("Direct XFG-XMR swaps are not offered: they were dropped for now",
            SwapDaemonTestAccess::amountRefusal(*bob.daemon, params));
}

TEST_F(SwapNoteScenario, ASwapThatCouldMeetAnUpgradeIsNeitherAcceptedNorFunded) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const uint32_t lastRefund = parameters::TESTNET_UPGRADE_HEIGHT_V12 - MIN_CLAIM_RUNWAY_HEIGHT_TICKS;
  const std::string late = "1212121212121212121212121212121212121212121212121212121212121212";
  createSwap(late, kSwapAmount, lastRefund);
  for (Party* party : {&alice, &bob}) {
    const auto accepted = party->daemon->accept(late);
    EXPECT_FALSE(accepted.success);
    EXPECT_EQ("a network upgrade at height 1000 comes before this swap could end", accepted.warning);
  }
  const uint64_t before = balance(*bob.wallet);
  for (int i = 0; i < 10; ++i) turn(late);
  ASSERT_FALSE(record(bob, late).params().noteEscrow.notes.empty());
  EXPECT_EQ(0u, record(bob, late).params().noteEscrow.fundingIntentHeight);
  EXPECT_EQ(before, balance(*bob.wallet));

  const std::string early = "3434343434343434343434343434343434343434343434343434343434343434";
  createSwap(early, kSwapAmount, lastRefund - 1);
  EXPECT_TRUE(runUntil(early, [&] { return !(record(bob, early).params().escrowTxHash == Crypto::Hash{}); }))
      << describe(early);
}

TEST_F(SwapNoteScenario, ARefundCommandWaitsForAFundingUnderWayAndNoCoinIsLost) {
  funderPieces = {10000000, 3000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const uint64_t before = balance(*bob.wallet);
  const std::string sale(64, 'a');
  createSwap(sale);
  pid_t command = -1;
  int status = 0;
  beforeRename = [&](const std::string& from, const std::string& to) {
    if (command != -1 || to != bob.dataDir + "/swaps/" + sale + ".json") return;
    std::ifstream file(from);
    std::ostringstream text;
    text << file.rdbuf();
    if (SwapStateMachine::deserialize(text.str()).params().noteEscrow.feeFundingIntentHeight == 0) return;
    command = startRefundCommand(sale);
    std::this_thread::sleep_for(std::chrono::seconds(6));
    EXPECT_EQ(0, ::waitpid(command, &status, WNOHANG)) << "the command did not wait: " << commandOutput();
  };
  for (int i = 0; i < 20 && command == -1; ++i) turn(sale);
  beforeRename = nullptr;
  ASSERT_NE(-1, command);
  ::waitpid(command, &status, 0);
  EXPECT_NE(std::string::npos, commandOutput().find("Waiting for the running daemon")) << commandOutput();
  for (int i = 0; i < 40 && !record(bob, sale).isTerminal(); ++i) {
    mine(i == 0 ? kRefundAfterBlocks : 1);
    bob.daemon->checkTimeouts();
    tick(bob, sale);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, sale)) << describe(sale);
  mine(12);
  expectFunderPaidOnlyNetworkFees(before);
}

// The wallet is being asked to pay and nothing of the payment is on disk yet but
// the intent: a command that closed the sale now would lose the coins.
TEST_F(SwapNoteScenario, ARefundCommandRunWhileTheWalletSendsWaitsAndNoCoinIsLost) {
  funderPieces = {10000000, 3000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const uint64_t before = balance(*bob.wallet);
  const std::string sale(64, 'c');
  createSwap(sale);
  std::atomic<pid_t> command{-1};
  std::atomic<bool> waited{false};
  httplib::Server slow;
  slow.Post(".*", [&](const httplib::Request& request, httplib::Response& response) {
    if (command == -1 && request.body.find("\"method\":\"fund_swap_notes\"") != std::string::npos) {
      command = startRefundCommand(sale);
      std::this_thread::sleep_for(std::chrono::seconds(6));
      int status = 0;
      waited = ::waitpid(command, &status, WNOHANG) == 0;
    }
    httplib::Client wallet("127.0.0.1", bob.walletPort);
    wallet.set_read_timeout(60, 0);
    httplib::Headers headers;
    if (request.has_header("Authorization")) headers.emplace("Authorization", request.get_header_value("Authorization"));
    const auto answer = wallet.Post(request.path, headers, request.body, "application/json");
    response.status = answer ? answer->status : 500;
    if (answer) response.set_content(answer->body, "application/json");
  });
  const uint16_t slowPort = kFirstPort + 41;
  ASSERT_TRUE(slow.bind_to_port("127.0.0.1", slowPort));
  std::thread serving([&] { slow.listen_after_bind(); });
  bob.daemon->setWalletRpc("127.0.0.1", slowPort, kRpcUser, kRpcPassword);
  for (int i = 0; i < 20 && command == -1; ++i) turn(sale);
  bob.daemon->setWalletRpc("127.0.0.1", bob.walletPort, kRpcUser, kRpcPassword);
  slow.stop();
  serving.join();
  ASSERT_NE(-1, command.load());
  int status = 0;
  ::waitpid(command, &status, 0);
  EXPECT_TRUE(waited) << "the command did not wait for the send: " << commandOutput();
  for (int i = 0; i < 40 && !record(bob, sale).isTerminal(); ++i) {
    mine(i == 0 ? kRefundAfterBlocks : 1);
    bob.daemon->checkTimeouts();
    tick(bob, sale);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, sale)) << describe(sale);
  mine(12);
  expectFunderPaidOnlyNetworkFees(before);
}

TEST_F(SwapNoteScenario, ADaemonWaitsForASlowRefundCommandAndThenFundsNothing) {
  funderPieces = {10000000, 3000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const uint64_t before = balance(*bob.wallet);
  const std::string sale(64, 'b');
  createSwap(sale);
  const pid_t command = startRefundCommand(sale, SWAP_SLOW_RENAME);
  ASSERT_TRUE(waitFor([&] { return std::ifstream(bob.dataDir + "/archive/" + sale + ".json.tmp").is_open(); }))
      << commandOutput();
  for (int i = 0; i < 4; ++i) turn(sale);
  int status = 0;
  ::waitpid(command, &status, 0);
  EXPECT_EQ(0, WEXITSTATUS(status)) << commandOutput();
  for (int i = 0; i < 4; ++i) turn(sale);
  EXPECT_EQ(SwapState::FAILED, state(bob, sale)) << describe(sale);
  EXPECT_FALSE(std::ifstream(bob.dataDir + "/swaps/" + sale + ".json").is_open()) << "an active record was left";
  mine(12);
  EXPECT_TRUE(waitFor([&] { return balance(*bob.wallet) == before; })) << before - balance(*bob.wallet) << " gone";
}

TEST_F(SwapNoteScenario, ALostLockTheSellerClaimedFirstStillPaysTheBuyer) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '9');
  createSwap(swapId);
  chain.loseLockAnswer = true;
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == 1; }, 120)) << describe(swapId);
  for (int i = 0; i < 40 && chain.claimCalls == 0; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  ASSERT_EQ(1u, chain.claimCalls) << describe(swapId);
  ASSERT_TRUE(record(alice, swapId).params().ctrLockTxId.empty());
  EXPECT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT; }, 120))
      << describe(swapId);
  EXPECT_EQ(1u, chain.lockCalls);
}

TEST_F(SwapNoteScenario, ALockWhoseReferenceWasLostIsRecordedAndNeverSentTwice) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "5656565656565656565656565656565656565656565656565656565656565656";
  createSwap(swapId);
  chain.loseLockAnswer = true;
  chain.unreadable = true;
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == 1; }, 120)) << describe(swapId);
  chain.unreadable = true;
  restart(alice);
  for (int i = 0; i < 5; ++i) turn(swapId);
  EXPECT_EQ(1u, chain.lockCalls);
  ASSERT_TRUE(record(alice, swapId).params().ctrLockTxId.empty());
  EXPECT_EQ("3 0x00000000000000000000000000000000000000bb", record(alice, swapId).params().ctrLockSlot)
      << "the daemon saves what the client gives it before the lock is sent";

  chain.unreadable = false;
  EXPECT_FALSE(alice.daemon->clearPaymentIntent(swapId)) << "cleared although the lock is on the chain";
  chain.unreadable = true;
  EXPECT_FALSE(alice.daemon->clearPaymentIntent(swapId)) << "cleared without reading the chain";
  EXPECT_NE("", alice.daemon->recordLock(swapId, ScriptedClient::reference(record(alice, swapId).params())));
  chain.unreadable = false;

  const std::string reference = ScriptedClient::reference(record(alice, swapId).params());
  EXPECT_NE("", alice.daemon->recordLock(swapId, "lockofsomeotherswap"));
  chain.locks.begin()->second.amount -= 1;
  EXPECT_NE("", alice.daemon->recordLock(swapId, reference)) << "a lock of another amount";
  chain.locks.begin()->second.amount += 1;
  chain.locks.begin()->second.timeout -= 1;
  EXPECT_NE("", alice.daemon->recordLock(swapId, reference)) << "a lock of another timeout";
  chain.locks.begin()->second.timeout += 1;
  ASSERT_EQ("", alice.daemon->recordLock(swapId, reference));

  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
  EXPECT_EQ(1u, chain.lockCalls);
  EXPECT_EQ(1u, chain.claimCalls);
}

TEST_F(SwapNoteScenario, ALockWhoseAnswerWasLostIsTakenUpWithoutAnOperator) {
  for (const bool restarted : {false, true}) {
    SCOPED_TRACE(restarted ? "the daemon restarted" : "the daemon kept running");
    if (!alice.daemon) startParties();
    ASSERT_FALSE(HasFatalFailure());
    const std::string swapId(64, restarted ? '8' : '9');
    createSwap(swapId);
    const uint32_t locksBefore = chain.lockCalls;
    chain.loseLockAnswer = true;
    ASSERT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == locksBefore + 1; }, 120)) << describe(swapId);
    EXPECT_EQ(SwapState::ADAPTOR_PRESIGS_READY, state(alice, swapId));
    if (restarted) restart(alice);

    ASSERT_TRUE(runUntil(swapId, [&] {
      return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
    }, 120)) << describe(swapId);
    EXPECT_EQ(locksBefore + 1, chain.lockCalls);
    EXPECT_EQ(ScriptedClient::reference(record(alice, swapId).params()), record(alice, swapId).params().ctrLockTxId);
  }
}

TEST_F(SwapNoteScenario, ACheapCopyOfALostPaymentIsNeverTakenForIt) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "7878787878787878787878787878787878787878787878787878787878787878";
  createSwap(swapId);
  tick(alice, swapId);
  tick(bob, swapId);
  std::vector<std::pair<std::string, uint64_t>> destinations;
  for (const NoteEscrowNote& entry : notesOf(bob, swapId))
    destinations.push_back({Common::podToHex(entry.note.key), entry.note.terms.amount});
  ASSERT_FALSE(destinations.empty());
  FuegoRpcClient& wallet = SwapDaemonTestAccess::rpc(*bob.daemon);
  const auto lost = [&](uint32_t intent) {
    edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.fundingIntentHeight = intent; });
  };

  // The funding was asked for and its answer lost. Someone else pays dust to one of its keys first.
  lost(height() - 1);
  TransferResult cheap;
  ASSERT_EQ(PaymentResult::SENT, wallet.fundSwapNotes({{destinations.front().first, 1000}}, kRingMinimum, cheap));
  mine(2);
  for (int i = 0; i < 8; ++i) turn(swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{});
  TransferResult funding;
  ASSERT_EQ(PaymentResult::SENT, wallet.fundSwapNotes(destinations, kRingMinimum, funding));
  ASSERT_TRUE(runUntil(swapId, [&] {
    return Common::podToHex(record(bob, swapId).params().escrowTxHash) == funding.txHash;
  })) << describe(swapId);

  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
}

TEST_F(SwapNoteScenario, APaymentTheWalletRefusedIsTriedAgainWithoutAskingAnyone) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a";
  createSwap(swapId);
  const auto drain = [&] {
    mine(15);
    ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.pendingBalance() == 0; }));
    const uint64_t held = bob.wallet->wallet.actualBalance();
    for (uint64_t keep = currency.minimumFee(); keep < held; keep += 1000) {
      try {
        send(*bob.wallet, {{minerAddress, static_cast<int64_t>(held - keep)}});
        break;
      } catch (const std::system_error&) {
      }
    }
    mine(1);
    ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.pendingBalance() == 0; }));
    ASSERT_LT(balance(*bob.wallet), swapProtocolFee(kSwapAmount));
  };
  const auto refill = [&] {
    const WalletLegacyTransfer part{bob.wallet->wallet.getAddress(), static_cast<int64_t>(kSwapAmount * 4)};
    send(*miner, {part, part});
    mine(15);
    ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.actualBalance() >= kSwapAmount * 8; }));
  };

  drain();
  ASSERT_FALSE(HasFatalFailure());
  for (int i = 0; i < 4; ++i) turn(swapId);
  EXPECT_EQ(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight) << "waits for an operator";
  EXPECT_EQ(0u, record(bob, swapId).params().noteEscrow.fundingIntentHeight) << "waits for an operator";
  refill();
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
}

TEST_F(SwapNoteScenario, AClaimThatWasNotedAndNeverSentIsSentAfterARestart) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "abababababababababababababababababababababababababababababababab";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }, 120))
      << describe(swapId);
  ASSERT_EQ(0u, chain.claimCalls);
  edit(bob, swapId, claimWasSent);
  restart(bob);
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
  EXPECT_EQ(1u, chain.claimCalls);
}

TEST_F(SwapNoteScenario, ASavedClaimThatWasNeverBroadcastIsBroadcastAsItStands) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; }, 120)) << describe(swapId);
  const Crypto::SecretKey secret = record(bob, swapId).params().adaptorSecret;
  edit(alice, swapId, [&](SwapParams& params) {
    ASSERT_TRUE(params.noteEscrow.notes.front().spendTxHex.empty());
    ASSERT_TRUE(SwapDaemonTestAccess::claimFor(*alice.daemon, params, secret));
  });
  const std::vector<std::string> saved = spendIds(alice, swapId);
  restart(alice);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT; }, 120))
      << describe(swapId);
  EXPECT_EQ(saved, spendIds(alice, swapId));
}

TEST_F(SwapNoteScenario, EveryClaimIsSavedBeforeOneGoesAndTheRestFollowWithinTheSpread) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'a');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; }, 120)) << describe(swapId);
  untilTheBuyerClaims(swapId);
  ASSERT_FALSE(HasFatalFailure());
  const uint32_t first = height();
  tick(alice, swapId);
  const std::vector<std::string> ids = spendIds(alice, swapId);
  ASSERT_EQ(4u, ids.size());
  size_t due = 0;
  for (const NoteEscrowNote& entry : notesOf(alice, swapId)) {
    EXPECT_FALSE(entry.spendTxHex.empty()) << "a claim was not saved with the first";
    EXPECT_GE(entry.spendDueHeight, first);
    EXPECT_LE(entry.spendDueHeight, first + NOTE_CLAIM_SPREAD_BLOCKS);
    due += entry.spendDueHeight <= height();
  }
  EXPECT_GE(due, 1u);
  EXPECT_EQ(due, knownOf(ids));
}

TEST_F(SwapNoteScenario, AClaimIsSentOnlyWhenDueAndTheSwapEndsWhenAllAreConfirmed) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'b');
  saveTheClaimsUnsent(swapId, height() + 1000);
  ASSERT_FALSE(HasFatalFailure());
  const uint32_t later = height() + 40;
  edit(alice, swapId, [&](SwapParams& params) {
    for (size_t i = 1; i < params.noteEscrow.notes.size(); ++i) params.noteEscrow.notes[i].spendDueHeight = later;
  });
  restart(alice);
  const std::vector<std::string> ids = spendIds(alice, swapId);
  for (int i = 0; i < 20; ++i) {
    tick(alice, swapId);
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_EQ(1u, knownOf(ids));
  EXPECT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(alice, swapId)) << "done with claims still to send";
  EXPECT_NE(SwapState::ADAPTOR_XFG_SPENT, state(bob, swapId)) << "done with notes still unclaimed";
  mine(later - height());
  tick(alice, swapId);
  EXPECT_EQ(4u, knownOf(ids));
  EXPECT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(alice, swapId));
  for (int i = 0; i < 30 && state(alice, swapId) != SwapState::ADAPTOR_XFG_SPENT; ++i) turn(swapId);
  EXPECT_EQ(SwapState::ADAPTOR_XFG_SPENT, state(alice, swapId)) << describe(swapId);
  EXPECT_EQ(SwapState::ADAPTOR_XFG_SPENT, state(bob, swapId)) << describe(swapId);
}

TEST_F(SwapNoteScenario, ClaimsGoAtOnceWhenTheRefundHeightIsNearOrTheOperatorAsks) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string near(64, 'c');
  saveTheClaimsUnsent(near, height() + 1000);
  ASSERT_FALSE(HasFatalFailure());
  const uint32_t refundHeight = record(alice, near).params().noteEscrow.refundHeight;
  mine(refundHeight - (NOTE_LOCK_MARGIN_BLOCKS + NOTE_CLAIM_SPREAD_BLOCKS) - height());
  tick(alice, near);
  EXPECT_EQ(1u, knownOf(spendIds(alice, near))) << "rushed with the whole margin and spread left";
  mine(1);
  tick(alice, near);
  EXPECT_EQ(4u, knownOf(spendIds(alice, near)));
}

TEST_F(SwapNoteScenario, AnOperatorCanSendEveryClaimAtOnce) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'd');
  saveTheClaimsUnsent(swapId, height() + 1000);
  ASSERT_FALSE(HasFatalFailure());
  alice.daemon->setClaimAllAtOnce(true);
  tick(alice, swapId);
  EXPECT_EQ(4u, knownOf(spendIds(alice, swapId)));
}

TEST_F(SwapNoteScenario, ClaimsUndoneByAReorgAreOpenUntilTheyAreDeepAgain) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'e');
  saveTheClaimsUnsent(swapId, height() + 3);
  ASSERT_FALSE(HasFatalFailure());
  const std::vector<std::string> ids = spendIds(alice, swapId);
  const uint32_t before = height();
  tick(alice, swapId);
  mine(3);
  tick(alice, swapId);
  mine(2);
  ASSERT_EQ(4u, knownOf(ids));
  tick(alice, swapId);
  EXPECT_NE(SwapState::ADAPTOR_XFG_SPENT, state(alice, swapId)) << "the swap ended on shallow claims";
  ASSERT_TRUE(core_().rollback_chain_to(before - 1));
  for (int i = 0; i < 40 && state(alice, swapId) != SwapState::ADAPTOR_XFG_SPENT; ++i) {
    tick(alice, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_XFG_SPENT, state(alice, swapId)) << describe(swapId);
  EXPECT_EQ(4u, knownOf(ids));
}

TEST_F(SwapNoteScenario, ABuyerBackNearTheRefundHeightFinishesAHalfClaimedSwap) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'f');
  saveTheClaimsUnsent(swapId, height() + 1000);
  ASSERT_FALSE(HasFatalFailure());
  const std::vector<std::string> ids = spendIds(alice, swapId);
  const uint64_t before = balance(*bob.wallet);
  tick(alice, swapId);
  mine(2);
  ASSERT_EQ(1u, knownOf(ids));
  SwapDaemonTestAccess::silence(*alice.daemon);
  alice.daemon.reset();
  const uint32_t refundHeight = record(bob, swapId).params().noteEscrow.refundHeight;
  mine(refundHeight - 2 - height());
  for (int i = 0; i < 6; ++i) tick(bob, swapId);
  mine(4);
  for (int i = 0; i < 6; ++i) tick(bob, swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowRefundTxHex.empty()) << "the seller took back notes it was paid for";
  EXPECT_NE(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  EXPECT_EQ(before, balance(*bob.wallet));
  startDaemon(alice);
  tick(alice, swapId);
  EXPECT_EQ(4u, knownOf(ids)) << "past the refund height the claims go at once";
  for (int i = 0; i < 30 && state(alice, swapId) != SwapState::ADAPTOR_XFG_SPENT; ++i) {
    tick(alice, swapId);
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_XFG_SPENT, state(alice, swapId)) << describe(swapId);
}

TEST_F(SwapNoteScenario, ASellerWhoseCounterClaimIsUndoneTakesBackOnlyTheUnclaimedNotes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '9');
  saveTheClaimsUnsent(swapId, height() + 1000);
  ASSERT_FALSE(HasFatalFailure());
  tick(alice, swapId);
  mine(2);
  alice.daemon.reset();
  {
    ChainAccess access(chain);
    for (auto& entry : chain.locks) {
      entry.second.claimed = false;
      entry.second.refunded = true;
    }
  }
  const uint32_t refundHeight = record(bob, swapId).params().noteEscrow.refundHeight;
  mine(refundHeight - height());
  for (int i = 0; i < 40 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  ASSERT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
  const Transaction refund = transactionOf(record(bob, swapId).params().escrowRefundTxId);
  size_t feeNotes = 0;
  for (const NoteEscrowNote& entry : allNotesOf(bob, swapId)) feeNotes += entry.fee;
  EXPECT_EQ(3u + feeNotes, refund.inputs.size());
}

TEST_F(SwapNoteScenario, ARecordThatClaimsEveryNoteAtOnceIsRefused) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '8');
  createSwap(swapId);
  tick(alice, swapId);
  tick(bob, swapId);
  SwapStateMachine machine = record(bob, swapId);
  ASSERT_FALSE(machine.params().noteEscrow.notes.empty());
  std::string json = machine.serialize();
  const size_t at = json.find("oneClaimPerNote");
  ASSERT_NE(std::string::npos, at);
  json.replace(at, 15, "oneClaimPerSwap");
  try {
    SwapStateMachine::deserialize(json);
    ADD_FAILURE() << "an old record was loaded";
  } catch (const RetiredEscrowRecord& refusal) {
    EXPECT_NE(std::string::npos, std::string(refusal.what()).find("another note escrow layout"));
  }
}

TEST_F(SwapNoteScenario, ASwapWithANoteTooSmallToClaimIsNotStarted) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  SwapParams offer;
  offer.pair = SwapPair::ETH;
  offer.role = SwapRole::BOB;
  offer.ctrAmount = kCounterAmount;
  offer.ctrAddress = "0x0000000000000000000000000000000000000001";
  offer.xfgAmount = 33000;
  offer.ctrDeadline = kCounterHeight + kCounterLock;
  offer.xfgTimeoutHeight = height() + 260;
  Crypto::generate_keys(offer.ourSwapPubKey, offer.ourSwapSecKey);
  EXPECT_NE(std::string::npos,
            SwapDaemonTestAccess::amountRefusal(*bob.daemon, offer).find("too small to pay the fee of its own claim"));
  offer.xfgAmount = 40000;
  EXPECT_EQ("", SwapDaemonTestAccess::amountRefusal(*bob.daemon, offer));
}

TEST_F(SwapNoteScenario, ASavedRefundThatWasNeverBroadcastIsBroadcastAsItStands) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "dededededededededededededededededededededededededededededededede";
  createSwap(swapId, kSwapAmount, height() + 200);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_PRESIGS_READY; }))
      << describe(swapId);
  alice.daemon.reset();
  mine(record(bob, swapId).params().noteEscrow.refundHeight - height() + 1);
  AccountPublicAddress payout;
  ASSERT_TRUE(currency.parseAccountAddressString(bob.wallet->wallet.getAddress(), payout));
  std::string saved;
  edit(bob, swapId, [&](SwapParams& params) {
    ASSERT_TRUE(params.escrowRefundTxHex.empty());
    ASSERT_TRUE(SwapDaemonTestAccess::refundFor(*bob.daemon, params, payout));
    saved = params.escrowRefundTxId;
  });
  restart(bob);
  for (int i = 0; i < 40 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    tick(bob, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
  EXPECT_EQ(saved, record(bob, swapId).params().escrowRefundTxId);
}

TEST_F(SwapNoteScenario, ARecordCutOffInMidWriteLeavesThePreviousVersion) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "efefefefefefefefefefefefefefefefefefefefefefefefefefefefefefefef";
  createSwap(swapId);
  const std::string path = bob.dataDir + "/swaps/" + swapId + ".json";
  std::ifstream stored(path, std::ios::binary);
  ASSERT_TRUE(stored.is_open()) << path;
  const std::string complete((std::istreambuf_iterator<char>(stored)), std::istreambuf_iterator<char>());
  stored.close();
  const uint64_t version = record(bob, swapId).recordVersion();
  for (size_t length : {size_t(1), complete.size() / 2, complete.size() - 2}) {
    std::ofstream(path + ".tmp", std::ios::binary | std::ios::trunc) << complete.substr(0, length);
    restart(bob);
    EXPECT_EQ(version, record(bob, swapId).recordVersion()) << "cut at " << length;
  }
  edit(bob, swapId, [](SwapParams& params) { params.noteEscrow.cooperativeRefundSettled = false; });
  EXPECT_EQ(version + 1, record(bob, swapId).recordVersion());
}

TEST_F(SwapNoteScenario, ProcessesKilledAtRandomMomentsStillPayEachSideOnce) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string chainFile = dataDir + "/counterchain";
  const auto readChain = [&] {
    ScriptedChain view;
    view.file = chainFile;
    view.load();
    return std::make_tuple(view.lockCalls, view.locks);
  };
  const uint64_t maxNetworkFees = 2 * currency.minimumFee(BLOCK_MAJOR_VERSION_11, 2 * MAX_SWAP_NOTES);

  for (uint32_t seed = 1; seed <= 3; ++seed) {
    SCOPED_TRACE("seed " + std::to_string(seed));
    const std::string swapId(64, static_cast<char>('0' + seed));
    createSwap(swapId);
    for (Party* party : {&alice, &bob}) {
      SwapDaemonTestAccess::silence(*party->daemon);
      party->daemon.reset();
    }
    mine(15);
    ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.pendingBalance() == 0; }));
    const uint64_t funderBefore = balance(*bob.wallet);
    const uint64_t claimerBefore = balance(*alice.wallet);
    const size_t sentBefore = bob.wallet->wallet.getTransactionCount();
    const uint64_t collected = feesCollected();

    const auto spawn = [&](Party& party) {
      const std::vector<std::string> arguments{
          SWAP_NOTE_SWAPD, std::to_string(kRpcPort), party.dataDir, std::to_string(party.walletPort),
          std::to_string(party.peerPort), kRpcUser, kRpcPassword, Common::podToHex(party.makerSecret),
          Common::podToHex(party.makerPublic), chainFile};
      std::vector<char*> argv;
      for (const std::string& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
      argv.push_back(nullptr);
      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_addopen(&actions, 1, (party.dataDir + "/swapd.log").c_str(),
                                       O_WRONLY | O_CREAT | O_APPEND, 0600);
      posix_spawn_file_actions_adddup2(&actions, 1, 2);
      pid_t child = -1;
      EXPECT_EQ(0, posix_spawn(&child, SWAP_NOTE_SWAPD, &actions, nullptr, argv.data(), environ));
      posix_spawn_file_actions_destroy(&actions);
      return child;
    };
    const auto killProcess = [](pid_t child) {
      int status = 0;
      EXPECT_EQ(0, ::kill(child, SIGKILL));
      EXPECT_EQ(child, ::waitpid(child, &status, 0));
      EXPECT_TRUE(WIFSIGNALED(status)) << "the process had already ended";
    };
    const auto stored = [&](Party& party) {
      SwapDatabase db(party.dataDir);
      SwapStateMachine machine;
      if (db.loadSwap(swapId, machine)) return machine;
      std::ifstream archived(party.dataDir + "/archive/" + swapId + ".json", std::ios::binary);
      std::ostringstream json;
      json << archived.rdbuf();
      return SwapStateMachine::deserialize(json.str());
    };
    const auto waiting = [&](Party& party) {
      const SwapStateMachine machine = stored(party);
      const SwapParams& params = machine.params();
      if (machine.isTerminal()) return false;
      if (params.role == SwapRole::ALICE) return params.noteEscrow.ctrLockIntended && params.ctrLockTxId.empty();
      return (params.noteEscrow.fundingIntentHeight != 0 && params.escrowTxHash == Crypto::Hash{}) ||
             (params.noteEscrow.feeFundingIntentHeight != 0 &&
              params.noteEscrow.feeFundingTxHash == Crypto::Hash{});
    };

    const auto reached = [&](Party& party) {
      std::set<std::string> fields;
      const std::function<void(const Common::JsonValue&, const std::string&)> walk =
          [&](const Common::JsonValue& value, const std::string& path) {
            if (value.isObject()) {
              for (const auto& member : value.getObject()) walk(member.second, path + "." + member.first);
            } else if (value.isArray()) {
              for (size_t i = 0; i < value.size(); ++i) walk(value[i], path + "." + std::to_string(i));
            } else if (value.toString().find_first_not_of("\"0.") != std::string::npos) {
              fields.insert(path == ".state" ? path + value.toString() : path);
            }
          };
      for (const char* directory : {"/swaps/", "/archive/"}) {
        std::ifstream file(party.dataDir + directory + swapId + ".json", std::ios::binary);
        std::ostringstream text;
        text << file.rdbuf();
        if (text.str().empty()) continue;
        walk(Common::JsonValue::fromString(text.str()), "");
        break;
      }
      return fields;
    };

    std::mt19937 random(seed);
    std::uniform_int_distribution<int> stepsBeforeKill(1, 2);
    std::uniform_int_distribution<int> delayBeforeKill(0, 500);
    Party* parties[2] = {&alice, &bob};
    pid_t children[2] = {spawn(alice), spawn(bob)};
    const std::shared_ptr<void> reap(nullptr, [&](void*) {
      for (pid_t child : children) {
        if (child > 0 && ::kill(child, SIGKILL) == 0) ::waitpid(child, nullptr, 0);
      }
    });
    std::set<std::string> seen[2] = {reached(alice), reached(bob)};
    int stepsLeft[2] = {stepsBeforeKill(random), stepsBeforeKill(random)};
    int waited[2] = {0, 0};
    int kills = 0;
    int operatorSteps = 0;
    bool killedAfterSecret[2] = {false, false};
    int feeWindowKills = 0;
    bool done = false;
    const auto began = std::chrono::steady_clock::now();
    auto changed = began;
    auto mined = began;
    while (!done && std::chrono::steady_clock::now() - began < std::chrono::minutes(9)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      for (int i = 0; i < 2; ++i) {
        const size_t known = seen[i].size();
        const std::set<std::string> now = reached(*parties[i]);
        seen[i].insert(now.begin(), now.end());
        if (seen[i].size() == known) continue;
        changed = std::chrono::steady_clock::now();
        if (--stepsLeft[i] > 0) continue;
        std::this_thread::sleep_for(std::chrono::milliseconds(delayBeforeKill(random)));
        killProcess(children[i]);
        children[i] = spawn(*parties[i]);
        stepsLeft[i] = stepsBeforeKill(random);
        ++kills;
      }
      for (int i = 0; i < 2; ++i) {
        if (killedAfterSecret[i] || stored(*parties[i]).currentState() != SwapState::ADAPTOR_SECRET_REVEALED) continue;
        killedAfterSecret[i] = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(delayBeforeKill(random)));
        killProcess(children[i]);
        children[i] = spawn(*parties[i]);
        ++kills;
        if (feesCollected() == collected) ++feeWindowKills;
      }
      const auto time = std::chrono::steady_clock::now();
      const SwapStateMachine buyer = stored(alice);
      const uint64_t headroom = buyer.params().ctrLockTxId.empty() ? 100 : 40;
      const bool waitingForABlock = core_().get_pool_transactions_count() > 0;
      const bool quiet = time - changed > std::chrono::seconds(2);
      if ((waitingForABlock && time - mined > std::chrono::seconds(quiet ? 2 : 10)) ||
          (height() + headroom < buyer.params().xfgTimeoutHeight &&
           time - mined > std::chrono::seconds(quiet ? 4 : 20))) {
        mine(1);
        mined = time;
      }
      done = stored(alice).currentState() == SwapState::ADAPTOR_XFG_SPENT &&
             stored(bob).currentState() == SwapState::ADAPTOR_XFG_SPENT;
      for (int i = 0; i < 2 && !done; ++i) {
        waited[i] = waiting(*parties[i]) ? waited[i] + 1 : 0;
        if (waited[i] < 150) continue;
        waited[i] = 0;
        killProcess(children[i]);
        std::this_thread::sleep_for(std::chrono::seconds(3));
        Party& party = *parties[i];
        startDaemon(party);
        SwapDaemonTestAccess::registerChain(*party.daemon, SwapPair::ETH, std::make_unique<ScriptedClient>(chain));
        chain.file = chainFile;
        const SwapParams params = stored(party).params();
        const size_t sent = bob.wallet->wallet.getTransactionCount() - sentBefore;
        const size_t recorded = (params.escrowTxHash == Crypto::Hash{} ? 0u : 1u) +
                                (params.noteEscrow.feeFundingTxHash == Crypto::Hash{} ? 0u : 1u);
        if (params.role == SwapRole::ALICE) {
          if (std::get<1>(readChain()).count("lock" + swapId)) {
            EXPECT_EQ("", party.daemon->recordLock(swapId, "lock" + swapId));
          } else {
            EXPECT_TRUE(party.daemon->clearPaymentIntent(swapId));
          }
          ++operatorSteps;
        } else if (sent == recorded) {
          age(party, swapId);
          EXPECT_TRUE(party.daemon->clearPaymentIntent(swapId));
          ++operatorSteps;
        }
        chain.file.clear();
        SwapDaemonTestAccess::silence(*party.daemon);
        party.daemon.reset();
        children[i] = spawn(party);
      }
    }
    for (int i = 0; i < 2; ++i) {
      killProcess(children[i]);
      children[i] = -1;
    }
    std::cout << "[ seed " << seed << " ] kills " << kills << ", operator steps " << operatorSteps
              << ", kills between the secret and the fee " << feeWindowKills << std::endl;
    ASSERT_TRUE(done) << "alice " << swapStateToString(stored(alice).currentState()) << ", bob "
                      << swapStateToString(stored(bob).currentState()) << "; see " << dataDir;
    EXPECT_GT(kills, 5);
    EXPECT_GT(feeWindowKills, 0);

    const auto counter = readChain();
    EXPECT_EQ(seed, std::get<0>(counter)) << "counterparty locks sent";
    ASSERT_EQ(1u, std::get<1>(counter).count("lock" + swapId));
    EXPECT_TRUE(std::get<1>(counter).at("lock" + swapId).claimed);
    mine(20);
    ASSERT_TRUE(waitFor([&] {
      return bob.wallet->wallet.pendingBalance() == 0 && alice.wallet->wallet.pendingBalance() == 0 &&
             alice.wallet->wallet.actualBalance() > claimerBefore;
    }));
    EXPECT_EQ(sentBefore + 2, bob.wallet->wallet.getTransactionCount()) << "two fundings and nothing else";
    EXPECT_EQ(collected + swapProtocolFee(kSwapAmount), feesCollected()) << "the fee was not credited once";
    const uint64_t cost = kSwapAmount + swapProtocolFee(kSwapAmount);
    EXPECT_LE(balance(*bob.wallet), funderBefore - cost);
    EXPECT_GE(balance(*bob.wallet) + cost + 1000 + 2 * maxNetworkFees, funderBefore);
    EXPECT_LE(balance(*alice.wallet), claimerBefore + kSwapAmount);
    EXPECT_GE(balance(*alice.wallet) + maxNetworkFees, claimerBefore + kSwapAmount);
    for (Party* party : {&alice, &bob}) startDaemon(*party);
  }
}

TEST_F(SwapNoteScenario, ASwapCompletesWhileMessagesKeepArriving) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] {
    const NoteEscrowRecord record_ = record(alice, swapId).params().noteEscrow;
    return !record_.notes.empty() && record_.notes[0].peerImagesAccepted;
  })) << describe(swapId);
  PeerMessage repeated;
  repeated.type = PeerMessageType::NOTE_KEY_IMAGES;
  repeated.swapId = swapId;
  ASSERT_TRUE(SwapDaemonTestAccess::sign(*alice.daemon, repeated, record(bob, swapId).params()));
  ASSERT_TRUE(SwapDaemonTestAccess::deliver(*alice.daemon, repeated));
  std::atomic<bool> flooding{true};
  std::thread flood([&] {
    while (flooding) {
      SwapDaemonTestAccess::deliver(*alice.daemon, repeated);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  const bool finished = runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120);
  flooding = false;
  flood.join();
  EXPECT_TRUE(finished) << describe(swapId);
}

TEST_F(SwapNoteScenario, ThePaymentSearchAnswersExactlyAndBoundsItsScans) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const auto post = [](const std::string& body) {
    const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(kRpcPort);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::string answer;
    if (::connect(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
      const std::string request = "POST /find_swap_payment HTTP/1.1\r\nHost: node\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      ::send(sock, request.data(), request.size(), MSG_NOSIGNAL);
      const timeval wait{2, 0};
      ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
      char chunk[4096];
      for (;;) {
        const ssize_t got = ::recv(sock, chunk, sizeof(chunk), 0);
        if (got <= 0) break;
        answer.append(chunk, static_cast<size_t>(got));
        const size_t header = answer.find("\r\n\r\n");
        const size_t length = answer.find("Content-Length: ");
        if (header != std::string::npos && length != std::string::npos &&
            answer.size() >= header + 4 + std::stoul(answer.substr(length + 16)))
          break;
      }
    }
    ::close(sock);
    return answer;
  };
  const auto has = [](const std::string& answer, const std::string& part) {
    return answer.find(part) != std::string::npos;
  };

  const std::string destination = bob.wallet->wallet.getAddress();
  const uint32_t before = height();
  std::vector<WalletLegacyTransfer> transfers{{destination, static_cast<int64_t>(kSwapAmount)}};
  send(*miner, transfers);
  mine(2);
  WalletLegacyTransaction sent;
  sent.totalAmount = 0;
  for (size_t id = miner->wallet.getTransactionCount(); id > 0 && sent.totalAmount >= 0; --id)
    ASSERT_TRUE(miner->wallet.getTransaction(id - 1, sent));
  ASSERT_LT(sent.totalAmount, 0);
  const std::string hash = Common::podToHex(sent.hash);
  const Transaction tx = transactionOf(hash);
  ASSERT_FALSE(tx.outputs.empty());
  const std::string key = Common::podToHex(boost::get<KeyOutput>(tx.outputs[0].target).key);
  const std::string from = std::to_string(before);

  const auto search = [&](const std::string& body) {
    std::string answer = post(body);
    for (int i = 0; i < 40 && has(answer, " 429 "); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      answer = post(body);
    }
    return answer;
  };
  const std::string byHash = post("{\"tx_hash\":\"" + hash + "\"}");
  EXPECT_TRUE(has(byHash, "\"status\":\"OK\"") && has(byHash, hash)) << byHash;
  std::string byKey;
  for (uint32_t page = before; page < height();) {
    byKey = search("{\"from_height\":" + std::to_string(page) + ",\"output_keys\":[\"" + key + "\"]}");
    const size_t next = byKey.find("\"next_height\":");
    if (has(byKey, hash) || next == std::string::npos) break;
    const uint32_t following = static_cast<uint32_t>(std::stoul(byKey.substr(next + 14)));
    ASSERT_GT(following, page) << byKey;
    page = following;
  }
  EXPECT_TRUE(has(byKey, hash)) << byKey;
  const std::string later = search("{\"from_height\":" + std::to_string(height()) + ",\"output_keys\":[\"" + key + "\"]}");
  EXPECT_TRUE(has(later, "\"status\":\"OK\"") && !has(later, hash)) << later;
  const std::string two = search("{\"tx_hash\":\"" + hash + "\",\"output_keys\":[\"" + key + "\"]}");
  EXPECT_FALSE(has(two, "\"status\":\"OK\"")) << two;
  std::string many;
  for (int i = 0; i < 65; ++i) many += std::string(i ? "," : "") + "\"" + key + "\"";
  const std::string tooMany = search("{\"output_keys\":[" + many + "]}");
  EXPECT_FALSE(has(tooMany, "\"status\":\"OK\"")) << tooMany;

  std::this_thread::sleep_for(std::chrono::seconds(2));
  int refused = 0;
  for (int i = 0; i < 40; ++i)
    refused += has(post("{\"from_height\":" + from + ",\"output_keys\":[\"" + key + "\"]}"), " 429 ");
  EXPECT_GT(refused, 0) << "scans are not limited";
  for (int i = 0; i < 40; ++i) EXPECT_FALSE(has(post("{\"tx_hash\":\"" + hash + "\"}"), " 429 "));
}

TEST(NoteDecoys, AreDrawnLikeTheWalletDrawsThem) {
  const auto entry = [](uint64_t index) {
    RandomOutputEntry result{};
    result.globalIndex = index;
    std::memcpy(&result.outKey, &index, sizeof(index));
    return result;
  };
  std::vector<uint64_t> asked;
  const DecoyDraw draw = [&](uint64_t count, std::vector<RandomOutputEntry>& offered) {
    asked.push_back(count);
    offered.clear();
    for (uint64_t i = 0; i < count; ++i) offered.push_back(entry(1000 * asked.size() - i));
    return true;
  };

  std::vector<RandomOutputEntry> decoys;
  ASSERT_TRUE(drawNoteDecoys(draw, {}, decoys));
  ASSERT_EQ(asked, std::vector<uint64_t>{CryptoNote::parameters::MAX_TX_MIXIN_SIZE + 1});
  ASSERT_EQ(decoys.size(), 32u);
  for (size_t i = 0; i < decoys.size(); ++i) EXPECT_EQ(decoys[i].globalIndex, 968 + i) << i;

  asked.clear();
  ASSERT_TRUE(drawNoteDecoys(draw, {entry(970).outKey, entry(971).outKey}, decoys));
  EXPECT_EQ(asked.size(), 2u) << "the swap's own notes were not made up for with a second draw";
  EXPECT_EQ(decoys.size(), 32u);
  for (const RandomOutputEntry& decoy : decoys) {
    EXPECT_NE(decoy.globalIndex, 970u);
    EXPECT_NE(decoy.globalIndex, 971u);
  }
}

TEST_F(SwapNoteScenario, ASwapStartedThroughTheControlCommandsCompletes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  const std::string token(48, 't');
  Logging::LoggerGroup quiet;
  std::unique_ptr<XfgSwap::RpcServer> control[2];
  Party* parties[2] = {&bob, &alice};
  const uint16_t ports[2] = {static_cast<uint16_t>(kFirstPort + 30), static_cast<uint16_t>(kFirstPort + 31)};
  for (int i = 0; i < 2; ++i) {
    SwapDaemonTestAccess::usePrices(*parties[i]->daemon, primary, secondary);
    control[i].reset(new XfgSwap::RpcServer(*parties[i]->daemon, daemonLogger, token));
    ASSERT_TRUE(control[i]->start(ports[i]));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const auto call = [&](int side, const std::string& method, const std::string& params) {
    httplib::Client client("127.0.0.1", ports[side]);
    client.set_read_timeout(30, 0);
    const auto answer = client.Post("/", httplib::Headers{{"X-Swap-Token", token}},
                                    "{\"id\":1,\"method\":\"" + method + "\",\"params\":" + params + "}",
                                    "application/json");
    return answer ? Common::JsonValue::fromString(answer->body) : Common::JsonValue(Common::JsonValue::OBJECT);
  };
  const auto terms = [&](const std::string& role, int peer, uint64_t amount) {
    return "\"pair\":\"eth\",\"role\":\"" + role + "\",\"xfg_amount\":\"" + std::to_string(amount) +
           "\",\"ctr_amount\":\"" + atomicAmountToString(kCounterAmount) + "\",\"peer\":\"127.0.0.1:" +
           std::to_string(parties[peer]->peerPort) + "\"";
  };

  const Common::JsonValue unfair = call(0, "initiate_swap", "{" + terms("bob", 1, kSwapAmount * 3) + "}");
  EXPECT_TRUE(unfair.contains("error")) << "a rate three times off the price was accepted: " << unfair.toString();

  const Common::JsonValue tooLong = call(
      0, "initiate_swap", "{" + terms("bob", 1, kSwapAmount) + ",\"xfg_timeout_height\":" +
                              std::to_string(height() + 260) + ",\"ctr_deadline\":" +
                              std::to_string(kCounterHeight + 43201) + "}");
  EXPECT_NE(std::string::npos, tooLong.toString().find("Failed to initiate swap")) << tooLong.toString();

  const Common::JsonValue overUpgrade =
      call(0, "initiate_swap", "{" + terms("bob", 1, kSwapAmount) + ",\"xfg_timeout_height\":1200}");
  EXPECT_TRUE(overUpgrade.contains("error")) << "a swap across an upgrade was started: " << overUpgrade.toString();

  const Common::JsonValue started = call(0, "initiate_swap", "{" + terms("bob", 1, kSwapAmount) + "}");
  ASSERT_TRUE(started.contains("result")) << started.toString();
  const std::string swapId = started("result")("swap_id").getString();
  const std::string makerKey = started("result")("our_swap_pubkey").getString();
  EXPECT_EQ(static_cast<int64_t>(kCounterHeight + 36000), started("result")("ctr_deadline").getInteger())
      << "the default counterparty window is not ten hours";

  const std::string join = "{" + terms("alice", 0, kSwapAmount) + ",\"swap_id\":\"" + swapId +
                           "\",\"expected_peer_pubkey\":\"" + makerKey + "\"";
  const Common::JsonValue blind = call(1, "initiate_swap", join + "}");
  EXPECT_TRUE(blind.contains("error")) << "joined without the seller's timelocks: " << blind.toString();
  const Common::JsonValue joined = call(
      1, "initiate_swap",
      join + ",\"xfg_timeout_height\":" + std::to_string(started("result")("xfg_timeout_height").getInteger()) +
          ",\"ctr_deadline\":" + std::to_string(started("result")("ctr_deadline").getInteger()) + "}");
  ASSERT_TRUE(joined.contains("result")) << joined.toString();
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  for (int side = 0; side < 2; ++side) {
    const Common::JsonValue accepted = call(side, "accept", "{\"swap_id\":\"" + swapId + "\"}");
    EXPECT_TRUE(accepted.contains("error")) << "nothing is left to accept: " << accepted.toString();
  }

  // The default refund height leaves one block to spare before the funding, and
  // a turn mines a block: the two agree on the notes before any is mined.
  for (int i = 0; i < 20 && record(bob, swapId).params().escrowTxHash == Crypto::Hash{}; ++i) {
    tick(alice, swapId);
    tick(bob, swapId);
  }
  ASSERT_FALSE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{}) << describe(swapId);
  EXPECT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 120)) << describe(swapId);
  for (auto& server : control) server->stop();
}

// A mainnet chain: testnet has no coinbase unlock window.
class DecoyAge : public SwapNoteScenario {
protected:
  DecoyAge() : SwapNoteScenario(false) {}

  std::set<uint32_t> offered(uint64_t amount) {
    COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::request request;
    COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::response response;
    request.amounts = {amount};
    request.outs_count = 100000;
    EXPECT_TRUE(core_().get_random_outs_for_amounts(request, response));
    std::set<uint32_t> indexes;
    for (const auto& outs : response.outs)
      for (const auto& out : outs.outs) indexes.insert(out.global_amount_index);
    return indexes;
  }

  std::vector<std::pair<uint64_t, uint32_t>> outputsAt(uint32_t blockHeight, bool coinbase) {
    Block block;
    EXPECT_TRUE(core_().getBlockByHash(core_().getBlockIdByHeight(blockHeight), block));
    std::vector<std::pair<uint64_t, uint32_t>> found;
    const auto add = [&](const Transaction& tx) {
      std::vector<uint32_t> indexes;
      EXPECT_TRUE(core_().get_tx_outputs_gindexs(getObjectHash(tx), indexes));
      for (size_t i = 0; i < tx.outputs.size(); ++i) found.emplace_back(tx.outputs[i].amount, indexes[i]);
    };
    if (coinbase) add(block.baseTransaction);
    if (!coinbase) {
      for (const Crypto::Hash& hash : block.transactionHashes) add(transactionOf(Common::podToHex(hash)));
    }
    return found;
  }
};

TEST_F(DecoyAge, DecoysAreAsYoungAsAWalletCanSpendAndNeverLockedCoinbase) {
  ASSERT_EQ(parameters::CRYPTONOTE_MINED_MONEY_UNLOCK_WINDOW, currency.minedMoneyUnlockWindow());
  mine(150);
  ASSERT_TRUE(waitFor([&] { return miner->wallet.actualBalance() >= 100 * parameters::COIN; }));
  send(*miner, {{minerAddress, static_cast<int64_t>(3 * parameters::COIN)}});
  mine(1);
  const uint32_t created = height() - 1;
  const auto fresh = outputsAt(created, false);
  ASSERT_FALSE(fresh.empty());
  for (uint32_t age = 0; age <= parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE; ++age) {
    for (const auto& output : fresh) {
      EXPECT_EQ(age == parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE ? 1u : 0u, offered(output.first).count(output.second))
          << "age " << age << ", amount " << output.first;
    }
    mine(1);
  }
  for (const auto& output : outputsAt(height() - 20, true))
    EXPECT_EQ(0u, offered(output.first).count(output.second)) << "a locked coinbase output was offered";
  size_t unlocked = 0;
  for (const auto& output : outputsAt(height() - 70, true)) unlocked += offered(output.first).count(output.second);
  EXPECT_GT(unlocked, 0u);
}

TEST_F(DecoyAge, AnImmatureCoinbaseOutputIsReportedLocked) {
  mine(parameters::CRYPTONOTE_MINED_MONEY_UNLOCK_WINDOW + 30);
  const uint32_t tip = height() - 1;
  const auto young = outputsAt(tip, true);
  const auto old = outputsAt(tip - parameters::CRYPTONOTE_MINED_MONEY_UNLOCK_WINDOW - 2, true);
  ASSERT_FALSE(young.empty());
  ASSERT_FALSE(old.empty());
  FuegoRpcClient rpc("127.0.0.1", kRpcPort);
  for (const auto& output : young) {
    std::vector<RandomOutputEntry> found;
    ASSERT_TRUE(rpc.getOutputsAt(output.first, {output.second}, found));
    EXPECT_TRUE(found.at(0).unlockKnown);
    EXPECT_FALSE(found.at(0).unlocked);
  }
  for (const auto& output : old) {
    std::vector<RandomOutputEntry> found;
    ASSERT_TRUE(rpc.getOutputsAt(output.first, {output.second}, found));
    EXPECT_TRUE(found.at(0).unlocked);
  }
}

class HostileFunder : public SwapNoteScenario {
protected:
  Transaction fundingTransaction(const SwapParams& funder, uint64_t unlockTime) {
    AccountKeys keys;
    miner->wallet.getAccountKeys(keys);
    uint64_t needed = 0;
    std::vector<TransactionDestinationEntry> destinations;
    for (const NoteEscrowNote& entry : funder.noteEscrow.notes) {
      TransactionDestinationEntry destination(entry.note.terms.amount, keys.address);
      destination.hasFixedOutputKey = true;
      destination.fixedOutputKey = entry.note.key;
      destinations.push_back(destination);
      needed += entry.note.terms.amount;
    }
    for (uint32_t from = height() - currency.minedMoneyUnlockWindow() - 1; from > 1; --from) {
      Block block;
      EXPECT_TRUE(core_().getBlockByHash(core_().getBlockIdByHeight(from), block));
      std::vector<uint32_t> indexes;
      EXPECT_TRUE(core_().get_tx_outputs_gindexs(getObjectHash(block.baseTransaction), indexes));
      for (size_t i = 0; i < block.baseTransaction.outputs.size(); ++i) {
        const uint64_t amount = block.baseTransaction.outputs[i].amount;
        std::vector<RandomOutputEntry> decoys;
        if (!SwapDaemonTestAccess::rpc(*bob.daemon).getRandomOutputs(amount, kRingMinimum + 4, decoys)) continue;
        TransactionSourceEntry source;
        source.amount = amount;
        source.realTransactionPublicKey = getTransactionPublicKeyFromExtra(block.baseTransaction.extra);
        source.realOutputIndexInTransaction = i;
        std::map<uint32_t, Crypto::PublicKey> ring;
        for (const RandomOutputEntry& decoy : decoys) {
          if (ring.size() < kRingMinimum && decoy.globalIndex != indexes[i])
            ring[static_cast<uint32_t>(decoy.globalIndex)] = decoy.outKey;
        }
        if (ring.size() < kRingMinimum) continue;
        ring[indexes[i]] = boost::get<KeyOutput>(block.baseTransaction.outputs[i].target).key;
        source.outputs.assign(ring.begin(), ring.end());
        source.realOutput = std::distance(ring.begin(), ring.find(indexes[i]));
        const uint64_t fee = currency.minimumFee(BLOCK_MAJOR_VERSION_11, destinations.size() + 12) * 4;
        std::vector<TransactionSourceEntry> sources{source};
        std::vector<TransactionDestinationEntry> paid = destinations;
        if (amount < needed + fee) continue;
        std::vector<uint64_t> change;
        splitIntoNotes(AssetType::XFG, amount - needed - fee, change);
        for (uint64_t note : change) paid.emplace_back(note, keys.address);
        Transaction tx;
        Crypto::SecretKey secret;
        EXPECT_TRUE(constructTransaction(keys, sources, paid, {}, tx, unlockTime, logger, secret));
        if (SwapDaemonTestAccess::rpc(*bob.daemon).sendRawTransaction(Common::toHex(toBinaryArray(tx)))) return tx;
      }
    }
    ADD_FAILURE() << "no coinbase output could pay for the funding";
    return Transaction{};
  }

  Transaction fundWith(const std::string& swapId, uint64_t unlockTime) {
    for (int i = 0; i < 20 && record(bob, swapId).params().noteEscrow.notes.empty(); ++i) {
      tick(alice, swapId);
      tick(bob, swapId);
    }
    edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.fundingIntentHeight = height() - 1; });
    for (int i = 0; i < 20; ++i) {
      tick(alice, swapId);
      tick(bob, swapId);
      if (record(bob, swapId).params().noteEscrow.notes.back().peerImagesAccepted) break;
    }
    const SwapParams funder = record(bob, swapId).params();
    EXPECT_TRUE(funder.escrowTxHash == Crypto::Hash{}) << "the wallet funded before the hand-built funding";
    const Transaction tx = fundingTransaction(funder, unlockTime);
    mine(1);
    return tx;
  }
};

TEST_F(HostileFunder, AHandBuiltFundingWithNoLockTimeCompletesTheSwap) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'a');
  createSwap(swapId);
  const Transaction funding = fundWith(swapId, 0);
  ASSERT_FALSE(HasFailure());
  EXPECT_TRUE(runUntil(swapId, [&] { return chain.lockCalls == 1; }, 80)) << describe(swapId);
  EXPECT_TRUE(record(bob, swapId).params().escrowTxHash == getObjectHash(funding));
}

TEST_F(HostileFunder, ATimeLockedFundingIsNeverLockedAgainst) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'c');
  const uint32_t refundHeight = height() + 300;
  createSwap(swapId, kSwapAmount, refundHeight);
  const Transaction funding = fundWith(swapId, refundHeight);
  ASSERT_FALSE(HasFailure());
  ASSERT_EQ(refundHeight, funding.unlockTime);
  EXPECT_FALSE(runUntil(swapId, [&] { return chain.lockCalls != 0; }, 60)) << describe(swapId);
  SwapStateMachine machine = record(alice, swapId);
  EXPECT_EQ("the funding is time-locked", SwapDaemonTestAccess::lockRefusal(*alice.daemon, machine));
  EXPECT_TRUE(record(alice, swapId).params().noteEscrow.fundingBlockHash.empty()) << "the claimer recorded it";
}

TEST(SwapPayments, ANodeThatDoesNotReportTheUnlockTimeIsRefused) {
  httplib::Server node;
  std::string unlockField;
  node.Post("/find_swap_payment", [&](const httplib::Request&, httplib::Response& response) {
    response.set_content("{\"status\":\"OK\",\"next_height\":10,\"top_height\":9,\"payments\":[{\"tx_hash\":\"" +
                             std::string(64, '1') + "\",\"block_height\":5" + unlockField + "}]}",
                         "application/json");
  });
  const uint16_t port = kFirstPort + 33;
  std::thread server([&] { node.listen("127.0.0.1", port); });
  while (!node.is_running()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  FuegoRpcClient rpc("127.0.0.1", port);
  const auto refusalFor = [&](const std::string& field) {
    unlockField = field;
    std::vector<SwapPayment> found;
    EXPECT_TRUE(rpc.findSwapPayments(std::string(64, '1'), {}, 1, found));
    return found.empty() ? std::string("nothing found") : fundingLockTimeRefusal(found.front());
  };
  EXPECT_EQ("the node does not report the funding's unlock time", refusalFor(""));
  EXPECT_EQ("the funding is time-locked", refusalFor(",\"unlock_time\":7"));
  EXPECT_EQ("the funding is time-locked", refusalFor(",\"unlock_time\":-1"));
  EXPECT_EQ("", refusalFor(",\"unlock_time\":0"));
  node.stop();
  server.join();
}

TEST_F(SwapNoteScenario, M2ACooperativeRefundReturnsTheNotesBeforeTheTimeout) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "2222222222222222222222222222222222222222222222222222222222222222";
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  restartEveryTurn = true;
  ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_ESCROW_FUNDED; }))
      << describe(swapId);
  const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
  ASSERT_TRUE(alice.daemon->refund(swapId));
  ASSERT_TRUE(bob.daemon->refund(swapId));
  restart(bob);
  restart(alice);
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_REFUNDED && state(bob, swapId) == SwapState::ADAPTOR_REFUNDED;
  })) << describe(swapId);
  EXPECT_LT(height(), refundHeight);
  EXPECT_EQ(0u, chain.lockCalls);
  expectNoFeeAndAllReturned(swapId, before, collected);
}

TEST_F(SwapNoteScenario, M2AnAbandonedSwapIsRefundedByTheFunderAloneAfterTheTimeout) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "3333333333333333333333333333333333333333333333333333333333333333";
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  restartEveryTurn = true;
  ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_ESCROW_FUNDED; }))
      << describe(swapId);
  SwapDaemonTestAccess::silence(*alice.daemon);
  const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
  ASSERT_LT(height(), refundHeight);
  mine(refundHeight - height());
  for (int i = 0; i < 30 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    restart(bob);
    bob.daemon->processSwap(swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  EXPECT_EQ(0u, chain.lockCalls);
  expectNoFeeAndAllReturned(swapId, before, collected);
}

TEST_F(SwapNoteScenario, M2ALockThatTheSellerNeverClaimsReturnsTheFeeNotes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  for (int i = 0; i < 80 && state(alice, swapId) != SwapState::ADAPTOR_CTR_LOCKED; ++i) {
    tick(alice, swapId);
    if (state(alice, swapId) == SwapState::ADAPTOR_CTR_LOCKED) break;
    tick(bob, swapId);
    mine(1);
  }
  ASSERT_EQ(SwapState::ADAPTOR_CTR_LOCKED, state(alice, swapId)) << describe(swapId);
  ASSERT_EQ(0u, chain.claimCalls);
  refundAfterTheTimeout(swapId);
  expectNoFeeAndAllReturned(swapId, before, collected);
}

TEST_F(SwapNoteScenario, M2FeeNotesWhoseEscrowFundingWasNeverSentGoBack) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '6');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  tick(alice, swapId);
  tick(bob, swapId);
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.fundingIntentHeight = height() - 1; });
  for (int i = 0; i < 6; ++i) turn(swapId);
  ASSERT_FALSE(record(bob, swapId).params().noteEscrow.feeFundingTxHash == Crypto::Hash{});
  ASSERT_TRUE(record(bob, swapId).params().escrowTxHash == Crypto::Hash{});
  mine(record(bob, swapId).params().xfgTimeoutHeight - height());
  for (int i = 0; i < 16; ++i) {
    bob.daemon->processSwap(swapId);
    mine(1);
  }
  EXPECT_NE(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << "closed while a funding may still appear";
  ASSERT_TRUE(bob.daemon->clearPaymentIntent(swapId));
  refundAfterTheTimeout(swapId);
  expectNoFeeAndAllReturned(swapId, before, collected);
}

TEST_F(SwapNoteScenario, M3TheFeeNotesAreSignedOnlyForTheFeeOrTheFundersRefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '7');
  createSwap(swapId);
  const uint64_t collected = feesCollected();
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }, 80))
      << describe(swapId);
  const Crypto::SecretKey secret = record(bob, swapId).params().adaptorSecret;
  EXPECT_FALSE(submit(feeTransactionFrom(alice, swapId, nullptr))) << "sent without the secret";
  const Transaction fee = feeTransactionFrom(bob, swapId, &secret);
  Transaction untagged = fee;
  untagged.extra.clear();
  EXPECT_FALSE(submit(untagged)) << "the signatures hold without the fee tag";
  Transaction diverted = fee;
  KeyOutput target;
  Crypto::SecretKey unused;
  Crypto::generate_keys(target.key, unused);
  diverted.outputs.push_back({1000, target});
  diverted.extra.clear();
  ASSERT_TRUE(addAuntPolFeeToExtra(diverted.extra, swapProtocolFee(kSwapAmount) - 1000, Crypto::Hash{}));
  EXPECT_FALSE(submit(diverted)) << "the signatures hold with part of the fee paid out";
  EXPECT_EQ(collected, feesCollected());
  EXPECT_TRUE(submit(fee));
  EXPECT_TRUE(waitFor([&] {
    mine(1);
    return feesCollected() != collected;
  }));
  EXPECT_EQ(collected + swapProtocolFee(kSwapAmount), feesCollected());
}

TEST_F(SwapNoteScenario, M3AFeeWhoseNotesWereRefundedCannotBePaid) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '8');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_PRESIGS_READY; }))
      << describe(swapId);
  const Crypto::SecretKey secret = record(bob, swapId).params().adaptorSecret;
  const Transaction fee = feeTransactionFrom(bob, swapId, &secret);
  SwapDaemonTestAccess::silence(*alice.daemon);
  refundAfterTheTimeout(swapId);
  EXPECT_FALSE(submit(fee)) << "paid and refunded";
  mine(1);
  expectNoFeeAndAllReturned(swapId, before, collected);
}

TEST_F(SwapNoteScenario, M4AFeeDroppedByAReorgIsSentAgainAndCountedOnce) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '9');
  createSwap(swapId);
  const uint64_t collected = feesCollected();
  const auto feeDueAt = [&](uint32_t due) {
    for (Party* party : {&alice, &bob}) {
      edit(*party, swapId, [&](SwapParams& params) {
        for (NoteEscrowNote& entry : params.noteEscrow.notes) {
          if (entry.fee && !entry.spendTxHex.empty()) entry.spendDueHeight = due;
        }
      });
    }
  };
  const auto claimsMined = [&] {
    for (const NoteEscrowNote& entry : allNotesOf(alice, swapId)) {
      Crypto::Hash hash;
      Transaction claim;
      if (!entry.fee && !(Common::podFromHex(entry.spendTxId, hash) && core_().getTransaction(hash, claim, false)))
        return false;
    }
    return !allNotesOf(alice, swapId).empty();
  };
  ASSERT_TRUE(runUntil(swapId, [&] {
    feeDueAt(std::numeric_limits<uint32_t>::max());
    return claimsMined();
  }, 160)) << describe(swapId);
  mine(12);
  feeDueAt(0);
  ASSERT_TRUE(runUntil(swapId, [&] { return paid(record(alice, swapId)); }, 20)) << describe(swapId);
  const Transaction fee = transactionOf(feeTransactionOf(record(alice, swapId)));
  Crypto::Hash blockId;
  uint32_t paidAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(getObjectHash(fee), blockId, paidAt));
  for (Party* party : {&alice, &bob}) tick(*party, swapId);
  EXPECT_FALSE(record(alice, swapId).isTerminal()) << "a fee one block deep is still followed";
  EXPECT_FALSE(record(bob, swapId).isTerminal()) << "a fee one block deep is still followed";
  ASSERT_TRUE(core_().rollback_chain_to(paidAt - 1));
  EXPECT_EQ(collected, feesCollected());
  restartEveryTurn = true;
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 80)) << describe(swapId);
  submit(fee);
  mine(2);
  EXPECT_EQ(collected + swapProtocolFee(kSwapAmount), feesCollected());
}

TEST_F(SwapNoteScenario, M5AnotherSizeIsCreditedExactly) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'a');
  createSwap(swapId, kOtherSwapAmount);
  const uint64_t collected = feesCollected();
  ASSERT_TRUE(runUntil(swapId, [&] {
    return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
  }, 160)) << describe(swapId);
  EXPECT_EQ(collected + kOtherSwapAmount / 50, feesCollected());
}

TEST_F(SwapNoteScenario, M6TheEpochCounterTakesTheFeeAsAnyFeePayment) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'c');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_CTR_LOCKED; }, 80))
      << describe(swapId);
  const Crypto::SecretKey secret = record(bob, swapId).params().adaptorSecret;
  const Transaction fee = feeTransactionFrom(bob, swapId, &secret);
  EXPECT_TRUE(fee.outputs.empty());
  while (height() % parameters::TESTNET_EPOCH_DURATION_BLOCKS != 2) mine(1);
  const auto epochFees = [&] { return core_().get_blockchain_storage().getCurrentEpochAuntPolFees(); };
  const uint64_t open = epochFees();
  const uint64_t closed = feesCollected();
  ASSERT_TRUE(submit(fee));
  ASSERT_TRUE(waitFor([&] {
    mine(1);
    return epochFees() != open;
  }));
  EXPECT_EQ(open + swapProtocolFee(kSwapAmount), epochFees());
  mine(parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  EXPECT_EQ(closed + open + swapProtocolFee(kSwapAmount), feesCollected());
}

TEST_F(SwapNoteScenario, M7TheBuyerSendsTheFeeAloneAndStaysOpenUntilItIsDeep) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'b');
  createSwap(swapId);
  const uint64_t collected = feesCollected();
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; }, 120)) << describe(swapId);
  SwapDaemonTestAccess::silence(*bob.daemon);
  untilTheBuyerClaims(swapId);
  const uint32_t known_ = height();
  tick(alice, swapId);
  const uint32_t due = record(alice, swapId).params().noteEscrow.notes.back().spendDueHeight;
  EXPECT_GT(due, known_);
  EXPECT_LE(due, known_ + SWAP_FEE_SEND_WINDOW_BLOCKS + 1);
  const auto delay = [&](uint32_t until) {
    edit(alice, swapId, [&](SwapParams& params) {
      for (NoteEscrowNote& entry : params.noteEscrow.notes) {
        if (entry.fee) entry.spendDueHeight = until;
      }
    });
  };
  delay(height() + 60);
  for (int i = 0; i < 30; ++i) {
    tick(alice, swapId);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(alice, swapId)) << "closed before the fee was sent";
  EXPECT_EQ(collected, feesCollected());
  delay(height());
  tick(alice, swapId);
  EXPECT_TRUE(waitFor([&] {
    mine(1);
    return feesCollected() != collected;
  }));
  EXPECT_EQ(collected + swapProtocolFee(kSwapAmount), feesCollected());
  tick(alice, swapId);
  EXPECT_EQ(SwapState::ADAPTOR_SECRET_REVEALED, state(alice, swapId)) << "closed on a shallow fee";
  mine(10);
  tick(alice, swapId);
  EXPECT_EQ(SwapState::ADAPTOR_XFG_SPENT, state(alice, swapId));
}

TEST(SupersededRefunds, TheNewestAreKeptAndNoneTwice) {
  NoteEscrowRecord record;
  for (size_t i = 0; i < MAX_SUPERSEDED_REFUNDS + 5; ++i) {
    rememberSupersededRefund(record, std::to_string(i));
    rememberSupersededRefund(record, std::to_string(i));
  }
  rememberSupersededRefund(record, "");
  ASSERT_EQ(MAX_SUPERSEDED_REFUNDS, record.supersededRefundTxIds.size());
  EXPECT_EQ("5", record.supersededRefundTxIds.front());
  EXPECT_EQ(std::to_string(MAX_SUPERSEDED_REFUNDS + 4), record.supersededRefundTxIds.back());
}

TEST(RingLimit, APeerRingIsAsLargeAsTheNodeAcceptsAndNoLarger) {
  for (size_t members : {static_cast<size_t>(parameters::MAX_TX_MIXIN_SIZE + 1),
                         static_cast<size_t>(parameters::MAX_TX_MIXIN_SIZE + 2)}) {
    PeerMessage message;
    message.type = PeerMessageType::NOTE_RINGS;
    message.swapId = std::string(64, '9');
    message.noteRings.globalIndices.emplace_back();
    message.noteRings.ringKeys.emplace_back();
    message.noteRings.realIndices.push_back(0);
    for (size_t i = 0; i < members; ++i) {
      Crypto::PublicKey key;
      Crypto::SecretKey secret;
      Crypto::generate_keys(key, secret);
      message.noteRings.globalIndices.back().push_back(static_cast<uint32_t>(i));
      message.noteRings.ringKeys.back().push_back(key);
    }
    PeerMessage received;
    EXPECT_EQ(members == parameters::MAX_TX_MIXIN_SIZE + 1,
              deserializePeerMessage(serializePeerMessage(message), received))
        << members;
  }
}

// A side whose node tells it that everything is spendable, or one whose node
// says nothing about it: how the other side's hostile or old software behaves.
class RingSoundness : public SwapNoteScenario {
protected:
  struct Lock {
    const char* name;
    uint64_t unlockTime;
  };

  void proxyNode(Party& party, const std::string& from, const std::string& to) {
    proxyNode(party, [from, to](std::string& body) {
      for (size_t at = body.find(from); at != std::string::npos; at = body.find(from, at + to.size()))
        body.replace(at, from.size(), to);
    });
  }

  // From the moment `lying` is set the node reports the output `key` as locked.
  void lockLater(Party& party, const Crypto::PublicKey& key) {
    const std::string hex = Common::podToHex(key);
    proxyNode(party, [this, hex](std::string& body) {
      const std::string unlocked = "\"unlocked\":true";
      const size_t at = lying ? body.find(hex) : std::string::npos;
      const size_t flag = at == std::string::npos ? at : body.find(unlocked, at);
      if (flag == std::string::npos) return;
      body.replace(flag, unlocked.size(), "\"unlocked\":false");
      ++lied;
    });
  }

  void proxyNode(Party& party, const std::function<void(std::string&)>& rewrite) {
    proxy.reset(new httplib::Server());
    proxy->Post(".*", [rewrite](const httplib::Request& request, httplib::Response& response) {
      httplib::Client node("127.0.0.1", kRpcPort);
      node.set_read_timeout(60, 0);
      const auto answer = node.Post(request.path, request.body, "application/json");
      if (!answer) {
        response.status = 500;
        return;
      }
      std::string body = answer->body;
      rewrite(body);
      response.status = answer->status;
      response.set_content(body, "application/json");
    });
    ASSERT_TRUE(proxy->bind_to_port("127.0.0.1", kFirstPort + 40));
    proxyThread = std::thread([this] { proxy->listen_after_bind(); });
    party.nodePort = kFirstPort + 40;
    restart(party);
  }

  void TearDown() override {
    SwapNoteScenario::TearDown();
    if (proxy) {
      proxy->stop();
      proxyThread.join();
    }
  }

  // An output of `amount` that no transaction can spend for now.
  void lockedOutput(uint64_t amount, uint64_t unlockTime, uint32_t& index, Crypto::PublicKey& key) {
    WalletLegacyTransaction sent;
    for (int attempt = 0; attempt < 5 && !HasFatalFailure(); ++attempt) {
      Crypto::SecretKey secret;
      std::vector<WalletLegacyTransfer> transfers{{minerAddress, static_cast<int64_t>(amount)}};
      const TransactionId id =
          miner->wallet.sendTransaction(secret, transfers, currency.minimumFee(), "", kRingMinimum, unlockTime);
      ASSERT_TRUE(waitFor([&] {
        return miner->wallet.getTransaction(id, sent) && sent.state != WalletLegacyTransactionState::Sending;
      }));
      if (sent.state == WalletLegacyTransactionState::Active) break;
      mine(10);
    }
    ASSERT_EQ(WalletLegacyTransactionState::Active, sent.state);
    mine(6);
    Transaction locked;
    ASSERT_TRUE(core_().getTransaction(sent.hash, locked, false));
    ASSERT_EQ(unlockTime, locked.unlockTime);
    std::vector<uint32_t> indexes;
    ASSERT_TRUE(core_().get_tx_outputs_gindexs(sent.hash, indexes));
    for (size_t i = 0; i < locked.outputs.size(); ++i) {
      if (locked.outputs[i].amount != amount) continue;
      index = indexes[i];
      key = boost::get<KeyOutput>(locked.outputs[i].target).key;
    }
  }

  // The buyer's first fee ring replaced by `members` (which keeps the real note).
  void proposeFeeRing(const std::string& swapId,
                      const std::function<void(std::map<uint32_t, Crypto::PublicKey>&, const NoteEscrowNote&)>& change) {
    bool agreed = false;
    for (int i = 0; i < 60 && !agreed; ++i) {
      tick(bob, swapId);
      tick(alice, swapId);
      const SwapParams params = record(alice, swapId).params();
      agreed = !params.noteEscrow.notes.empty() && params.noteEscrow.notes.back().ringAgreed;
      if (!agreed) mine(1);
    }
    ASSERT_TRUE(agreed) << describe(swapId);
    edit(alice, swapId, [&](SwapParams& params) {
      NoteEscrowNote& entry = params.noteEscrow.notes.back();
      ASSERT_TRUE(entry.fee);
      std::map<uint32_t, Crypto::PublicKey> members;
      for (size_t i = 0; i < entry.ring.keys.size(); ++i) members[entry.ring.globalIndices[i]] = entry.ring.keys[i];
      change(members, entry);
      SwapNoteRingMembers ring;
      for (const auto& member : members) {
        if (member.first == entry.note.globalIndex) ring.realIndex = ring.keys.size();
        ring.globalIndices.push_back(member.first);
        ring.keys.push_back(member.second);
      }
      entry.ring = ring;
    });
  }

  void expectFeeCreditedOrRefunded(const std::string& swapId, uint64_t before, uint64_t collected) {
    runUntil(swapId, [&] { return chain.claimCalls == 1; }, 50);
    for (int i = 0; i < 40; ++i) turn(swapId);
    const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
    if (height() < refundHeight) mine(refundHeight - height());
    for (int i = 0; i < 30 && !record(bob, swapId).isTerminal(); ++i) turn(swapId);
    mine(12);
    if (chain.claimCalls != 0) {
      EXPECT_EQ(collected + swapProtocolFee(kSwapAmount), feesCollected()) << "completed without paying the fee";
      return;
    }
    EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
    expectNoFeeAndAllReturned(swapId, before, collected);
  }

  void buyerPlantsALockedMember(const std::string& swapId, uint64_t unlockTime) {
    createSwap(swapId);
    std::vector<uint64_t> feeAmounts;
    ASSERT_TRUE(planSwapFeeNotes(swapProtocolFee(kSwapAmount), currency.minimumFee(), feeAmounts));
    uint32_t index = 0;
    Crypto::PublicKey key;
    lockedOutput(feeAmounts.back(), unlockTime, index, key);
    ASSERT_FALSE(HasFatalFailure());
    proxyNode(alice, "\"unlocked\":false", "\"unlocked\":true");
    const uint64_t before = balance(*bob.wallet);
    const uint64_t collected = feesCollected();
    proposeFeeRing(swapId, [&](std::map<uint32_t, Crypto::PublicKey>& members, const NoteEscrowNote& entry) {
      ASSERT_EQ(feeAmounts.back(), entry.note.terms.amount);
      for (auto it = members.begin(); it != members.end(); ++it) {
        if (it->first == entry.note.globalIndex) continue;
        members.erase(it);
        break;
      }
      members[index] = key;
    });
    ASSERT_FALSE(HasFatalFailure());
    expectFeeCreditedOrRefunded(swapId, before, collected);
    EXPECT_EQ(0u, chain.claimCalls);
    EXPECT_FALSE(record(alice, swapId).params().noteEscrow.notes.back().peerResponseReceived)
        << "the seller signed a ring that cannot be spent";
  }

  Crypto::PublicKey feeNoteKey(const std::string& swapId) {
    for (int i = 0; i < 40; ++i) {
      const SwapParams params = record(alice, swapId).params();
      if (!params.noteEscrow.notes.empty() && params.noteEscrow.notes.back().ringAgreed)
        return params.noteEscrow.notes.back().note.key;
      tick(bob, swapId);
      tick(alice, swapId);
      mine(1);
    }
    ADD_FAILURE() << "no rings were agreed: " << describe(swapId);
    return {};
  }

  // From the moment `lying` is set the node answers a zero key for the output `key`.
  void zeroLater(Party& party, const Crypto::PublicKey& key) {
    const std::string hex = Common::podToHex(key);
    proxyNode(party, [this, hex](std::string& body) {
      const size_t at = lying && body.find("\"unlocked\":") != std::string::npos ? body.find(hex) : std::string::npos;
      if (at == std::string::npos) return;
      body.replace(at, hex.size(), hex.size(), '0');
      ++lied;
    });
  }

  void oneBadAnswerStillCompletes(const std::string& swapId, bool absent) {
    createSwap(swapId);
    const Crypto::PublicKey key = feeNoteKey(swapId);
    ASSERT_FALSE(HasNonfatalFailure());
    absent ? zeroLater(bob, key) : lockLater(bob, key);
    lying = true;
    for (int i = 0; i < 40 && lied == 0; ++i) {
      tick(alice, swapId);
      tick(bob, swapId);
    }
    ASSERT_NE(0, lied) << describe(swapId);
    lying = false;
    EXPECT_FALSE(record(bob, swapId).params().noteEscrow.cooperativeRefundRequested);
    ASSERT_TRUE(runUntil(swapId, [&] {
      return state(alice, swapId) == SwapState::ADAPTOR_XFG_SPENT && state(bob, swapId) == SwapState::ADAPTOR_XFG_SPENT;
    }, 160)) << describe(swapId);
  }

  void aStandingBadAnswerEndsInARefund(const std::string& swapId, bool absent) {
    createSwap(swapId);
    const uint64_t before = balance(*bob.wallet);
    const uint64_t collected = feesCollected();
    const Crypto::PublicKey key = feeNoteKey(swapId);
    ASSERT_FALSE(HasNonfatalFailure());
    absent ? zeroLater(bob, key) : lockLater(bob, key);
    lying = true;
    for (int i = 0; i < 40 && lied < 3; ++i) {
      tick(alice, swapId);
      tick(bob, swapId);
    }
    ASSERT_LE(3, lied) << describe(swapId);
    EXPECT_FALSE(record(bob, swapId).params().noteEscrow.cooperativeRefundRequested) << "no block has passed";
    for (int i = 0; i < 10 && !record(bob, swapId).params().noteEscrow.cooperativeRefundRequested; ++i) turn(swapId);
    EXPECT_TRUE(record(bob, swapId).params().noteEscrow.cooperativeRefundRequested);
    EXPECT_FALSE(sellerSigned(swapId));
    // The node's answer stands, so no cooperative refund is signed either.
    const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
    if (height() < refundHeight) mine(refundHeight - height());
    runUntil(swapId, [&] { return record(bob, swapId).isTerminal(); });
    EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
    EXPECT_EQ(0u, chain.lockCalls);
    mine(12);
    expectNoFeeAndAllReturned(swapId, before, collected);
  }

  // True once the seller has been given the buyer's presignatures.
  bool sellerHasPresignatures(const std::string& swapId) {
    const SwapParams params = record(bob, swapId).params();
    return !params.noteEscrow.notes.empty() && params.noteEscrow.notes.back().peerResponseReceived;
  }

  bool sellerSigned(const std::string& swapId) {
    for (const NoteEscrowNote& entry : allNotesOf(alice, swapId)) {
      if (entry.peerResponseReceived) return true;
    }
    return false;
  }

  std::unique_ptr<httplib::Server> proxy;
  std::thread proxyThread;
  std::atomic<bool> lying{false};
  std::atomic<int> lied{0};
};

TEST_F(RingSoundness, ABuyersHeightLockedRingMemberEndsInARefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  buyerPlantsALockedMember(std::string(64, '1'), height() + 900);
}

TEST_F(RingSoundness, ABuyersTimeLockedRingMemberEndsInARefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  buyerPlantsALockedMember(std::string(64, '2'), static_cast<uint64_t>(time(nullptr)) + 30 * 86400);
}

TEST_F(RingSoundness, ABuyersRingOverTheMixinLimitEndsInARefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '3');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  proposeFeeRing(swapId, [&](std::map<uint32_t, Crypto::PublicKey>& members, const NoteEscrowNote& entry) {
    std::vector<RandomOutputEntry> more;
    ASSERT_TRUE(SwapDaemonTestAccess::rpc(*alice.daemon).getRandomOutputs(entry.note.terms.amount, 100, more));
    for (const auto& member : more) {
      if (members.size() < parameters::MAX_TX_MIXIN_SIZE + 2) members[static_cast<uint32_t>(member.globalIndex)] = member.outKey;
    }
    ASSERT_EQ(parameters::MAX_TX_MIXIN_SIZE + 2, members.size()) << "not enough outputs for the probe";
  });
  ASSERT_FALSE(HasFatalFailure());
  expectFeeCreditedOrRefunded(swapId, before, collected);
}

// The seller's own fee notes locked, so that the fee could never be sent: the
// buyer locks nothing against them.
TEST_F(RingSoundness, ASellerWhoTimeLocksTheFeeNotesGetsNoCounterpartyLock) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '4');
  createSwap(swapId);
  const uint64_t collected = feesCollected();
  for (int i = 0; i < 8 && record(bob, swapId).params().noteEscrow.notes.empty(); ++i) turn(swapId);
  ASSERT_EQ(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight);
  edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = height() - 1; });
  std::vector<std::pair<std::string, uint64_t>> destinations;
  edit(bob, swapId, [&](SwapParams& params) {
    const Currency* parser = &currency;
    NoteSwapSession session(params, [parser](const std::string& text, AccountPublicAddress& address) {
      return parser->parseAccountAddressString(text, address);
    });
    destinations = session.fundingDestinations(true);
  });
  ASSERT_FALSE(destinations.empty());
  WalletLegacyTransaction sent;
  for (int attempt = 0; attempt < 5 && !HasFatalFailure(); ++attempt) {
    const TransactionId id = WalletLegacyTestAccess::sendLockedSwapNotes(
        bob.wallet->wallet, destinations, currency.minimumFee(), parameters::MIN_TX_MIXIN_SIZE, height() + 900);
    ASSERT_TRUE(waitFor([&] {
      return bob.wallet->wallet.getTransaction(id, sent) && sent.state != WalletLegacyTransactionState::Sending;
    }));
    if (sent.state == WalletLegacyTransactionState::Active) break;
    mine(10);
  }
  ASSERT_EQ(WalletLegacyTransactionState::Active, sent.state);
  runUntil(swapId, [&] { return chain.lockCalls != 0; }, 50);
  EXPECT_EQ(0u, chain.lockCalls) << describe(swapId);
  EXPECT_EQ(sent.hash, record(bob, swapId).params().noteEscrow.feeFundingTxHash);
  Transaction funding;
  ASSERT_TRUE(core_().getTransaction(sent.hash, funding, false));
  EXPECT_GT(funding.unlockTime, height());
  EXPECT_EQ(collected, feesCollected());
}

TEST_F(RingSoundness, ARingMemberFoundLockedBeforeTheLockStopsIt) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '5');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  const Crypto::PublicKey key = feeNoteKey(swapId);
  ASSERT_FALSE(HasNonfatalFailure());
  for (int i = 0; i < 40 && state(alice, swapId) != SwapState::ADAPTOR_PRESIGS_READY; ++i) turn(swapId);
  ASSERT_EQ(SwapState::ADAPTOR_PRESIGS_READY, state(alice, swapId)) << describe(swapId);
  ASSERT_EQ(0u, chain.lockCalls);
  lockLater(alice, key);
  lying = true;
  expectFeeCreditedOrRefunded(swapId, before, collected);
  EXPECT_EQ(0u, chain.lockCalls);
  EXPECT_TRUE(record(alice, swapId).params().noteEscrow.abandoned);
}

TEST_F(RingSoundness, ARingMemberFoundLockedAfterSigningIsNotClaimedAgainst) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, '6');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  const Crypto::PublicKey key = feeNoteKey(swapId);
  ASSERT_FALSE(HasNonfatalFailure());
  lockLater(bob, key);
  for (int i = 0; i < 60 && chain.lockCalls == 0; ++i) {
    tick(alice, swapId);
    if (chain.lockCalls == 0) tick(bob, swapId);
    mine(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }
  ASSERT_EQ(1u, chain.lockCalls) << describe(swapId);
  ASSERT_EQ(0u, chain.claimCalls);
  lying = true;
  expectFeeCreditedOrRefunded(swapId, before, collected);
  EXPECT_EQ(0u, chain.claimCalls);
}

TEST_F(RingSoundness, OneStaleLockedAnswerIsAskedAgainAndTheSwapCompletes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  oneBadAnswerStillCompletes(std::string(64, '7'), false);
}

TEST_F(RingSoundness, AMemberStillLockedThreeBlocksLaterEndsInARefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  aStandingBadAnswerEndsInARefund(std::string(64, '8'), false);
}

TEST_F(RingSoundness, OneZeroKeyAnswerIsAskedAgainAndTheSwapCompletes) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  oneBadAnswerStillCompletes(std::string(64, 'c'), true);
}

TEST_F(RingSoundness, AMemberStillAbsentThreeBlocksLaterEndsInARefund) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  aStandingBadAnswerEndsInARefund(std::string(64, 'f'), true);
}

TEST_F(RingSoundness, AMemberWhoseKeyIsNotTheChainsEndsTheSwapAtOnce) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'b');
  createSwap(swapId);
  proposeFeeRing(swapId, [&](std::map<uint32_t, Crypto::PublicKey>& members, const NoteEscrowNote& entry) {
    for (auto& member : members) {
      if (member.first == entry.note.globalIndex) continue;
      AccountPublicAddress other;
      ASSERT_TRUE(currency.parseAccountAddressString(minerAddress, other));
      member.second = other.spendPublicKey;
      break;
    }
  });
  ASSERT_FALSE(HasFatalFailure());
  // The buyer signs first, so it is the buyer that meets the member.
  for (int i = 0; i < 30 && !record(alice, swapId).params().noteEscrow.abandoned; ++i) {
    tick(alice, swapId);
    tick(bob, swapId);
  }
  EXPECT_TRUE(record(alice, swapId).params().noteEscrow.abandoned) << describe(swapId);
  EXPECT_FALSE(sellerSigned(swapId));
  EXPECT_EQ(0u, chain.lockCalls);
}

TEST_F(RingSoundness, RingsThatCannotBeCheckedAreNotSigned) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  std::atomic<int> mode{1};
  // The check of a ring asks for several outputs; the start-up question for one.
  proxyNode(bob, [&mode](std::string& body) {
    const std::string unlocked = "\"unlocked\":";
    const size_t first = body.find(unlocked);
    if (mode == 0 || first == std::string::npos || body.find(unlocked, first + 1) == std::string::npos) return;
    if (mode == 1) {
      body = "{}";
      return;
    }
    for (size_t at = first; at != std::string::npos; at = body.find(unlocked, at))
      body.replace(at, unlocked.size(), "\"ignored\":");
  });
  const std::string swapId(64, '9');
  createSwap(swapId);
  for (const int answer : {1, 2}) {
    mode = answer;
    for (int i = 0; i < 40 && !sellerHasPresignatures(swapId); ++i) turn(swapId);
    ASSERT_TRUE(sellerHasPresignatures(swapId)) << describe(swapId);
    for (int i = 0; i < 6 && !sellerSigned(swapId); ++i) turn(swapId);
    ASSERT_FALSE(sellerSigned(swapId)) << "signed with mode " << answer;
  }
  EXPECT_FALSE(record(bob, swapId).params().noteEscrow.cooperativeRefundRequested);
  mode = 0;
  ASSERT_TRUE(runUntil(swapId, [&] { return chain.claimCalls == 1; }, 120)) << describe(swapId);
}

// A reorganisation puts the fee funding back in the pool and no further.
TEST_F(SwapNoteScenario, D4AFeeFundingOnlyInThePoolIsNotRefunded) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'e');
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_ESCROW_FUNDED; }))
      << describe(swapId);
  const SwapParams funded = record(bob, swapId).params();
  Crypto::Hash blockId;
  uint32_t escrowAt = 0, feeAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(funded.escrowTxHash, blockId, escrowAt));
  ASSERT_TRUE(core_().getBlockContainingTx(funded.noteEscrow.feeFundingTxHash, blockId, feeAt));
  ASSERT_TRUE(core_().rollback_chain_to(std::min(escrowAt, feeAt) - 1));
  Transaction lost;
  size_t lostSize = 0;
  uint64_t lostFee = 0;
  ASSERT_TRUE((core_().*memberOf(NodePool())).take_tx(funded.noteEscrow.feeFundingTxHash, lost, lostSize, lostFee));
  mine(3);
  if (height() < funded.xfgTimeoutHeight) mine(funded.xfgTimeoutHeight - height());
  ASSERT_TRUE(submit(lost));
  tick(bob, swapId);
  size_t escrowNotes = 0;
  for (const NoteEscrowNote& entry : allNotesOf(bob, swapId)) escrowNotes += !entry.fee;
  EXPECT_EQ(escrowNotes, savedRefundInputs(swapId)) << "the refund spends a note that is not on the chain";
}

TEST_F(RingSoundness, ANodeThatDoesNotReportLocksStartsNoSwap) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  EXPECT_EQ("", SwapDaemonTestAccess::newSwapRefusal(*bob.daemon));
  proxyNode(bob, "\"unlocked\":", "\"ignored\":");
  EXPECT_NE(std::string::npos, SwapDaemonTestAccess::newSwapRefusal(*bob.daemon).find("locked"));
}

// The fee funding gone while the escrow funding stays, or never what was asked.
TEST_F(RingSoundness, D1AFeeFundingLostInAReorgStopsTheBuyer) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'd');
  createSwap(swapId);
  const uint64_t before = balance(*bob.wallet);
  const uint64_t collected = feesCollected();
  ASSERT_TRUE(runUntil(swapId, [&] { return state(alice, swapId) == SwapState::ADAPTOR_ESCROW_FUNDED; }))
      << describe(swapId);
  const SwapParams funded = record(bob, swapId).params();
  Crypto::Hash blockId;
  uint32_t escrowAt = 0, feeAt = 0;
  ASSERT_TRUE(core_().getBlockContainingTx(funded.escrowTxHash, blockId, escrowAt));
  ASSERT_TRUE(core_().getBlockContainingTx(funded.noteEscrow.feeFundingTxHash, blockId, feeAt));
  ASSERT_TRUE(core_().rollback_chain_to(std::min(escrowAt, feeAt) - 1));
  Transaction lost;
  size_t lostSize = 0;
  uint64_t lostFee = 0;
  ASSERT_TRUE((core_().*memberOf(NodePool())).take_tx(funded.noteEscrow.feeFundingTxHash, lost, lostSize, lostFee));
  mine(3);
  ASSERT_TRUE(core_().getBlockContainingTx(funded.escrowTxHash, blockId, escrowAt));
  ASSERT_FALSE(core_().getBlockContainingTx(funded.noteEscrow.feeFundingTxHash, blockId, feeAt));
  runUntil(swapId, [&] { return chain.lockCalls != 0; }, 40);
  EXPECT_EQ(0u, chain.lockCalls) << describe(swapId);
  if (height() < funded.xfgTimeoutHeight) mine(funded.xfgTimeoutHeight - height());
  for (int i = 0; i < 30 && !record(bob, swapId).isTerminal(); ++i) turn(swapId);
  EXPECT_EQ(0u, chain.lockCalls);
  EXPECT_EQ(collected, feesCollected());
  for (int i = 0; i < 15; ++i) turn(swapId);
  EXPECT_LE(before - balance(*bob.wallet), swapProtocolFee(kSwapAmount) + 100000u)
      << "the escrow did not come back";
  ::testing::internal::CaptureStdout();
  bob.daemon->showSwap(swapId);
  EXPECT_NE(std::string::npos, ::testing::internal::GetCapturedStdout().find(
                                   "escrow refunded, waiting for the fee funding to reappear"));
  // The search for the funding fails; the node still says the escrow notes are spent.
  proxyNode(bob, [this](std::string& body) {
    if (lying && body.find("next_height") != std::string::npos) body = "{}";
  });
  lying = true;
  ::testing::internal::CaptureStdout();
  bob.daemon->showSwap(swapId);
  const std::string unanswered = ::testing::internal::GetCapturedStdout();
  EXPECT_NE(std::string::npos, unanswered.find("Swap Details"));
  EXPECT_EQ(std::string::npos, unanswered.find("waiting for the fee funding"));
  lying = false;
  submit(lost);
  for (int i = 0; i < 40 && !record(bob, swapId).isTerminal(); ++i) turn(swapId);
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId)) << describe(swapId);
  mine(12);
  EXPECT_LE(before - balance(*bob.wallet), 60000u) << "the fee notes did not come back";
}

class BadFeeFunding : public SwapNoteScenario {
protected:
  // The seller's record names a fee funding of its own making; so does what the
  // buyer is told.
  void buyerRefuses(const std::string& swapId,
                    const std::function<void(std::vector<std::pair<std::string, uint64_t>>&)>& change) {
    createSwap(swapId);
    const uint64_t collected = feesCollected();
    for (int i = 0; i < 8 && record(bob, swapId).params().noteEscrow.notes.empty(); ++i) turn(swapId);
    ASSERT_EQ(0u, record(bob, swapId).params().noteEscrow.feeFundingIntentHeight);
    const uint32_t intent = height() - 1;
    edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingIntentHeight = intent; });
    std::vector<std::pair<std::string, uint64_t>> destinations;
    edit(bob, swapId, [&](SwapParams& params) {
      const Currency* parser = &currency;
      NoteSwapSession session(params, [parser](const std::string& text, AccountPublicAddress& address) {
        return parser->parseAccountAddressString(text, address);
      });
      destinations = session.fundingDestinations(true);
    });
    ASSERT_FALSE(destinations.empty());
    change(destinations);
    WalletLegacyTransaction sent;
    for (int attempt = 0; attempt < 5 && !HasFatalFailure(); ++attempt) {
      const TransactionId id = WalletLegacyTestAccess::sendLockedSwapNotes(
          bob.wallet->wallet, destinations, currency.minimumFee(), parameters::MIN_TX_MIXIN_SIZE, 0);
      ASSERT_TRUE(waitFor([&] {
        return bob.wallet->wallet.getTransaction(id, sent) && sent.state != WalletLegacyTransactionState::Sending;
      }));
      if (sent.state == WalletLegacyTransactionState::Active) break;
      mine(10);
    }
    ASSERT_EQ(WalletLegacyTransactionState::Active, sent.state);
    mine(1);
    edit(bob, swapId, [&](SwapParams& params) { params.noteEscrow.feeFundingTxHash = sent.hash; });
    for (int i = 0; i < 30 && isZeroHash(record(bob, swapId).params().escrowTxHash); ++i) turn(swapId);
    const Crypto::Hash escrow = record(bob, swapId).params().escrowTxHash;
    ASSERT_FALSE(isZeroHash(escrow));
    edit(alice, swapId, [&](SwapParams& params) {
      params.escrowTxHash = escrow;
      params.noteEscrow.feeFundingTxHash = sent.hash;
      params.noteEscrow.fundingIntentHeight = intent;
      params.noteEscrow.feeFundingIntentHeight = intent;
    });
    runUntil(swapId, [&] { return chain.lockCalls != 0; }, 40);
    EXPECT_EQ(0u, chain.lockCalls) << describe(swapId);
    for (const NoteEscrowNote& entry : allNotesOf(alice, swapId)) {
      EXPECT_FALSE(entry.signer.nonceConsumed) << "the buyer signed against a bad fee funding";
    }
    EXPECT_EQ(collected, feesCollected());
  }

  static bool isZeroHash(const Crypto::Hash& hash) { return hash == Crypto::Hash{}; }
};

TEST_F(BadFeeFunding, D2AFeeNoteOfAnotherAmountStopsTheBuyer) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  buyerRefuses(std::string(64, 'e'), [](std::vector<std::pair<std::string, uint64_t>>& destinations) {
    destinations.back().second = destinations.front().second;
  });
}

TEST_F(BadFeeFunding, D3FeeNotesOfAnotherOwnerStopTheBuyer) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  buyerRefuses(std::string(64, 'f'), [](std::vector<std::pair<std::string, uint64_t>>& destinations) {
    for (auto& destination : destinations) {
      Crypto::PublicKey key;
      Crypto::SecretKey secret;
      Crypto::generate_keys(key, secret);
      destination.first = Common::podToHex(key);
    }
  });
}

TEST_F(SwapNoteScenario, ASellerInOnePieceSplitsOnlyWhenToldAndStartsAfterwards) {
  constexpr uint64_t ONE_PIECE = 100000000;
  funderPieces = {ONE_PIECE};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  const std::string token(48, 't');
  Logging::LoggerGroup quiet;
  std::unique_ptr<XfgSwap::RpcServer> control[2];
  Party* parties[2] = {&bob, &alice};
  const uint16_t ports[2] = {static_cast<uint16_t>(kFirstPort + 30), static_cast<uint16_t>(kFirstPort + 31)};
  for (int i = 0; i < 2; ++i) {
    SwapDaemonTestAccess::usePrices(*parties[i]->daemon, primary, secondary);
    control[i].reset(new XfgSwap::RpcServer(*parties[i]->daemon, daemonLogger, token));
    ASSERT_TRUE(control[i]->start(ports[i]));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const auto call = [&](int side, const std::string& method, const std::string& params) {
    httplib::Client client("127.0.0.1", ports[side]);
    client.set_read_timeout(30, 0);
    const auto answer = client.Post("/", httplib::Headers{{"X-Swap-Token", token}},
                                    "{\"id\":1,\"method\":\"" + method + "\",\"params\":" + params + "}",
                                    "application/json");
    return answer ? Common::JsonValue::fromString(answer->body) : Common::JsonValue(Common::JsonValue::OBJECT);
  };
  const auto terms = [&](const std::string& role, int peer) {
    return "\"pair\":\"eth\",\"role\":\"" + role + "\",\"xfg_amount\":\"" + std::to_string(kSwapAmount) +
           "\",\"ctr_amount\":\"" + atomicAmountToString(kCounterAmount) + "\",\"peer\":\"127.0.0.1:" +
           std::to_string(parties[peer]->peerPort) + "\"";
  };
  const std::string sale = "{" + terms("bob", 1) + "}";
  const auto status = [](const Common::JsonValue& answer) {
    return answer.contains("error") && answer("error").contains("data") ? answer("error")("data")("status").getString()
                                                                        : answer.toString();
  };
  const auto untouched = [&] {
    return bob.wallet->wallet.actualBalance() == ONE_PIECE && bob.wallet->wallet.pendingBalance() == 0;
  };

  const Common::JsonValue refused = call(0, "initiate_swap", sale);
  ASSERT_EQ("needs_split", status(refused));
  EXPECT_EQ(-32010, refused("error")("code").getInteger());
  EXPECT_EQ(1, refused("error")("data")("spendable_outputs").getInteger());
  EXPECT_TRUE(SwapDaemonTestAccess::db(*bob.daemon).listSwaps().empty()) << "a refused sale was saved";
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  EXPECT_TRUE(SwapDaemonTestAccess::db(*alice.daemon).listSwaps().empty()) << "the buyer heard of a refused sale";
  EXPECT_TRUE(untouched());

  const uint64_t splitFee = static_cast<uint64_t>(refused("error")("data")("split_fee").getInteger());
  const std::string amount = "{\"xfg_amount\":\"" + std::to_string(kSwapAmount) + "\",\"max_fee\":\"";
  for (const std::string& unapproved :
       {amount + std::to_string(splitFee) + "\"}", amount + std::to_string(splitFee) + "\",\"approved\":false}",
        amount + std::to_string(splitFee - 1) + "\",\"approved\":true}"}) {
    EXPECT_TRUE(call(0, "split_swap_outputs", unapproved).contains("error")) << unapproved;
  }
  const Common::JsonValue low =
      call(0, "split_swap_outputs", amount + std::to_string(splitFee - 1) + "\",\"approved\":true}");
  ASSERT_TRUE(low.contains("error") && low("error").contains("data")) << low.toString();
  EXPECT_EQ(static_cast<int64_t>(splitFee), low("error")("data")("needed_fee").getInteger());
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  ASSERT_TRUE(untouched()) << "something was sent without approval";

  SwapDaemon::SwapFundingTotals totals;
  ASSERT_TRUE(bob.daemon->swapFundingTotals(kSwapAmount, "", totals));
  const std::string approved = amount + std::to_string(splitFee) + "\",\"approved\":true}";
  const Common::JsonValue split = call(0, "split_swap_outputs", approved);
  ASSERT_TRUE(split.contains("result")) << split.toString();
  EXPECT_LE(static_cast<uint64_t>(split("result")("fee").getInteger()), splitFee);

  const Common::JsonValue early = call(0, "initiate_swap", sale);
  ASSERT_EQ("locked", status(early));
  EXPECT_GT(early("error")("data")("wait_blocks").getInteger(), 0);
  EXPECT_TRUE(call(0, "split_swap_outputs", approved).contains("error")) << "a second split while the first confirms";

  Common::JsonValue started(Common::JsonValue::OBJECT);
  uint32_t mined = 0;
  while (mined < 8 && !started.contains("result")) {
    mine(1);
    ++mined;
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    started = call(0, "initiate_swap", sale);
    if (!started.contains("result")) EXPECT_EQ("locked", status(started)) << "after " << mined << " blocks";
  }
  ASSERT_TRUE(started.contains("result")) << started.toString();
  EXPECT_LE(mined, 4u);

  Crypto::Hash splitHash;
  ASSERT_TRUE(Common::podFromHex(split("result")("tx_hash").getString(), splitHash));
  std::list<Transaction> found;
  std::list<Crypto::Hash> missed;
  core_().getTransactions({splitHash}, found, missed);
  ASSERT_EQ(1u, found.size());
  for (const TransactionOutput& output : found.front().outputs) {
    EXPECT_NE(totals.escrow, output.amount);
    EXPECT_NE(totals.fee, output.amount);
  }

  const std::string swapId = started("result")("swap_id").getString();
  const Common::JsonValue joined = call(
      1, "initiate_swap",
      "{" + terms("alice", 0) + ",\"swap_id\":\"" + swapId + "\",\"expected_peer_pubkey\":\"" +
          started("result")("our_swap_pubkey").getString() + "\",\"xfg_timeout_height\":" +
          std::to_string(started("result")("xfg_timeout_height").getInteger()) + ",\"ctr_deadline\":" +
          std::to_string(started("result")("ctr_deadline").getInteger()) + "}");
  ASSERT_TRUE(joined.contains("result")) << joined.toString();
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  expectBothFundingsAtOnce(swapId);

  // Its outputs can fund another sale now, so there is nothing to split.
  mine(4);
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  ASSERT_TRUE(bob.daemon->checkSwapFunding(kSwapAmount, "").ready());
  const Common::JsonValue needless = call(0, "split_swap_outputs", approved);
  EXPECT_NE(std::string::npos, needless.toString().find("no split needed")) << needless.toString();
}

TEST_F(SwapNoteScenario, TheFeeFundingLeavesTheEscrowItsOutput) {
  funderPieces = {100000000, 100000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId(64, 'e');
  createSwap(swapId);
  expectBothFundingsAtOnce(swapId);
}

TEST_F(SwapNoteScenario, NoSaleStartsOnOutputsThatCannotFundItOrOnASilentWallet) {
  funderPieces = {100000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  SwapDaemon::SwapFundingTotals alone, beside;
  ASSERT_TRUE(bob.daemon->swapFundingTotals(kSwapAmount, "", alone));
  const std::string swapId(64, 'f');
  createSwap(swapId);
  ASSERT_TRUE(bob.daemon->swapFundingTotals(kSwapAmount, "", beside));
  EXPECT_EQ(alone.escrow * 2, beside.escrow) << "a saved sale's funding is not counted";
  EXPECT_EQ(alone.fee * 2, beside.fee);
  ASSERT_TRUE(bob.daemon->swapFundingTotals(kSwapAmount, swapId, beside));
  EXPECT_EQ(alone.escrow, beside.escrow);
  createSwap(std::string(64, 'd'), kSwapAmount, height());
  ASSERT_TRUE(bob.daemon->swapFundingTotals(kSwapAmount, swapId, beside));
  EXPECT_EQ(alone.escrow, beside.escrow) << "a sale past its refund height is still counted";

  const std::string counted = bob.daemon->checkSwapFunding(kSwapAmount, "").refusal;
  EXPECT_NE(std::string::npos, counted.find("saved sales, not yet funded: " + swapId)) << counted;
  EXPECT_EQ(std::string::npos, counted.find(std::string(64, 'd'))) << "a sale past its refund height is named";

  const SwapDaemon::AcceptResult accepted = bob.daemon->accept(swapId);
  EXPECT_FALSE(accepted.success);
  ASSERT_TRUE(accepted.funding.has_value()) << accepted.warning;
  EXPECT_EQ(CryptoNote::SwapFundingStatus::NeedsSplit, accepted.funding->report.status);
  EXPECT_FALSE(bob.daemon->offerCanBeFunded(kSwapAmount));

  // A swap that is saved all the same sends no fee funding that would strand its escrow.
  for (int i = 0; i < 8; ++i) {
    tick(alice, swapId);
    tick(bob, swapId);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  EXPECT_TRUE(record(bob, swapId).params().noteEscrow.feeFundingTxHash == Crypto::Hash{}) << describe(swapId);
  EXPECT_EQ(100000000u, bob.wallet->wallet.actualBalance());
  EXPECT_EQ(0u, bob.wallet->wallet.pendingBalance());

  bob.walletRpc.reset();
  const SwapDaemon::SwapFundingState silent = bob.daemon->checkSwapFunding(kSwapAmount, "");
  EXPECT_FALSE(silent.ready());
  EXPECT_FALSE(silent.answered);
  EXPECT_NE(std::string::npos, silent.refusal.find("did not answer")) << silent.refusal;
}

// The wallet refuses the fee --approve-split covers: the command says what is
// needed and how to approve it, and asks the wallet no second time.
TEST_F(SwapNoteScenario, TheCommandNeverRaisesASplitFeeItWasNotShown) {
  funderPieces = {100000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string sale(64, '7');
  createSwap(sale);
  std::atomic<int> splits{0};
  httplib::Server dear;
  dear.Post(".*", [&](const httplib::Request& request, httplib::Response& response) {
    if (request.body.find("\"method\":\"split_for_swap\"") != std::string::npos) {
      ++splits;
      response.set_content("{\"jsonrpc\":\"2.0\",\"id\":0,\"error\":{\"code\":-6,\"message\":\"above max_fee\","
                           "\"data\":{\"needed_fee\":90000000}}}", "application/json");
      return;
    }
    httplib::Client wallet("127.0.0.1", bob.walletPort);
    httplib::Headers headers;
    if (request.has_header("Authorization")) headers.emplace("Authorization", request.get_header_value("Authorization"));
    const auto answer = wallet.Post(request.path, headers, request.body, "application/json");
    response.status = answer ? answer->status : 500;
    if (answer) response.set_content(answer->body, "application/json");
  });
  const uint16_t dearPort = kFirstPort + 42;
  ASSERT_TRUE(dear.bind_to_port("127.0.0.1", dearPort));
  std::thread serving([&] { dear.listen_after_bind(); });
  const pid_t command = startCommand({"--wallet-rpc-port", std::to_string(dearPort), "--wallet-rpc-user", kRpcUser},
                                     {"split-outputs", sale, "--approve-split"});
  int status = 0;
  ::waitpid(command, &status, 0);
  dear.stop();
  serving.join();
  EXPECT_EQ(1, splits.load()) << commandOutput();
  EXPECT_NE(std::string::npos, commandOutput().find("needs a network fee of")) << commandOutput();
  EXPECT_NE(std::string::npos, commandOutput().find("xfg-swapd split-outputs " + sale)) << commandOutput();
}

TEST_F(SwapNoteScenario, ASellersAcceptWaitsForTheSplitAndSaysNothingToThePeerBeforeIt) {
  funderPieces = {100000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  for (Party* party : {&alice, &bob}) SwapDaemonTestAccess::usePrices(*party->daemon, primary, secondary);
  const std::string sale(64, '5');
  createSwap(sale);
  const Crypto::PublicKey buyer = record(alice, sale).params().ourSwapPubKey;
  edit(bob, sale, [&](SwapParams& params) { params.peerSwapPubKey = buyer; });
  // The buyer's end of the wire, to see whether anything at all arrives.
  SwapDaemonTestAccess::silence(*alice.daemon);
  std::atomic<size_t> received{0};
  SwapP2P buyerEnd(alice.peerPort, "127.0.0.1", SwapDaemonTestAccess::logger(*alice.daemon));
  buyerEnd.setMessageCallback([&](const SwapMessage&) { ++received; });
  ASSERT_TRUE(buyerEnd.start());
  const auto peerHeard = [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    return received.load() != 0;
  };
  const auto saved = [&] {
    std::ifstream file(bob.dataDir + "/swaps/" + sale + ".json", std::ios::binary);
    std::ostringstream bytes;
    bytes << file.rdbuf();
    return bytes.str();
  };
  const std::string before = saved();
  ASSERT_FALSE(before.empty());

  const SwapDaemon::AcceptResult refused = bob.daemon->accept(sale);
  EXPECT_FALSE(refused.success);
  ASSERT_TRUE(refused.funding.has_value()) << refused.warning;
  EXPECT_EQ(CryptoNote::SwapFundingStatus::NeedsSplit, refused.funding->report.status);
  EXPECT_TRUE(before == saved()) << "a refused accept changed the record";
  EXPECT_FALSE(peerHeard()) << "the buyer heard of a refused accept";
  EXPECT_EQ(100000000u, bob.wallet->wallet.actualBalance());
  EXPECT_EQ(0u, bob.wallet->wallet.pendingBalance());

  std::string txHash, error;
  uint64_t fee = 0;
  ASSERT_TRUE(bob.daemon->splitSwapOutputs(kSwapAmount, sale, refused.funding->report.splitFee, txHash, fee, error)) << error;
  mine(4);
  ASSERT_TRUE(waitFor([&] { return bob.daemon->checkSwapFunding(kSwapAmount, sale).ready(); }));

  const SwapDaemon::AcceptResult accepted = bob.daemon->accept(sale);
  EXPECT_TRUE(accepted.success) << accepted.warning;
  EXPECT_TRUE(peerHeard());
  buyerEnd.stop();
}

TEST_F(SwapNoteScenario, AWalletWithoutTheFundingMethodsStartsNoSale) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  httplib::Server oldWallet;
  std::mutex askedMutex;
  std::vector<std::string> asked;
  oldWallet.Post(".*", [&](const httplib::Request& request, httplib::Response& response) {
    {
      std::lock_guard<std::mutex> lock(askedMutex);
      asked.push_back(Common::JsonValue::fromString(request.body)("method").getString());
    }
    response.set_content("{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}",
                         "application/json");
  });
  const uint16_t port = kFirstPort + 32;
  std::thread serving([&] { oldWallet.listen("127.0.0.1", port); });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  bob.daemon->setWalletRpc("127.0.0.1", port, kRpcUser, kRpcPassword);

  SwapParams offer;
  offer.pair = SwapPair::ETH;
  offer.role = SwapRole::BOB;
  offer.xfgAmount = kSwapAmount;
  offer.ctrAmount = kCounterAmount;
  offer.ctrAddress = "0x0000000000000000000000000000000000000001";
  Crypto::generate_keys(offer.ourSwapPubKey, offer.ourSwapSecKey);
  SwapDaemon::SwapFundingState funding;
  EXPECT_FALSE(bob.daemon->initiate(offer, &funding));
  EXPECT_FALSE(funding.answered);
  EXPECT_NE(std::string::npos, funding.refusal.find("up to date")) << funding.refusal;
  EXPECT_TRUE(SwapDaemonTestAccess::db(*bob.daemon).listSwaps().empty());
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  EXPECT_TRUE(SwapDaemonTestAccess::db(*alice.daemon).listSwaps().empty());

  std::string txHash, error;
  uint64_t fee = 0;
  EXPECT_FALSE(bob.daemon->splitSwapOutputs(kSwapAmount, "", 1000000, txHash, fee, error));
  EXPECT_NE(std::string::npos, error.find("update the wallet")) << error;
  EXPECT_TRUE(txHash.empty());

  oldWallet.stop();
  serving.join();
  EXPECT_EQ((std::vector<std::string>{"swap_funding_check", "split_for_swap"}), asked);
}

}  // namespace

// The sale the split is for counts once, so a wallet that can fund exactly it is split.
TEST_F(SwapNoteScenario, ASavedSaleIsSplitForAndThenFunded) {
  funderPieces = {3000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string sale(64, '5');
  createSwap(sale);
  const SwapDaemon::AcceptResult refused = bob.daemon->accept(sale);
  ASSERT_TRUE(refused.funding.has_value()) << refused.warning;
  ASSERT_EQ(CryptoNote::SwapFundingStatus::NeedsSplit, refused.funding->report.status);
  EXPECT_EQ(sale, refused.funding->swapId);

  testing::internal::CaptureStdout();
  for (int i = 0; i < 12; ++i) {
    tick(alice, sale);
    tick(bob, sale);
  }
  const std::string log = testing::internal::GetCapturedStdout();
  const std::string command = "xfg-swapd split-outputs " + sale;
  EXPECT_NE(std::string::npos, log.find(command)) << log;
  EXPECT_EQ(log.find(command), log.rfind(command)) << "the same reason was logged again";

  std::string txHash, error;
  uint64_t fee = 0;
  ASSERT_TRUE(bob.daemon->splitSwapOutputs(kSwapAmount, sale, refused.funding->report.splitFee, txHash, fee, error))
      << error;
  mine(4);
  ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.pendingBalance() == 0; }));
  expectBothFundingsAtOnce(sale);
}

// Anyone can send a seller an output that opens in years, by height or by time.
TEST_F(SwapNoteScenario, AnOutputLockedFarAheadByItsSenderHoldsNothingUp) {
  funderPieces = {100000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  for (const uint64_t unlockTime : {uint64_t{400000000}, static_cast<uint64_t>(time(nullptr)) + 100000000}) {
    Crypto::SecretKey secret;
    std::vector<WalletLegacyTransfer> gift{{bob.wallet->wallet.getAddress(), 300000}};
    const TransactionId id =
        miner->wallet.sendTransaction(secret, gift, currency.minimumFee(), "", kRingMinimum, unlockTime);
    WalletLegacyTransaction sent;
    ASSERT_TRUE(waitFor([&] {
      return miner->wallet.getTransaction(id, sent) && sent.state != WalletLegacyTransactionState::Sending;
    }));
    ASSERT_EQ(WalletLegacyTransactionState::Active, sent.state);
    mine(8);
  }
  ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.pendingBalance() == 600000; }));

  const auto state = bob.daemon->checkSwapFunding(kSwapAmount, "");
  EXPECT_EQ(CryptoNote::SwapFundingStatus::NeedsSplit, state.report.status) << state.refusal;
  EXPECT_EQ(0u, state.report.lockedAmount);
  std::string txHash, error;
  uint64_t fee = 0;
  EXPECT_TRUE(bob.daemon->splitSwapOutputs(kSwapAmount, "", state.report.splitFee, txHash, fee, error)) << error;
}

// A sale nobody joined can be given up at once; one the wallet was asked to fund cannot.
TEST_F(SwapNoteScenario, ASellerGivesUpOnlyASaleNothingWasSentFor) {
  funderPieces = {3000000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string unjoined(64, '6'), planned(64, '7');
  const auto totals = [&] {
    SwapDaemon::SwapFundingTotals found;
    EXPECT_TRUE(bob.daemon->swapFundingTotals(kSwapAmount, "", found));
    return found.escrow + found.fee;
  };
  const uint64_t alone = totals();
  createSwap(unjoined);
  ASSERT_EQ(alone * 2, totals());
  EXPECT_TRUE(bob.daemon->refund(unjoined));
  EXPECT_EQ(SwapState::FAILED, state(bob, unjoined));
  EXPECT_EQ(alone, totals()) << "a sale given up still holds outputs";
  EXPECT_FALSE(bob.daemon->accept(unjoined).success);

  // Joined, its notes planned, and the wallet unable to fund it.
  createSwap(planned);
  for (int i = 0; i < 6; ++i) {
    tick(alice, planned);
    tick(bob, planned);
  }
  ASSERT_FALSE(record(bob, planned).params().noteEscrow.notes.empty());
  for (const bool feeNotes : {true, false}) {
    const uint32_t tip = height();
    edit(bob, planned, [&](SwapParams& params) {
      params.noteEscrow.feeFundingIntentHeight = feeNotes ? tip : 0;
      params.noteEscrow.fundingIntentHeight = feeNotes ? 0 : tip;
    });
    bob.daemon->refund(planned);
    ASSERT_FALSE(record(bob, planned).isTerminal()) << (feeNotes ? "fee" : "escrow") << " funding was asked for";
  }
  edit(bob, planned, [](SwapParams& params) {
    params.noteEscrow.feeFundingIntentHeight = 0;
    params.noteEscrow.fundingIntentHeight = 0;
    params.noteEscrow.cooperativeRefundRequested = false;
  });
  EXPECT_TRUE(bob.daemon->refund(planned));
  EXPECT_EQ(SwapState::FAILED, state(bob, planned));
  EXPECT_EQ(3000000u, bob.wallet->wallet.actualBalance());
  EXPECT_EQ(0u, bob.wallet->wallet.pendingBalance());
}

// Two sales asked for at the same moment on outputs that fund one.
TEST_F(SwapNoteScenario, OfTwoSalesStartedAtOnceTheSecondSeesTheFirst) {
  funderPieces = {3000000, 300000};
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const double ethUsd = SwapDaemonTestAccess::xfgUsd(*bob.daemon) * (static_cast<double>(kSwapAmount) / 1e7) /
                        (kCounterAmount.convert_to<double>() / 1e18);
  SwapDaemonTestAccess::xfgUsd(*alice.daemon);
  FixedFeed primary("primary", ethUsd);
  FixedFeed secondary("secondary", ethUsd);
  for (Party* party : {&alice, &bob}) SwapDaemonTestAccess::usePrices(*party->daemon, primary, secondary);
  std::atomic<int> started{0};
  std::vector<std::thread> callers;
  for (int i = 0; i < 2; ++i) {
    callers.emplace_back([&] {
      SwapParams offer;
      offer.pair = SwapPair::ETH;
      offer.role = SwapRole::BOB;
      offer.xfgAmount = kSwapAmount;
      offer.ctrAmount = kCounterAmount;
      offer.ctrAddress = "0x0000000000000000000000000000000000000001";
      Crypto::generate_keys(offer.ourSwapPubKey, offer.ourSwapSecKey);
      if (bob.daemon->initiate(offer)) ++started;
    });
  }
  for (auto& caller : callers) caller.join();
  EXPECT_EQ(1, started.load());
  EXPECT_EQ(1u, SwapDaemonTestAccess::db(*bob.daemon).listSwaps().size());
}

// Only an answer that says so means that a split did not leave the wallet.
TEST_F(SwapNoteScenario, ASplitWithoutAClearAnswerMayHaveBeenSent) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  httplib::Server wallet;
  std::string reply;
  std::mutex replyMutex;
  wallet.Post(".*", [&](const httplib::Request&, httplib::Response& response) {
    std::lock_guard<std::mutex> lock(replyMutex);
    response.set_content(reply, "application/json");
  });
  const uint16_t port = static_cast<uint16_t>(kFirstPort + 33);
  ASSERT_TRUE(wallet.bind_to_port("127.0.0.1", port));
  std::thread serving([&] { wallet.listen_after_bind(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  bob.daemon->setWalletRpc("127.0.0.1", port, kRpcUser, kRpcPassword);
  const auto failure = [](int code) {
    return "{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":\"no\"}}";
  };
  const std::pair<std::string, bool> cases[] = {
      {failure(-6), false}, {failure(-32601), false}, {failure(-4), true}, {"", true}};
  for (const auto& answer : cases) {
    {
      std::lock_guard<std::mutex> lock(replyMutex);
      reply = answer.first;
    }
    std::string txHash, error;
    uint64_t fee = 0;
    bool unknown = !answer.second;
    EXPECT_FALSE(bob.daemon->splitSwapOutputs(kSwapAmount, "", 1000000, txHash, fee, error, &unknown));
    EXPECT_EQ(answer.second, unknown) << answer.first << " / " << error;
  }
  wallet.stop();
  serving.join();
}
