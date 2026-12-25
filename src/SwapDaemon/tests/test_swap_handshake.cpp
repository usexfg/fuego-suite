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

#include "SwapDaemon/NoteSwapSession.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapP2P.h"
#include "SwapDaemon/SwapPeerProtocol.h"
#include "Logging/ConsoleLogger.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>

using namespace XfgSwap;

namespace XfgSwap {
struct SwapDaemonTestAccess {
  static bool handle(SwapDaemon& daemon, const PeerMessage& message) { return daemon.handlePeerMessage(message); }
  static std::string bindAcceptance(SwapStateMachine& sm) { return SwapDaemon::bindAcceptance(sm); }
  static void registerChain(SwapDaemon& daemon, SwapPair pair, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(pair, std::move(client));
  }
  static void attachSender(SwapDaemon& daemon) {
    daemon.m_p2p = std::make_unique<SwapP2P>(0, "127.0.0.1", daemon.m_logger);
  }
};
}  // namespace XfgSwap

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (condition) return;
  ++g_failures;
  std::printf("FAIL: %s\n", label);
}

class HashLockChain : public IChainClient {
public:
  std::string chainName() const override { return "BCH"; }
  ChainClientResult lock(const SwapParams&) override { return ChainClientResult::fail("not used"); }
  ChainClientResult verifyLock(const SwapParams&) override { return ChainClientResult::fail("not used"); }
  ChainClientResult claim(const SwapParams&) override { return ChainClientResult::fail("not used"); }
  ChainClientResult refund(const SwapParams&) override { return ChainClientResult::fail("not used"); }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::fail("not used");
  }
};

static const char* const SWAP_ID = "handshake-swap";
static const char* const ENCRYPTION_KEY = "handshake-test-encryption-key";

struct Party {
  std::filesystem::path directory;
  std::unique_ptr<SwapDaemon> daemon;

  Party(const std::filesystem::path& dir, SwapRole role, const std::string& peerEndpoint, Logging::ILogger& logger)
      : directory(dir), daemon(std::make_unique<SwapDaemon>("127.0.0.1", 1, dir.string(), logger)) {
    SwapDaemonTestAccess::registerChain(*daemon, SwapPair::BCH, std::make_unique<HashLockChain>());
    SwapDaemonTestAccess::attachSender(*daemon);
    daemon->database().setEncryptionKey(ENCRYPTION_KEY);
    SwapParams params{};
    params.swapId = SWAP_ID;
    params.pair = SwapPair::BCH;
    params.role = role;
    params.xfgAmount = 1000000000;
    params.ctrAmount = 5000000;
    params.lockType = SwapLockType::PTLC_HTLC_BRIDGE;
    params.peerEndpoint = peerEndpoint;
    Crypto::generate_keys(params.ourSwapPubKey, params.ourSwapSecKey);
    check(daemon->database().saveSwap(SwapStateMachine(params)), "the swap record is stored");
  }

  SwapStateMachine load() {
    SwapStateMachine sm;
    check(daemon->database().loadSwap(SWAP_ID, sm), "the swap record loads");
    return sm;
  }

  void accept() {
    SwapStateMachine sm = load();
    check(SwapDaemonTestAccess::bindAcceptance(sm).empty() && daemon->database().saveSwap(sm), "the swap is accepted");
  }
};

// Receives what a party sends on one tick and hands it to the other party.
class Wire {
public:
  Wire(uint16_t port, Logging::LoggerRef& logger) : m_listener(port, "127.0.0.1", logger) {
    check(m_listener.start(), "the peer listener starts");
  }

  std::vector<PeerMessage> tick(Party& sender, size_t expected) {
    sender.daemon->processSwap(SWAP_ID);
    std::vector<PeerMessage> received;
    SwapMessage frame;
    while (received.size() < expected && m_listener.waitForMessage(SwapMsgType::PEER_PROTOCOL, SWAP_ID, frame, 5000)) {
      PeerMessage message;
      check(deserializePeerMessage(frame.payload, message), "a handshake message parses");
      received.push_back(message);
    }
    check(received.size() == expected, "every message of the tick arrives");
    if (expected == 0)
      check(!m_listener.waitForMessage(SwapMsgType::PEER_PROTOCOL, SWAP_ID, frame, 300), "nothing is sent");
    return received;
  }

private:
  SwapP2P m_listener;
};

static const PeerMessage& find(const std::vector<PeerMessage>& messages, PeerMessageType type) {
  for (const PeerMessage& message : messages)
    if (message.type == type) return message;
  static const PeerMessage missing{};
  check(false, "the expected message type was sent");
  return missing;
}

