// Copyright (c) 2017-2026 Fuego Developers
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

// Two swap daemons with their own databases and signed peer messages over loopback. fuegod's
// height comes over HTTP; the note driver sees the chain and the wallet of FakeNoteChain.h.

#include "FakeNoteChain.h"
#include "SwapDaemon/NoteEscrowPorts.h"
#include "SwapDaemon/RpcServer.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapP2P.h"
#include "SwapDaemon/AdaptorSwap.h"

#include "HTTP/httplib.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

static const char* const UNREACHABLE_FEED = "http://127.0.0.1:1";

namespace XfgSwap {
struct SwapDaemonTestAccess {
  static bool handle(SwapDaemon& daemon, const PeerMessage& message) { return daemon.handlePeerMessage(message); }
  static bool canStart(SwapDaemon& daemon, SwapPair pair, SwapRole role, std::string* reason, bool refresh) {
    return daemon.canStartNewSwap(pair, role, reason, refresh);
  }
  static void registerChain(SwapDaemon& daemon, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(PAIR, std::move(client));
  }
  static void attach(SwapDaemon& daemon, Party& chainAndWallet) {
    daemon.m_defiLlamaFeed.setBaseUrl(UNREACHABLE_FEED);
    daemon.m_coinGeckoFeed.setBaseUrl(UNREACHABLE_FEED);
    daemon.m_p2p = std::make_unique<SwapP2P>(0, "127.0.0.1", daemon.m_logger);
    daemon.m_noteEscrow = std::make_unique<NoteEscrowDriver>(chainAndWallet, chainAndWallet, daemon.m_notePorts,
                                                             daemon.m_notePorts, chainAndWallet.logger);
  }
};
struct RpcServerTestAccess {
  static std::string dispatch(RpcServer& server, const std::string& request) { return server.dispatch(request); }
};
}  // namespace XfgSwap

static const char* const SWAP_ID = "driverswap";
static const std::string LOCK_ID(64, 'a');
static const std::string CLAIM_ID(64, 'b');
static const std::string REFUND_ID(64, 'c');

class FakeFuegod {
public:
  explicit FakeFuegod(const FakeChain& chain) : m_chain(chain) {
    const auto answer = [this](const httplib::Request& request, httplib::Response& response) {
      response.set_content(reply(request), "application/json");
    };
    m_server.Post(".*", answer);
    m_server.Get(".*", answer);
    port = static_cast<uint16_t>(m_server.bind_to_any_port("127.0.0.1"));
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    while (!m_server.is_running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ~FakeFuegod() {
    m_server.stop();
    m_thread.join();
  }
  uint16_t port = 0;
  uint64_t walletBalance = 100 * COIN;
  std::vector<std::string> requestsWithout(const std::vector<std::string>& expected) {
    std::lock_guard<std::mutex> lock(m_requestMutex);
    std::vector<std::string> others;
    for (const std::string& request : m_requests)
      if (std::none_of(expected.begin(), expected.end(),
                       [&](const std::string& part) { return request.find(part) != std::string::npos; }))
        others.push_back(request);
    return others;
  }

private:
  std::string reply(const httplib::Request& request) {
    {
      std::lock_guard<std::mutex> lock(m_requestMutex);
      m_requests.push_back(request.path + " " + request.body);
    }
    if (request.path == "/gettransactions") return "{\"missed_tx\":[\"x\"],\"txs_as_hex\":[],\"status\":\"OK\"}";
    if (request.body.find("getbalance") != std::string::npos)
      return "{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"result\":{\"available_balance\":" + std::to_string(walletBalance) +
             ",\"locked_amount\":0,\"balance\":" + std::to_string(walletBalance) + ",\"unlocked_balance\":" + std::to_string(walletBalance) + "}}";
    return "{\"height\":" + std::to_string(m_chain.height) +
           ",\"block_major_version\":" + std::to_string(m_chain.majorVersion) +
           ",\"last_block_timestamp\":" + std::to_string(m_chain.blockTime()) + ",\"status\":\"OK\"}";
  }
  const FakeChain& m_chain;
  std::mutex m_requestMutex;
  std::vector<std::string> m_requests;
  httplib::Server m_server;
  std::thread m_thread;
};

struct CounterpartyLedger {
  uint64_t lockedAt = 0;
  uint64_t claimedAt = 0;
  uint64_t refundedAt = 0;
  size_t locks = 0;
  size_t claims = 0;
  bool answers = true;
  bool usesSpv = false;
  Crypto::SecretKey secret{};
};

class FakeCounterpartyClient : public IChainClient {
public:
  FakeCounterpartyClient(const FakeChain& chain, CounterpartyLedger& ledger) : m_chain(chain), m_ledger(ledger) {}
  std::string chainName() const override { return "BCH"; }
  bool usesSpvVerification() const override { return m_ledger.usesSpv; }
  ChainClientResult lock(const SwapParams&) override {
    ++m_ledger.locks;
    m_ledger.lockedAt = tip();
    return ChainClientResult::ok(LOCK_ID);
  }
  ChainClientResult verifyLock(const SwapParams& params) override {
    return params.ctrLockTxId == LOCK_ID && depth(m_ledger.lockedAt) >= CONFIRMATIONS ? ChainClientResult::ok(LOCK_ID)
                                                                                      : ChainClientResult::fail("not buried");
  }
  ChainClientResult claim(const SwapParams& params) override {
    if (m_ledger.refundedAt) return ChainClientResult::notSent("already refunded");
    ++m_ledger.claims;
    m_ledger.claimedAt = tip();
    m_ledger.secret = params.adaptorSecret;
    return ChainClientResult::ok(CLAIM_ID);
  }
  ChainClientResult refund(const SwapParams&) override {
    if (m_ledger.claimedAt) return ChainClientResult::notSent("already claimed");
    m_ledger.refundedAt = tip();
    return ChainClientResult::ok(REFUND_ID);
  }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::fail("not used");
  }
  ChainClientResult getTransactionDetails(const std::string& txId, ChainClientResult& result) override {
    const uint64_t minedAt = txId == LOCK_ID ? m_ledger.lockedAt : txId == CLAIM_ID ? m_ledger.claimedAt : m_ledger.refundedAt;
    result = m_ledger.answers && minedAt ? ChainClientResult::ok(txId) : ChainClientResult::fail("unknown transaction");
    result.confirmations = static_cast<uint32_t>(result.success ? depth(minedAt) : 0);
    result.confirmed = result.spvVerified = result.confirmations > 0;
    return result;
  }
  std::string tryExtractClaimedSecret(const SwapParams&) override {
    return m_ledger.answers && m_ledger.claimedAt ? Common::podToHex(m_ledger.secret) : "";
  }
  bool hasConfirmedClaim(const SwapParams&) override {
    return m_ledger.answers && m_ledger.claimedAt && depth(m_ledger.claimedAt) >= CONFIRMATIONS;
  }
  bool getCurrentHeight(uint64_t& height) override {
    height = tip();
    return m_ledger.answers;
  }

private:
  uint64_t tip() const { return m_chain.counterpartyHeight; }
  uint64_t depth(uint64_t minedAt) const { return minedAt ? tip() - minedAt : 0; }
  const FakeChain& m_chain;
  CounterpartyLedger& m_ledger;
};

struct PeerListener {
  uint16_t port = 0;
  std::unique_ptr<SwapP2P> receiver;

