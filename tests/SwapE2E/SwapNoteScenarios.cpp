// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include <boost/filesystem.hpp>
#include <gtest/gtest.h>

#include "Common/StringTools.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteProtocol/CryptoNoteProtocolHandler.h"
#include "IWalletLegacy.h"
#include "IntegrationTestLib/InProcTestNode.h"
#include "Logging/ConsoleLogger.h"
#include "P2p/NetNode.h"
#include "Rpc/RpcServer.h"
#include "SwapDaemon/ChainRegistry.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapFee.h"
#include "SwapDaemon/SwapP2P.h"
#include "System/Dispatcher.h"
#include "System/Event.h"
#include "Wallet/WalletRpcServer.h"
#include "WalletLegacy/WalletLegacy.h"
#include "crypto/crypto.h"

using namespace CryptoNote;
using namespace XfgSwap;

namespace XfgSwap {

struct SwapDaemonTestAccess {
  static SwapDatabase& db(SwapDaemon& daemon) { return daemon.m_db; }
  static void registerChain(SwapDaemon& daemon, SwapPair pair, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(pair, std::move(client));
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
};

}  // namespace XfgSwap

namespace {

const std::chrono::seconds kWaitLimit(120);
const uint16_t kFirstPort = 27400;
const uint64_t kChainClockLeadSeconds = 20 * 60 * 60;
const size_t kRingMinimum = 8;
const uint64_t kSwapAmount = 1500000;
const AtomicAmount kCounterAmount = 500000000;
const uint64_t kCounterHeight = 1000;
const uint32_t kRefundAfterBlocks = 200;
const char* const kRpcUser = "swap";
const char* const kRpcPassword = "swap-e2e-password";

class SynchronizedProtocolHandler : public CryptoNoteProtocolHandler {
public:
  using CryptoNoteProtocolHandler::CryptoNoteProtocolHandler;
  bool isSynchronized() const override { return true; }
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

// The counterparty chain: no local node exists for it, so both daemons read and
// write this record of its locks and claims.
struct ScriptedChain {
  struct Lock {
    AtomicAmount amount;
    Crypto::Hash hashLock;
    bool claimed = false;
    bool refunded = false;
    Crypto::SecretKey secret;
  };
  std::mutex mutex;
  std::map<std::string, Lock> locks;
  uint32_t lockCalls = 0;
  uint32_t claimCalls = 0;
  uint64_t height = kCounterHeight;
};

class ScriptedClient : public IChainClient {
public:
  explicit ScriptedClient(ScriptedChain& chain) : m_chain(chain) {}

  static std::string reference(const SwapParams& params) { return "lock" + params.swapId; }