static bool sameKey(const Crypto::PublicKey& a, const Crypto::PublicKey& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

static void testHandshake(const std::filesystem::path& base, Logging::ILogger& log) {
  Logging::LoggerRef logger(log, "handshake");
  constexpr uint16_t PORT = 38917;
  const std::string endpoint = "127.0.0.1:" + std::to_string(PORT);
  Wire wire(PORT, logger);
  Party alice(base / "alice", SwapRole::ALICE, endpoint, log);
  Party bob(base / "bob", SwapRole::BOB, endpoint, log);

  SwapStateMachine early = bob.load();
  check(SwapDaemonTestAccess::bindAcceptance(early).find("KEY_EXCHANGE") != std::string::npos && early.currentState() == SwapState::INITIATED,
        "accept refuses a swap whose peer key is zero");
  check(!bob.daemon->accept(SWAP_ID).success && bob.load().currentState() == SwapState::INITIATED,
        "so does the accept command");

  const PeerMessage aliceKey = find(wire.tick(alice, 1), PeerMessageType::KEY_EXCHANGE);
  const PeerMessage bobKey = find(wire.tick(bob, 1), PeerMessageType::KEY_EXCHANGE);
  check(SwapDaemonTestAccess::handle(*bob.daemon, aliceKey) && SwapDaemonTestAccess::handle(*alice.daemon, bobKey),
        "both keys are bound");
  check(bob.load().currentState() == SwapState::INITIATED && alice.load().currentState() == SwapState::INITIATED,
        "a key exchange leaves the swap waiting for accept");
  check(sameKey(bob.load().params().peerSwapPubKey, alice.load().params().ourSwapPubKey), "Bob holds Alice's key");

  const uint64_t version = bob.load().recordVersion();
  check(SwapDaemonTestAccess::handle(*bob.daemon, aliceKey) && bob.load().recordVersion() == version,
        "an identical key exchange succeeds and writes nothing");
  PeerMessage tampered = aliceKey;
  tampered.signature.data[0] ^= 1;
  check(!SwapDaemonTestAccess::handle(*bob.daemon, tampered), "a repeat with a broken signature is refused");
  PeerMessage stranger = aliceKey;
  Crypto::SecretKey strangerSecret;
  Crypto::generate_keys(stranger.keyExchange.swapPubKey, strangerSecret);
  signPeerMessage(stranger, stranger.keyExchange.swapPubKey, strangerSecret);
  check(!SwapDaemonTestAccess::handle(*bob.daemon, stranger), "another key is refused once one is bound");

  bob.accept();
  const SwapStateMachine accepted = bob.load();
  check(accepted.currentState() == SwapState::ADAPTOR_KEYS_EXCHANGED &&
            !sameKey(accepted.params().adaptorPoint, Crypto::PublicKey{}),
        "accept creates T");

  wire.tick(bob, 2);
  const std::vector<PeerMessage> repeated = wire.tick(bob, 2);
  const PeerMessage adaptor = find(repeated, PeerMessageType::ADAPTOR_EXCHANGE);
  check(sameKey(adaptor.adaptorExchange.adaptorPoint, accepted.params().adaptorPoint),
        "Bob sends the same T again after a lost message");
  check(SwapDaemonTestAccess::handle(*alice.daemon, adaptor) &&
            sameKey(alice.load().params().adaptorPoint, accepted.params().adaptorPoint),
        "Alice binds T before she accepts");
  const uint64_t aliceVersion = alice.load().recordVersion();
  check(SwapDaemonTestAccess::handle(*alice.daemon, adaptor) && alice.load().recordVersion() == aliceVersion,
        "an identical adaptor bundle succeeds and writes nothing");
  alice.accept();
  check(sameKey(alice.load().params().adaptorPoint, accepted.params().adaptorPoint) &&
            sameKey(alice.load().params().escrowPubKey, accepted.params().escrowPubKey),
        "Alice's accept keeps T and the joint key");

  wire.tick(alice, 0);
  SwapStateMachine answered = bob.load();
  MsgNoteTerms terms;
  check(NoteSwapSession(answered.params(), nullptr).planAsFunder(1000, terms), "Bob plans the notes");
  for (NoteEscrowNote& entry : answered.params().noteEscrow.notes) entry.peerImagesAccepted = true;
  check(bob.daemon->database().saveSwap(answered), "Alice's key images are recorded");
  wire.tick(bob, 0);
}

int main() {
  const std::filesystem::path base =
      std::filesystem::temp_directory_path() /
      ("xfg-handshake-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(base);
  Logging::ConsoleLogger log(Logging::FATAL);
  testHandshake(base, log);
  std::filesystem::remove_all(base);
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