  explicit PeerListener(Logging::LoggerRef& logger) {
    for (int attempt = 0; attempt < 50; ++attempt) {
      port = static_cast<uint16_t>(20000 + Crypto::rand<uint16_t>() % 40000);
      receiver = std::make_unique<SwapP2P>(port, "127.0.0.1", logger);
      if (receiver->start()) return;
    }
    check(false, "a peer listener starts");
  }
  std::string endpoint() const { return "127.0.0.1:" + std::to_string(port); }
};

struct DaemonParty {
  Party chainAndWallet;
  std::filesystem::path directory;
  std::unique_ptr<SwapDaemon> daemon;
  PeerListener& listener;
  bool silent = false;
  bool watchesTimeouts = false;
  FakeFuegod& node;
  CounterpartyLedger& ledger;

  DaemonParty(World& world, Faults& faults, FakeFuegod& fuegod, CounterpartyLedger& counterparty, const std::string& name,
              const std::filesystem::path& base, PeerListener& inbox)
      : chainAndWallet(world, faults, name), directory(base / name), listener(inbox), node(fuegod), ledger(counterparty) {
    restart();
  }

  void restart() {
    daemon.reset();
    ChainClientConfig config;
    config.xfgWalletRpcHost = "127.0.0.1";
    config.xfgWalletRpcPort = node.port;
    daemon = std::make_unique<SwapDaemon>("127.0.0.1", node.port, directory.string(), chainAndWallet.logger, config, "mainnet", "mainnet");
    daemon->database().setEncryptionKey(ENCRYPTION_KEY);
    SwapDaemonTestAccess::registerChain(*daemon, std::make_unique<FakeCounterpartyClient>(chainAndWallet.world.chain, ledger));
    SwapDaemonTestAccess::attach(*daemon, chainAndWallet);
  }

  SwapStateMachine current() {
    std::ifstream file(directory / "swaps" / (std::string(SWAP_ID) + ".json"));
    if (!file) file.open(directory / "archive" / (std::string(SWAP_ID) + ".json"));
    std::ostringstream text;
    text << file.rdbuf();
    check(!text.str().empty(), "the swap record exists");
    return SwapStateMachine::deserialize(text.str());
  }
  SwapState state() { return current().currentState(); }

  SwapStateMachine withSecrets() {
    SwapStateMachine sm;
    check(daemon->database().loadSwap(SWAP_ID, sm), "the record loads with its secrets");
    return sm;
  }

  void edit(const std::function<void(SwapParams&)>& change) {
    check(daemon->database().updateSwap(SWAP_ID, [&](SwapStateMachine& sm) {
      change(sm.params());
      return true;
    }), "the record is edited");
  }

  std::string recentLog() const {
    const std::string& text = chainAndWallet.logger.text;
    return text.substr(text.size() > 3000 ? text.size() - 3000 : 0);
  }

  void receiveAll() {
    SwapMessage frame;
    while (listener.receiver->waitForMessage(SwapMsgType::PEER_PROTOCOL, SWAP_ID, frame, 15)) {
      PeerMessage message;
      check(deserializePeerMessage(frame.payload, message), "a peer message parses");
      SwapDaemonTestAccess::handle(*daemon, message);
    }
  }