  std::string chainName() const override { return "scripted"; }
  ChainClientResult lock(const SwapParams& params) override {
    std::lock_guard<std::mutex> guard(m_chain.mutex);
    ++m_chain.lockCalls;
    ScriptedChain::Lock lock;
    lock.amount = params.ctrAmount;
    lock.hashLock = params.hashLock;
    m_chain.locks[reference(params)] = lock;
    return ChainClientResult::ok(reference(params));
  }
  ChainClientResult verifyLock(const SwapParams& params) override {
    std::lock_guard<std::mutex> guard(m_chain.mutex);
    const auto found = m_chain.locks.find(reference(params));
    if (found == m_chain.locks.end() || found->second.amount < params.ctrAmount ||
        std::memcmp(&found->second.hashLock, &params.hashLock, sizeof(Crypto::Hash)) != 0)
      return ChainClientResult::fail("no matching lock");
    return ChainClientResult::ok(reference(params));
  }
  ChainClientResult claim(const SwapParams& params) override {
    std::lock_guard<std::mutex> guard(m_chain.mutex);
    ++m_chain.claimCalls;
    ScriptedChain::Lock& lock = m_chain.locks.at(reference(params));
    if (lock.refunded) return ChainClientResult::fail("refunded");
    lock.claimed = true;
    lock.secret = params.adaptorSecret;
    return ChainClientResult::ok("claim" + params.swapId);
  }
  ChainClientResult refund(const SwapParams& params) override {
    std::lock_guard<std::mutex> guard(m_chain.mutex);
    ScriptedChain::Lock& lock = m_chain.locks.at(reference(params));
    if (lock.claimed) return ChainClientResult::fail("claimed");
    lock.refunded = true;
    return ChainClientResult::ok("refund" + params.swapId);
  }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::ok("");
  }
  std::string tryExtractClaimedSecret(const SwapParams& params) override {
    std::lock_guard<std::mutex> guard(m_chain.mutex);
    const auto found = m_chain.locks.find(reference(params));
    if (found == m_chain.locks.end() || !found->second.claimed) return "";
    return Common::podToHex(found->second.secret);
  }
  ChainClientResult getTransactionDetails(const std::string& txId, ChainClientResult& result) override {
    result = ChainClientResult::ok(txId);
    result.confirmed = true;
    result.confirmations = 100;
    return result;
  }
  bool hasConfirmedClaim(const SwapParams& params) override { return !tryExtractClaimedSecret(params).empty(); }
  bool getCurrentHeight(uint64_t& height) override {
    height = m_chain.height;
    return true;
  }

private:
  ScriptedChain& m_chain;
};

// A server on its own thread and dispatcher, as a separate process would have.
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

class SwapNoteScenario : public ::testing::Test {
protected:
  SwapNoteScenario()
      : logger(Logging::ERROR),
        currency(CurrencyBuilder(logger).testnet(true).testnetMinMixin(kRingMinimum).currency()) {}

  struct Party {
    std::string dataDir;
    uint16_t peerPort = 0;
    uint16_t walletPort = 0;
    ScenarioWallet* wallet = nullptr;
    std::unique_ptr<Served> walletRpc;
    std::unique_ptr<SwapDaemon> daemon;
    Crypto::SecretKey makerSecret;
    Crypto::PublicKey makerPublic;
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
      NodeServer p2p(dispatcher, protocol, logger);
      RpcServer server(dispatcher, logger, core_(), p2p, protocol);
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
    boost::filesystem::remove_all(dataDir, ignored);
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

  bool waitFor(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + kWaitLimit;
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
  }

  void send(ScenarioWallet& from, std::vector<WalletLegacyTransfer> transfers) {
    Crypto::SecretKey secret;
    const TransactionId id = from.wallet.sendTransaction(secret, transfers, currency.minimumFee(), "", kRingMinimum);
    ASSERT_NE(WALLET_LEGACY_INVALID_TRANSACTION_ID, id);
    ASSERT_TRUE(waitFor([&] {
      WalletLegacyTransaction tx;
      return from.wallet.getTransaction(id, tx) && tx.state != WalletLegacyTransactionState::Sending;
    }));
    WalletLegacyTransaction tx;
    ASSERT_TRUE(from.wallet.getTransaction(id, tx));
    ASSERT_EQ(WalletLegacyTransactionState::Active, tx.state);
  }

  // Gives the funder coins to fund with, and the chain enough outputs of every
  // note amount for full rings.
  // One payment from coinbase outputs gives the funder coins to fund with and
  // the chain enough outputs of every amount for full rings.
  void fundFunder() {
    mine(200);
    const std::string bobAddress = bob.wallet->wallet.getAddress();
    std::vector<uint64_t> notes;
    ASSERT_TRUE(planSwapNotes(kSwapAmount, notes));
    std::vector<WalletLegacyTransfer> transfers;
    for (int copy = 0; copy < 16; ++copy) {
      for (uint64_t amount : notes) transfers.push_back({minerAddress, static_cast<int64_t>(amount)});
      transfers.push_back({bobAddress, static_cast<int64_t>(kSwapAmount * 4)});
    }
    ASSERT_TRUE(waitFor([&] { return miner->wallet.actualBalance() >= kSwapAmount * 80; }));
    send(*miner, transfers);
    mine(20);
    ASSERT_TRUE(waitFor([&] { return bob.wallet->wallet.actualBalance() >= kSwapAmount * 64; }));
  }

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
    party.daemon.reset(new SwapDaemon("127.0.0.1", kRpcPort, party.dataDir, daemonLogger, std::string("testnet"),
                                      std::string("testnet")));
    party.daemon->setWalletRpc("127.0.0.1", party.walletPort, kRpcUser, kRpcPassword);
    party.daemon->setMakerKeys(party.makerSecret, party.makerPublic);
    SwapDaemonTestAccess::registerChain(*party.daemon, SwapPair::ETH, std::make_unique<ScriptedClient>(chain));
    SwapDaemonTestAccess::listen(*party.daemon, party.peerPort);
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