  void turn() {
    if (silent) return;
    receiveAll();
    if (watchesTimeouts) daemon->checkTimeouts();
    SwapStateMachine sm;
    if (daemon->database().loadSwap(SWAP_ID, sm) && !sm.isTerminal()) daemon->processSwap(sm);
  }
};

struct DaemonSwap {
  World world;
  Faults faults;
  CounterpartyLedger ledger;
  FakeFuegod fuegod{world.chain};
  LogHistory log;
  Logging::LoggerRef logger{log, "wire"};
  std::filesystem::path base;
  PeerListener aliceInbox{logger};
  PeerListener bobInbox{logger};
  DaemonParty alice;
  DaemonParty bob;

  explicit DaemonSwap(const std::string& run, bool spv = false)
      : base(freshDirectory()), alice(world, faults, fuegod, ledger, "alice", base, aliceInbox),
        bob(world, faults, fuegod, ledger, "bob", base, bobInbox) {
    g_run = run;
    ledger.usesSpv = spv;
    uint64_t ctrWindow = 0;
    uint64_t xfgWindow = 0;
    check(automaticCounterpartyWindowBlocks(PAIR, CONFIRMATIONS, ctrWindow) &&
              automaticXfgWindowBlocks(PAIR, CONFIRMATIONS, ctrWindow, xfgWindow),
          "automatic windows exist");
    SwapParams aliceTerms{};
    SwapParams bobTerms{};
    for (SwapParams* terms : {&aliceTerms, &bobTerms}) {
      terms->swapId = SWAP_ID;
      terms->pair = PAIR;
      terms->xfgAmount = SWAP_AMOUNT;
      terms->ctrAmount = 1000000;
      terms->amountProtocolVersion = 2;
      terms->requiredConfirmations = CONFIRMATIONS;
      terms->useSpvVerification = spv;
      terms->lockType = SwapLockType::PTLC_HTLC_BRIDGE;
      terms->ctrTimeoutBlock = world.chain.counterpartyHeight + ctrWindow;
      terms->xfgTimeoutHeight = static_cast<uint32_t>(world.chain.height + xfgWindow);
      Crypto::generate_keys(terms->ourSwapPubKey, terms->ourSwapSecKey);
    }
    aliceTerms.role = SwapRole::ALICE;
    bobTerms.role = SwapRole::BOB;
    aliceTerms.peerEndpoint = bobInbox.endpoint();
    bobTerms.peerEndpoint = aliceInbox.endpoint();
    aliceTerms.peerSwapPubKey = bobTerms.ourSwapPubKey;
    bobTerms.peerSwapPubKey = aliceTerms.ourSwapPubKey;
    Crypto::generate_keys(bobTerms.adaptorPoint, bobTerms.adaptorSecret);
    aliceTerms.adaptorPoint = bobTerms.adaptorPoint;
    adaptor_hash_lock(PAIR, bobTerms.adaptorSecret, aliceTerms.hashLock);
    bobTerms.hashLock = aliceTerms.hashLock;
    store(alice, aliceTerms);
    store(bob, bobTerms);
  }
  ~DaemonSwap() {
    alice.daemon.reset();
    bob.daemon.reset();
    std::error_code ignored;
    std::filesystem::remove_all(base, ignored);
  }

  static std::filesystem::path freshDirectory() {
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / ("note-swap-daemon-" + Common::podToHex(Crypto::rand<Crypto::Hash>()).substr(0, 16));
    std::filesystem::create_directories(directory);
    return directory;
  }

  static void store(DaemonParty& party, const SwapParams& params) {
    SwapStateMachine sm(params);
    check(sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED) && party.daemon->database().saveSwap(sm), "the swap is stored");
  }

  void round(uint32_t blocks = 3) {
    bob.turn();
    alice.turn();
    world.chain.mine(blocks);
  }
  bool runUntil(const std::function<bool()>& reached, size_t rounds = 60) {
    for (size_t i = 0; i < rounds; ++i) {
      if (reached()) return true;
      round();
    }
    if (rounds > 1 && !reached()) std::printf("Alice:\n%s\nBob:\n%s\n", alice.recentLog().c_str(), bob.recentLog().c_str());
    return reached();
  }
  bool runUntilAlice(SwapState state) {
    return runUntil([&] { return alice.state() == state; });
  }
};

static void testSwapReachesTheLock() {
  DaemonSwap swap("from terms to the counterparty lock");
  check(swap.runUntilAlice(SwapState::ADAPTOR_CTR_LOCKED), "Alice locks");
  check(swap.world.fundingCalls == 1 && swap.ledger.locks == 1, "one funding and one lock");
  check(swap.alice.current().params().ctrLockAttempted, "the lock went through the driver, which saves its intent first");
  check(swap.alice.current().params().ctrLockTxId == LOCK_ID && NoteEscrowDriver::usesNotes(swap.bob.current().params()),
        "the lock is on record and the escrow is note-split");
  check(swap.runUntil([&] { return swap.bob.state() == SwapState::ADAPTOR_CTR_LOCKED; }), "Bob learns and verifies the lock");
}

static void testLockTermsAreChecked() {
  DaemonSwap swap("a lock without H(t)");
  swap.alice.edit([](SwapParams& params) { params.hashLock = Crypto::Hash{}; });
  check(swap.runUntilAlice(SwapState::ADAPTOR_PRESIGS_READY), "the notes are signed");
  for (int i = 0; i < 3; ++i) swap.round();
  check(swap.ledger.locks == 0, "Alice does not lock without a hash lock");
}

static void testFundingWaitsForTheHost() {
  DaemonSwap swap("a wallet that cannot cover a swap");
  swap.fuegod.walletBalance = 1;
  for (int i = 0; i < 8; ++i) swap.round();
  check(swap.world.fundingCalls == 0 && Party::knowsImages(swap.bob.current()), "the daemon's readiness check stops the funding");
}

static void testLockWaitsForTheDriverGate() {
  DaemonSwap swap("a note spent before the lock");
  check(swap.runUntilAlice(SwapState::ADAPTOR_ESCROW_FUNDED), "the escrow is funded");
  const Crypto::KeyImage image = swap.alice.current().params().noteEscrow.notes[0].note.keyImage;
  swap.world.chain.spentImages[Common::podToHex(image)] = "elsewhere";
  for (int i = 0; i < 5; ++i) swap.round();
  check(swap.alice.state() == SwapState::ADAPTOR_PRESIGS_READY, "the notes are signed");
  check(swap.ledger.locks == 0, "Alice does not lock against a spent note");
}

static void testFundingNoticeNeedsNotes() {
  DaemonSwap swap("a funding notice before the notes");
  const SwapParams bob = swap.bob.withSecrets().params();
  PeerMessage notice;
  notice.type = PeerMessageType::ESCROW_FUNDED;
  notice.swapId = SWAP_ID;
  notice.escrowFunded.escrowTxHash = Crypto::rand<Crypto::Hash>();
  check(signPeerMessage(notice, bob.ourSwapPubKey, bob.ourSwapSecKey), "the notice is signed");
  check(!SwapDaemonTestAccess::handle(*swap.alice.daemon, notice), "it is refused");
  static const Crypto::Hash NO_HASH{};
  const Crypto::Hash stored = swap.alice.current().params().escrowTxHash;
  check(std::memcmp(&stored, &NO_HASH, sizeof(stored)) == 0, "its hash is not kept");
}

static PeerMessage signedBy(const SwapParams& sender, PeerMessage message) {
  message.swapId = SWAP_ID;
  check(signPeerMessage(message, sender.ourSwapPubKey, sender.ourSwapSecKey), "the message is signed");
  return message;
}

static PeerMessage ofType(PeerMessageType type) {
  PeerMessage message;
  message.type = type;
  return message;
}

static void testRepeatedMessagesWriteNothing() {
  DaemonSwap swap("a peer that floods messages");
  check(swap.runUntil([&] { return swap.bob.state() == SwapState::ADAPTOR_CTR_LOCKED; }), "Bob knows the lock");
  const SwapParams alice = swap.alice.withSecrets().params();
  const SwapParams bob = swap.bob.withSecrets().params();

  PeerMessage reveal = ofType(PeerMessageType::SECRET_REVEAL);
  reveal.secretReveal.adaptorSecret = bob.adaptorSecret;
  reveal.secretReveal.claimTxId = CLAIM_ID;
  check(SwapDaemonTestAccess::handle(*swap.alice.daemon, signedBy(bob, reveal)), "Alice takes t");
  PeerMessage claimRequest = ofType(PeerMessageType::AFK_CLAIM);
  claimRequest.afkClaim.payoutAddress = "address";
  claimRequest.afkClaim.finalSigHex = "00";
  SwapDaemonTestAccess::handle(*swap.bob.daemon, signedBy(alice, claimRequest));

  const uint64_t aliceVersion = swap.alice.current().recordVersion();
  const uint64_t bobVersion = swap.bob.current().recordVersion();
  reveal.secretReveal.claimTxId = REFUND_ID;
  for (const PeerMessage& message : {reveal, ofType(PeerMessageType::ABORT), ofType(PeerMessageType::AFK_CLAIM),
                                     ofType(PeerMessageType::AFK_CLAIM_ACK)})
    check(SwapDaemonTestAccess::handle(*swap.alice.daemon, signedBy(bob, message)), "Alice answers a repeat");
  PeerMessage lock = ofType(PeerMessageType::CTR_LOCKED);
  lock.ctrLocked.lockRef = bob.ctrLockTxId;
  lock.ctrLocked.lockOutputIndex = bob.ctrLockVout;
  lock.ctrLocked.lockState = bob.chainState;
  for (const PeerMessage& message : {lock, claimRequest, ofType(PeerMessageType::ABORT), ofType(PeerMessageType::ADAPTOR_EXCHANGE),
                                     ofType(PeerMessageType::AFK_CLAIM_ACK)})
    check(SwapDaemonTestAccess::handle(*swap.bob.daemon, signedBy(alice, message)), "Bob answers a repeat");
  check(swap.alice.current().recordVersion() == aliceVersion, "Alice's record is not rewritten");
  check(swap.bob.current().recordVersion() == bobVersion, "Bob's record is not rewritten");
  check(swap.alice.current().params().ctrClaimTxId == CLAIM_ID, "a second claim id does not replace the first");
}