  // Both records as initiate() leaves them before the first peer message.
  void createSwap(const std::string& swapId) {
    Crypto::PublicKey keys[2];
    Crypto::SecretKey secrets[2];
    for (int i = 0; i < 2; ++i) Crypto::generate_keys(keys[i], secrets[i]);
    for (int i = 0; i < 2; ++i) {
      SwapStateMachine machine;
      SwapParams& params = machine.params();
      params.swapId = swapId;
      params.pair = SwapPair::ETH;
      params.role = i == 0 ? SwapRole::ALICE : SwapRole::BOB;
      params.xfgAmount = kSwapAmount;
      params.ctrAmount = kCounterAmount;
      params.escrowFormat = EscrowFormat::NOTE_SPLIT;
      params.ourSwapPubKey = keys[i];
      params.ourSwapSecKey = secrets[i];
      params.expectedPeerSwapPubKey = keys[1 - i];
      params.xfgTimeoutHeight = height() + kRefundAfterBlocks;
      params.ctrTimeoutBlock = kCounterHeight + 100;
      params.peerEndpoint = "127.0.0.1:" + std::to_string(i == 0 ? bob.peerPort : alice.peerPort);
      Party& party = i == 0 ? alice : bob;
      ASSERT_TRUE(SwapDaemonTestAccess::db(*party.daemon).saveSwap(machine));
    }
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

  SwapState state(Party& party, const std::string& swapId) { return record(party, swapId).currentState(); }

  // One turn of both daemons, then a block.
  void turn(const std::string& swapId) {
    for (Party* party : {&alice, &bob}) {
      if (!record(*party, swapId).isTerminal()) party->daemon->processSwap(swapId);
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    mine(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }

  bool runUntil(const std::string& swapId, const std::function<bool()>& done, int turns = 60) {
    for (int i = 0; i < turns && !done() && !HasFatalFailure(); ++i) turn(swapId);
    return done();
  }

  std::string describe(const std::string& swapId) {
    return "alice " + std::string(swapStateToString(state(alice, swapId))) + ", bob " +
           swapStateToString(state(bob, swapId));
  }

  Transaction transactionOf(const std::string& hashHex) {
    Crypto::Hash hash;
    EXPECT_TRUE(Common::podFromHex(hashHex, hash));
    Transaction tx;
    EXPECT_TRUE(core_().getTransaction(hash, tx, true));
    return tx;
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
  std::unique_ptr<Served> nodeRpc;
  std::unique_ptr<ScenarioWallet> miner;
  std::unique_ptr<ScenarioWallet> bobWallet;
  std::unique_ptr<ScenarioWallet> aliceWallet;
  ScriptedChain chain;
  Party alice;
  Party bob;
};

TEST_F(SwapNoteScenario, ACompleteSwapPaysBothSidesOnceThroughRestarts) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "1111111111111111111111111111111111111111111111111111111111111111";
  createSwap(swapId);
  const uint64_t bobBefore = bob.wallet->wallet.actualBalance() + bob.wallet->wallet.pendingBalance();

  SwapState seen[2] = {SwapState::INITIATED, SwapState::INITIATED};
  int restarts = 0;
  const bool finished = runUntil(swapId, [&] {
    Party* parties[2] = {&alice, &bob};
    for (int i = 0; i < 2; ++i) {
      const SwapState now = state(*parties[i], swapId);
      if (now != seen[i]) {
        seen[i] = now;
        restart(*parties[i]);
        ++restarts;
      }
    }
    return seen[0] == SwapState::ADAPTOR_XFG_SPENT && seen[1] == SwapState::ADAPTOR_XFG_SPENT;
  }, 100);
  ASSERT_TRUE(finished) << describe(swapId) << ", restarts " << restarts;
  EXPECT_GE(restarts, 8);
  EXPECT_EQ(1u, chain.lockCalls);
  EXPECT_EQ(1u, chain.claimCalls);
  AtomicAmount locked;
  ASSERT_TRUE(counterChainLockAmount(kCounterAmount, locked));
  EXPECT_EQ(locked, chain.locks.begin()->second.amount);

  const SwapParams aliceParams = record(alice, swapId).params();
  const SwapParams bobParams = record(bob, swapId).params();
  SwapFeeProof proof;
  ASSERT_TRUE(decodeSwapFeeProof(aliceParams.noteEscrow.feeProof, proof));
  const uint64_t claimed = kSwapAmount - currency.minimumFee();
  ASSERT_TRUE(waitFor([&] {
    return alice.wallet->wallet.actualBalance() + alice.wallet->wallet.pendingBalance() >= claimed / 2;
  }));
  const uint64_t bobAfter = bob.wallet->wallet.actualBalance() + bob.wallet->wallet.pendingBalance();
  EXPECT_GE(bobBefore - bobAfter, kSwapAmount + swapProtocolFee(kSwapAmount));
  EXPECT_LE(bobBefore - bobAfter,
            kSwapAmount + swapProtocolFee(kSwapAmount) + 2 * currency.minimumFee(BLOCK_MAJOR_VERSION_11, 2 * MAX_SWAP_NOTES));

  const Transaction funding = transactionOf(Common::podToHex(bobParams.escrowTxHash));
  const Transaction claim = transactionOf(aliceParams.escrowClaimTxId);
  for (const Transaction* tx : {&funding, &claim}) {
    for (const auto& input : tx->inputs) {
      ASSERT_TRUE(input.type() == typeid(KeyInput));
      EXPECT_GE(boost::get<KeyInput>(input).outputIndexes.size(), kRingMinimum);
    }
    for (const auto& output : tx->outputs) EXPECT_TRUE(output.target.type() == typeid(KeyOutput));
    std::vector<TransactionExtraField> fields;
    ASSERT_TRUE(parseTransactionExtra(tx->extra, fields));
    TransactionExtraAuntPolFee fee;
    EXPECT_FALSE(findTransactionExtraFieldByType(fields, fee));
  }
}

TEST_F(SwapNoteScenario, ACooperativeRefundReturnsTheNotesBeforeTheTimeout) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "2222222222222222222222222222222222222222222222222222222222222222";
  createSwap(swapId);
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
}

TEST_F(SwapNoteScenario, AnAbandonedSwapIsRefundedByTheFunderAloneAfterTheTimeout) {
  startParties();
  ASSERT_FALSE(HasFatalFailure());
  const std::string swapId = "3333333333333333333333333333333333333333333333333333333333333333";
  createSwap(swapId);
  ASSERT_TRUE(runUntil(swapId, [&] { return state(bob, swapId) == SwapState::ADAPTOR_ESCROW_FUNDED; }))
      << describe(swapId);
  SwapDaemonTestAccess::silence(*alice.daemon);
  const uint32_t refundHeight = record(bob, swapId).params().xfgTimeoutHeight;
  ASSERT_LT(height(), refundHeight);
  mine(refundHeight - height());
  for (int i = 0; i < 30 && state(bob, swapId) != SwapState::ADAPTOR_REFUNDED; ++i) {
    bob.daemon->processSwap(swapId);
    if (i == 1) restart(bob);
    mine(1);
  }
  EXPECT_EQ(SwapState::ADAPTOR_REFUNDED, state(bob, swapId));
  EXPECT_EQ(0u, chain.lockCalls);
}

}  // namespace