static void testJointKeyMessagesAreRefused() {
  DaemonSwap swap("joint-key messages on a note swap");
  check(swap.runUntil([&] { return swap.alice.state() == SwapState::ADAPTOR_ESCROW_FUNDED; }), "the escrow is funded");
  const SwapParams alice = swap.alice.withSecrets().params();
  const uint64_t version = swap.bob.current().recordVersion();
  for (PeerMessageType type : {PeerMessageType::NONCE_EXCHANGE, PeerMessageType::PARTIAL_SIG, PeerMessageType::RING_ROUND1,
                               PeerMessageType::RING_ROUND2}) {
    PeerMessage message;
    message.type = type;
    message.swapId = SWAP_ID;
    message.nonceExchange.pubNonce = Crypto::rand<Crypto::Musig2PubNonce>();
    message.partialSig.partialSig = Crypto::rand<Crypto::Musig2PartialSig>();
    check(signPeerMessage(message, alice.ourSwapPubKey, alice.ourSwapSecKey), "the message is signed");
    check(!SwapDaemonTestAccess::handle(*swap.bob.daemon, message), "it is refused");
  }
  check(swap.bob.current().recordVersion() == version, "nothing is written");
}

static std::string logOf(DaemonParty& party, const std::function<void()>& action) {
  std::string& text = party.chainAndWallet.logger.text;
  text.clear();
  action();
  return text;
}

static SwapParams newSwapTerms(const DaemonSwap& swap, SwapRole role) {
  SwapParams terms{};
  terms.swapId = "newswap";
  terms.pair = PAIR;
  terms.role = role;
  terms.xfgAmount = SWAP_AMOUNT;
  terms.ctrAmount = 1000000;
  terms.amountProtocolVersion = 2;
  terms.peerEndpoint = swap.aliceInbox.endpoint();
  return terms;
}

static void testNodeTipCarriesItsBlockTime() {
  g_run = "the tip as the node reports it";
  FakeChain chain;
  chain.secondsSinceBlock = 5000;
  FakeFuegod fuegod(chain);
  FuegoRpcClient rpc("127.0.0.1", fuegod.port);
  const std::filesystem::path directory = DaemonSwap::freshDirectory();
  {
    ChainRegistry chains;
    SwapDatabase records(directory.string());
    NoteEscrowPorts ports(rpc, chains, records, [](const PeerMessage&) {}, [](const SwapParams&) { return std::string(); });
    NoteChainTip tip;
    check(ports.tip(tip) && tip.height == chain.height && tip.majorVersion == 11, "height and version arrive");
    const uint64_t age = static_cast<uint64_t>(std::time(nullptr)) - tip.blockTime;
    check(age >= 4990 && age <= 5060, "the block time arrives, age " + std::to_string(age));
  }
  std::filesystem::remove_all(directory);
}

static void testNewSwapTermsAreChecked() {
  DaemonSwap swap("terms of a new swap");
  const auto refusalOf = [&](const SwapParams& terms) {
    return logOf(swap.bob, [&] {
      SwapParams copy = terms;
      check(!swap.bob.daemon->initiate(copy), "the swap does not start");
    });
  };
  const auto refusedFor = [&](const SwapParams& terms, const std::string& reason) {
    const std::string log = refusalOf(terms);
    check(log.find(reason) != std::string::npos, "it is refused for: " + reason + ", not: " + log);
  };
  const std::string PRICE = "transport: ";
  const SwapParams seller = newSwapTerms(swap, SwapRole::BOB);
  const SwapParams buyer = newSwapTerms(swap, SwapRole::ALICE);
  refusedFor(seller, PRICE);
  refusedFor(buyer, PRICE);

  SwapParams terms = seller;
  terms.pair = SwapPair::XMR;
  refusedFor(terms, "no XMR leg");
  terms = seller;
  terms.peerEndpoint.clear();
  refusedFor(terms, "endpoint");
  terms = seller;
  terms.xfgAmount = SWAP_AMOUNT + 1;
  refusedFor(terms, "swap notes");

  swap.world.chain.majorVersion = 10;
  refusedFor(seller, "block version 11");
  refusedFor(buyer, "block version 11");
  swap.world.chain.majorVersion = 11;

  swap.fuegod.walletBalance = SWAP_AMOUNT;
  refusedFor(seller, "spendable XFG");
  swap.fuegod.walletBalance = 0;
  refusedFor(seller, "spendable XFG 0 ");
  refusedFor(buyer, PRICE);
  std::string reason;
  check(SwapDaemonTestAccess::canStart(*swap.bob.daemon, PAIR, SwapRole::ALICE, &reason, true), "a buyer needs no XFG: " + reason);
  check(!SwapDaemonTestAccess::canStart(*swap.bob.daemon, PAIR, SwapRole::BOB, &reason, true), "a seller without XFG is refused");
  check(swap.bob.daemon->database().listSwaps().size() == 1, "no refused swap leaves a record");
}

static void testAcceptChecksTheTerms() {
  DaemonSwap swap("terms of an accepted swap");
  const auto offer = [&](const char* id, uint64_t amount) {
    SwapParams terms = newSwapTerms(swap, SwapRole::BOB);
    terms.swapId = id;
    terms.xfgAmount = amount;
    Crypto::generate_keys(terms.ourSwapPubKey, terms.ourSwapSecKey);
    terms.peerSwapPubKey = swap.alice.current().params().ourSwapPubKey;
    check(swap.bob.daemon->database().saveSwap(SwapStateMachine(terms)), "the offer is stored");
  };
  offer("uneven", SWAP_AMOUNT + 1);
  check(swap.bob.daemon->accept("uneven").warning.find("swap notes") != std::string::npos, "an amount without notes is refused");
  offer("early", SWAP_AMOUNT);
  swap.world.chain.majorVersion = 10;
  check(swap.bob.daemon->accept("early").warning.find("block version 11") != std::string::npos, "a node before v11 is refused");
}

static void testTheLockCarriesTheCounterpartySideOfTheFee() {
  DaemonSwap swap("the counterparty lock carries one percent more than the agreed price");
  for (SwapRole role : {SwapRole::BOB, SwapRole::ALICE}) {
    SwapParams terms = newSwapTerms(swap, role);
    terms.ctrAmount = 100000001;
    DaemonParty& party = role == SwapRole::BOB ? swap.bob : swap.alice;
    for (int attempt = 0; attempt < 2; ++attempt) {
      check(!party.daemon->initiate(terms), "the price feed refuses the swap");
      check(terms.ctrQuoted == 100000001 && terms.ctrAmount == 101000002,
            "the lock is the agreed price plus one percent rounded up, also on a second attempt");
    }
    double rate = 0.0;
    check(agreedXfgPerCounterCoin(terms, rate) && rate == static_cast<double>((SWAP_AMOUNT / 1.0e7L) / (100000001 / 1.0e8L)),
          "the rate check prices the agreed amount, not the lock");
  }
}

static void testTheFeeIsStatedBeforeTheSwapStarts() {
  DaemonSwap swap("the fee is stated and fills without notes are refused");
  SwapParams terms = newSwapTerms(swap, SwapRole::ALICE);
  terms.ctrQuoted = 100000001;
  terms.ctrAmount = 101000002;
  const std::vector<std::pair<std::string, std::string>> expected = {
      {"ctr_quoted", "100000001"},
      {"ctr_amount", "101000002"},
      {"protocol_fee", std::to_string(SWAP_AMOUNT / 50)},
      {"network_note", std::to_string(SWAP_FEE_NETWORK_NOTE)}};
  check(swapFeeStatement(terms) == expected, "the price, the lock, the XFG fee and the network note are stated");
  check(afkFillRefusal(SWAP_AMOUNT).empty(), "a round fill is taken");
  check(afkFillRefusal(SWAP_AMOUNT + 1).find("swap and fee notes") != std::string::npos, "an uneven fill is refused");
}

static void testOldRecordsAreNeverFunded() {
  DaemonSwap swap("records of the retired escrow");
  const std::vector<std::string> READS = {"getinfo", "getheight", "gettransactions", "getbalance"};
  swap.bob.edit([](SwapParams& params) { params.amountProtocolVersion = 1; });
  const std::string unfunded = logOf(swap.bob, [&] { swap.bob.turn(); });
  check(unfunded.find("no funded escrow") != std::string::npos, "a record without an escrow id counts as unfunded");
  swap.bob.edit([](SwapParams& params) {
    params.amountProtocolVersion = 2;
    params.escrowTxHash = Crypto::rand<Crypto::Hash>();
  });
  const std::string missing = logOf(swap.bob, [&] { swap.bob.turn(); });
  check(missing.find("no transaction with the recorded escrow id") != std::string::npos, "a missing escrow is reported");
  check(swap.bob.state() == SwapState::ADAPTOR_KEYS_EXCHANGED, "the record does not advance");
  check(!NoteEscrowDriver::usesNotes(swap.bob.current().params()), "it does not move to notes");
  check(swap.world.fundingCalls == 0, "nothing is funded");
  for (const std::string& request : swap.fuegod.requestsWithout(READS)) check(false, "only reads are expected: " + request);
}

static size_t claimTransactions() {
  SwapNotePlan plan;
  planSwapNotes(SWAP_AMOUNT, plan);
  return plan.spendGroups().size();
}

static size_t noteSpends(const DaemonSwap& swap, bool refunds) {
  size_t count = 0;
  for (const auto& entry : swap.world.chain.spends) count += entry.second.isRefund == refunds;
  return count;
}

static void runToTheClaim(DaemonSwap& swap) {
  check(swap.runUntil([&] { return swap.alice.state() == SwapState::ADAPTOR_XFG_SPENT; }), "Alice ends with the notes");
  check(swap.runUntil([&] { return swap.bob.state() == SwapState::ADAPTOR_XFG_SPENT; }), "Bob's record completes");
  check(swap.ledger.claims == 1 && noteSpends(swap, false) == claimTransactions() && noteSpends(swap, true) == 0, "one claim on each chain");
  check(!swap.alice.current().params().ringTxBroadcast && !swap.bob.current().params().ringTxBroadcast,
        "no joint-key spend was tried");
}

static void testClaim() {
  DaemonSwap swap("a full swap");
  runToTheClaim(swap);
}

static void testClaimWithHeaderProofs() {
  DaemonSwap swap("a full swap with SPV", true);
  runToTheClaim(swap);
}

static void mineTo(DaemonSwap& swap, uint32_t height) {
  if (height > swap.world.chain.height) swap.world.chain.mine(height - swap.world.chain.height);
}

static void testRefundWhenAliceIsGone() {
  DaemonSwap swap("Alice leaves after the funding");
  check(swap.runUntilAlice(SwapState::ADAPTOR_ESCROW_FUNDED), "the escrow is funded");
  swap.alice.silent = true;
  swap.bob.watchesTimeouts = true;
  const uint32_t refundHeight = swap.bob.current().params().noteEscrow.refundHeight;
  mineTo(swap, refundHeight - 1);
  swap.bob.turn();
  check(!swap.bob.daemon->refund(SWAP_ID), "a refund before its height is refused");
  check(!swap.alice.daemon->refund(SWAP_ID), "Alice's record stays open while the swap can proceed");
  check(swap.world.chain.spends.empty(), "nothing is spent early");
  mineTo(swap, refundHeight);
  swap.bob.turn();
  check(noteSpends(swap, true) == 1, "the timeout check refunds the notes");
  swap.bob.restart();
  check(swap.runUntil([&] { return swap.bob.state() == SwapState::ADAPTOR_REFUNDED; }, 6), "Bob's record closes");
  check(noteSpends(swap, false) == 0 && swap.world.chain.spends.size() == 1, "the notes are spent once");
  check(swap.alice.daemon->refund(SWAP_ID) && swap.alice.state() == SwapState::ADAPTOR_REFUNDED,
        "Alice, who locked nothing, can close her record");
}

static void testAliceClaimsWithoutConfirmations() {
  DaemonSwap swap("an unconfirmed counterparty claim near the refund height");
  check(swap.runUntil([&] { return swap.ledger.claimedAt != 0; }), "Bob claims the counterparty coin");
  swap.bob.silent = true;
  swap.alice.watchesTimeouts = true;
  const auto keepUnconfirmed = [&] { swap.ledger.claimedAt = swap.world.chain.counterpartyHeight; };
  const uint32_t refundHeight = swap.alice.current().params().noteEscrow.refundHeight;
  mineTo(swap, refundHeight - XFG_URGENT_CLAIM_BLOCKS - 1);
  keepUnconfirmed();
  swap.alice.turn();
  check(swap.world.chain.spends.empty(), "Alice waits while there is time");
  mineTo(swap, refundHeight - XFG_URGENT_CLAIM_BLOCKS);
  keepUnconfirmed();
  swap.alice.turn();
  check(noteSpends(swap, false) == claimTransactions(), "twelve blocks before the refund height she claims on t alone");
  check(swap.alice.state() == SwapState::ADAPTOR_CTR_LOCKED, "a sent claim is not a confirmed one");
  mineTo(swap, refundHeight);
  keepUnconfirmed();
  swap.alice.turn();
  check(swap.alice.state() == SwapState::ADAPTOR_XFG_SPENT, "her record completes without counterparty confirmations");
}

static void testBobStopsOnceHeRefunds() {
  DaemonSwap swap("a refund with a counterparty lock in place");
  check(swap.runUntil([&] { return swap.bob.state() == SwapState::ADAPTOR_CTR_LOCKED; }), "Bob knows the lock");
  swap.bob.watchesTimeouts = true;
  mineTo(swap, swap.bob.current().params().noteEscrow.refundHeight);
  swap.bob.turn();
  check(noteSpends(swap, true) == 1 && swap.ledger.claims == 0, "Bob takes one leg only");
}

static void testAliceKeepsAnUnfinishedRecord() {
  DaemonSwap swap("an operator closes Alice's record");
  check(swap.runUntil([&] { return NoteEscrowDriver::usesNotes(swap.alice.current().params()); }), "Alice holds the terms");
  check(!swap.alice.daemon->refund(SWAP_ID) && swap.alice.state() == SwapState::ADAPTOR_KEYS_EXCHANGED,
        "it stays open before the refund height");
  mineTo(swap, swap.alice.current().params().noteEscrow.refundHeight);
  swap.alice.edit([](SwapParams& params) { params.ctrLockAttempted = true; });
  check(!swap.alice.daemon->refund(SWAP_ID) && swap.alice.state() == SwapState::ADAPTOR_KEYS_EXCHANGED,
        "it stays open while a lock may exist");
  swap.alice.edit([](SwapParams& params) { params.ctrLockAttempted = false; });
  check(swap.alice.daemon->refund(SWAP_ID) && swap.alice.state() == SwapState::FAILED, "it closes when nothing was locked");
}

static void testReorganizedCounterpartyClaimHoldsTheNotes() {
  DaemonSwap swap("the counterparty claim loses its confirmations");
  check(swap.runUntilAlice(SwapState::ADAPTOR_SECRET_REVEALED), "Alice learns t");
  swap.ledger.claimedAt = swap.world.chain.counterpartyHeight;
  swap.alice.turn();
  check(swap.world.chain.spends.empty(), "she waits for the claim to confirm again");
}

static void testAliceClaimsWithTheRevealedSecret() {
  DaemonSwap swap("t arrives from the peer while the counterparty node is down");
  check(swap.runUntilAlice(SwapState::ADAPTOR_CTR_LOCKED), "Alice locks");
  const SwapParams bob = swap.bob.withSecrets().params();
  PeerMessage reveal;
  reveal.type = PeerMessageType::SECRET_REVEAL;
  reveal.swapId = SWAP_ID;
  reveal.secretReveal.adaptorSecret = bob.adaptorSecret;
  check(signPeerMessage(reveal, bob.ourSwapPubKey, bob.ourSwapSecKey), "the reveal is signed");
  check(SwapDaemonTestAccess::handle(*swap.alice.daemon, reveal), "Alice takes t, which opens T");
  swap.ledger.answers = false;
  mineTo(swap, swap.alice.current().params().noteEscrow.refundHeight - XFG_URGENT_CLAIM_BLOCKS);
  swap.alice.turn();
  check(noteSpends(swap, false) == claimTransactions(), "she claims the notes");
}

static bool refundCommand(DaemonParty& party, const std::string& flag) {
  RpcServer server(*party.daemon, party.chainAndWallet.logger, std::string(64, 'a'));
  const std::string request = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"refund\",\"params\":{\"swap_id\":\"") +
                              SWAP_ID + "\"" + flag + "}}";
  return !Common::JsonValue::fromString(RpcServerTestAccess::dispatch(server, request)).contains("error");
}

static void testLostCounterpartyClaim() {
  DaemonSwap swap("Bob's counterparty claim never confirms");
  check(swap.runUntil([&] { return swap.ledger.claimedAt != 0; }), "Bob claims the counterparty coin");
  swap.alice.silent = true;
  swap.bob.watchesTimeouts = true;
  swap.ledger.claimedAt = 0;
  const SwapParams params = swap.bob.current().params();
  mineTo(swap, params.noteEscrow.refundHeight);
  swap.bob.turn();
  check(swap.world.chain.spends.empty() && !swap.bob.daemon->refund(SWAP_ID), "a sent claim holds the refund");
  swap.world.chain.counterpartyHeight = params.ctrTimeoutBlock + CONFIRMATIONS;
  check(!swap.bob.daemon->refund(SWAP_ID, true), "the counterparty timeout must be buried");
  swap.world.chain.counterpartyHeight = params.ctrTimeoutBlock + CONFIRMATIONS + 1;
  swap.ledger.claimedAt = swap.world.chain.counterpartyHeight - 1;
  check(!swap.bob.daemon->refund(SWAP_ID, true), "a claim with a confirmation holds the refund");
  swap.ledger.claimedAt = 0;
  swap.ledger.answers = false;
  check(!swap.bob.daemon->refund(SWAP_ID, true), "a silent counterparty node holds the refund");
  swap.ledger.answers = true;
  check(swap.world.chain.spends.empty(), "nothing was spent so far");
  for (const char* flag : {"", ",\"ctr_claim_lost\":false", ",\"ctr_claim_lost\":\"true\"", ",\"ctr_claim_lost\":1"})
    check(!refundCommand(swap.bob, flag) && swap.world.chain.spends.empty(), "only an explicit true lifts the hold");
  check(refundCommand(swap.bob, ",\"ctr_claim_lost\":true") && noteSpends(swap, true) == 1, "the operator lifts the hold");
  check(swap.runUntil([&] { return swap.bob.state() == SwapState::ADAPTOR_REFUNDED; }, 6), "the refund completes by itself");
  check(swap.ledger.claims == 1, "Bob does not claim the counterparty coin again");
}

int main(int argc, char** argv) {
  const std::map<std::string, std::vector<void (*)()>> parts = {
      {"lock", {testSwapReachesTheLock}},
      {"gates", {testAliceKeepsAnUnfinishedRecord, testLockTermsAreChecked, testFundingWaitsForTheHost, testFundingNoticeNeedsNotes}},
      {"newswaps", {testNodeTipCarriesItsBlockTime, testNewSwapTermsAreChecked, testTheLockCarriesTheCounterpartySideOfTheFee, testTheFeeIsStatedBeforeTheSwapStarts, testAcceptChecksTheTerms, testOldRecordsAreNeverFunded}},
      {"claim", {testClaim}},
      {"spv", {testClaimWithHeaderProofs}},
      {"refund", {testRefundWhenAliceIsGone, testBobStopsOnceHeRefunds}},
      {"urgent", {testAliceClaimsWithoutConfirmations}},
      {"revealed", {testAliceClaimsWithTheRevealedSecret, testReorganizedCounterpartyClaimHoldsTheNotes}},
      {"lost", {testLostCounterpartyClaim}},
      {"refusals", {testRepeatedMessagesWriteNothing, testLockWaitsForTheDriverGate, testJointKeyMessagesAreRefused}},
  };
  const std::string chosen = argc > 1 ? argv[1] : "lock";
  if (!parts.count(chosen)) return std::printf("usage: test_note_swap_daemon <part>\n"), 1;
  for (void (*test)() : parts.at(chosen)) test();
  std::printf("%d checks, 0 failures\n", g_checks);
  return 0;
}
