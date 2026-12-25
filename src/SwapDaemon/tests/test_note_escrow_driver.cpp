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

#include "SwapDaemon/NoteEscrowDriver.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "Logging/ILogger.h"
#include "crypto/crypto.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>

using namespace XfgSwap;

static int g_checks = 0;
static std::string g_run = "setup";

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (condition) return;
  std::printf("FAIL [%s]: %s\n%d checks, 1 failure\n", g_run.c_str(), label.c_str(), g_checks);
  std::exit(1);
}

static const char* const ENCRYPTION_KEY = "0123456789abcdef0123456789abcdef";
constexpr uint64_t COIN = 10000000ULL;
constexpr uint64_t SWAP_AMOUNT = 4 * COIN;
constexpr uint32_t CONFIRMATIONS = 6;
constexpr SwapPair PAIR = SwapPair::BCH;
constexpr size_t RING_SIZE = 9;

struct Crash {};
enum class FaultKind { None, CrashBefore, CrashAfter, ReadFails };

// Fails the chosen call out of every numbered call a run makes.
struct Faults {
  FaultKind kind = FaultKind::None;
  size_t target = 0;
  size_t effects = 0;
  size_t reads = 0;
  bool fired = false;

  void around(const std::function<void()>& effect) {
    const bool hit = effects++ == target;
    if (hit && kind == FaultKind::CrashBefore) crash();
    effect();
    if (hit && kind == FaultKind::CrashAfter) crash();
  }
  bool readFails() {
    const bool hit = reads++ == target && kind == FaultKind::ReadFails;
    fired = fired || hit;
    return hit;
  }

private:
  void crash() {
    fired = true;
    throw Crash{};
  }
};

struct FakeTx {
  std::vector<TxOutputInfo> outputs;
  std::vector<uint64_t> globalIndexes;
  uint64_t unlockTime = 0;
  uint32_t minedAt = 0;
  bool dropped = false;
};

struct Spend {
  std::set<std::string> images;
  bool isRefund = false;
  uint32_t minedAt = 0;
};

struct FakeChain {
  uint32_t height = 100000;
  uint8_t majorVersion = 11;
  uint64_t counterpartyHeight = 800000;
  uint64_t minedSeconds = 0;
  std::map<std::string, FakeTx> transactions;
  std::map<uint64_t, std::vector<Crypto::PublicKey>> outputs;
  std::map<std::string, Spend> spends;
  std::map<std::string, std::string> spentImages;
  std::map<std::string, uint32_t> refundHeights;

  static Crypto::PublicKey randomKey() {
    Crypto::PublicKey key;
    Crypto::SecretKey secret;
    Crypto::generate_keys(key, secret);
    return key;
  }

  FakeChain() {
    static const std::vector<Crypto::PublicKey> decoys = [] {
      std::vector<Crypto::PublicKey> keys;
      for (size_t i = 0; i < 40; ++i) keys.push_back(randomKey());
      return keys;
    }();
    for (uint64_t amount : {1 * COIN, 3 * COIN}) outputs[amount] = decoys;
  }

  void place(FakeTx& tx) {
    tx.globalIndexes.clear();
    for (const TxOutputInfo& output : tx.outputs) {
      outputs[output.amount].push_back(output.targetKey);
      tx.globalIndexes.push_back(outputs[output.amount].size() - 1);
    }
    tx.minedAt = height;
  }

  void mine(uint32_t blocks) {
    for (auto& entry : transactions)
      if (entry.second.minedAt == 0 && !entry.second.dropped) place(entry.second);
    for (auto& entry : spends)
      if (entry.second.minedAt == 0) entry.second.minedAt = height;
    height += blocks;
    minedSeconds += blocks * 160;
    counterpartyHeight += minedSeconds / 600;
    minedSeconds %= 600;
  }

  // Unmines the funding; `moves` gives its outputs new indexes when it is mined again.
  void reorganize(bool moves) {
    for (auto& entry : transactions) {
      FakeTx& tx = entry.second;
      if (tx.minedAt == 0) continue;
      if (moves) {
        for (size_t i = 0; i < tx.outputs.size(); ++i) outputs[tx.outputs[i].amount][tx.globalIndexes[i]] = randomKey();
        tx.minedAt = 0;
      } else {
        tx.minedAt = height;
      }
    }
  }

  bool confirmations(const std::string& id, uint32_t& count) const {
    const auto tx = transactions.find(id);
    if (tx != transactions.end() && !tx->second.dropped) {
      count = tx->second.minedAt ? height - tx->second.minedAt : 0;
      return true;
    }
    const auto spend = spends.find(id);
    if (spend == spends.end()) return false;
    count = spend->second.minedAt ? height - spend->second.minedAt : 0;
    return true;
  }

  bool ringSignatureHolds(const CryptoNote::Transaction& tx, size_t index, const CryptoNote::KeyInput& input) const {
    Crypto::Hash prefix;
    CryptoNote::getObjectHash(*static_cast<const CryptoNote::TransactionPrefix*>(&tx), prefix);
    std::vector<const Crypto::PublicKey*> ring;
    for (uint32_t position : CryptoNote::relative_output_offsets_to_absolute(input.outputIndexes)) {
      if (position >= outputs.at(input.amount).size()) return false;
      ring.push_back(&outputs.at(input.amount)[position]);
    }
    return tx.signatures[index].size() == ring.size() &&
           Crypto::check_ring_signature(prefix, input.keyImage, ring, tx.signatures[index].data());
  }

  bool relay(const std::string& txHex) {
    CryptoNote::BinaryArray blob;
    CryptoNote::Transaction tx;
    if (!Common::fromHex(txHex, blob) || !CryptoNote::fromBinaryArray(tx, blob)) return false;
    Crypto::Hash hash;
    CryptoNote::getObjectHash(tx, hash);
    Spend spend;
    for (size_t i = 0; i < tx.inputs.size(); ++i) {
      if (tx.inputs[i].type() == typeid(CryptoNote::KeyInput)) {
        const auto& input = boost::get<CryptoNote::KeyInput>(tx.inputs[i]);
        if (!ringSignatureHolds(tx, i, input)) return false;
        spend.images.insert(Common::podToHex(input.keyImage));
      } else {
        const auto& input = boost::get<CryptoNote::TransactionInputSwapNoteRefund>(tx.inputs[i]);
        if (height < input.refundHeight) return false;
        spend.isRefund = true;
        spend.images.insert(Common::podToHex(input.keyImage));
      }
    }
    const std::string id = Common::podToHex(hash);
    if (spends.count(id)) return true;
    for (const std::string& image : spend.images)
      if (spentImages.count(image)) return false;
    for (const std::string& image : spend.images) spentImages[image] = id;
    spends[id] = spend;
    return true;
  }
};

struct FakeCounterpartyChain {
  size_t locks = 0;
  uint64_t lockedAt = 0;
  uint64_t timeout = 0;
  bool claimed = false;
  bool refunded = false;
  bool claimConfirmed = false;
  Crypto::SecretKey revealed{};
};

struct World {
  FakeChain chain;
  FakeCounterpartyChain counterparty;
  size_t fundingCalls = 0;
  bool walletReportsFailure = false;
  bool walletSendsNothing = false;
  uint64_t fundingUnlockTime = 0;
  uint64_t bobBalance = 100 * COIN;
  std::function<ChainClientResult()> lockOutcome;
  std::function<void(const SwapParams&)> onLock;
};

static std::map<std::string, CryptoNote::AccountPublicAddress>& addressBook() {
  static std::map<std::string, CryptoNote::AccountPublicAddress> book = [] {
    std::map<std::string, CryptoNote::AccountPublicAddress> entries;
    for (const char* name : {"alice", "bob"})
      entries[name] = {FakeChain::randomKey(), FakeChain::randomKey()};
    return entries;
  }();
  return book;
}

struct LogHistory : Logging::ILogger {
  std::string text;
  void operator()(const std::string&, Logging::Level, boost::posix_time::ptime, const std::string& body) override {
    text += body;
  }
};

struct Party : NoteEscrowNode, NoteEscrowWallet, NoteEscrowCounterparty, NoteEscrowHost {
  World& world;
  Faults& faults;
  std::string name;
  SwapStateMachine stored{SwapParams{}};
  std::deque<std::string> inbox;
  Party* peer = nullptr;
  bool reloadsThroughJson = true;
  bool silent = false;
  bool conflictOnNextSave = false;
  uint64_t feeFloor = 8000;
  LogHistory logger;
  std::unique_ptr<NoteEscrowDriver> driver;

  Party(World& w, Faults& f, const std::string& n) : world(w), faults(f), name(n) { restart(); }

  void restart() { driver.reset(new NoteEscrowDriver(*this, *this, *this, *this, logger)); }

  // The round trip through the encrypted JSON is slow, so only a crash pays for it.
  void restartFromDisk() {
    restart();
    inbox.clear();
    if (!reloadsThroughJson) return;
    stored.setEncryptionKey(ENCRYPTION_KEY);
    const std::string json = stored.serialize();
    check(!json.empty(), "the stored record serializes");
    stored = SwapStateMachine::deserialize(json);
    stored.setEncryptionKey(ENCRYPTION_KEY);
    stored.decryptStoredSecret();
  }

  bool tip(NoteChainTip& tip) override {
    tip.height = world.chain.height;
    tip.majorVersion = world.chain.majorVersion;
    return !faults.readFails();
  }
  NodeLookup transaction(const std::string& id, TransactionLookup& found) override {
    if (faults.readFails()) return NodeLookup::Error;
    const auto tx = world.chain.transactions.find(id);
    if (tx == world.chain.transactions.end() || tx->second.dropped) return NodeLookup::Missing;
    found.outputs = tx->second.outputs;
    found.unlockTime = tx->second.unlockTime;
    return NodeLookup::Found;
  }
  bool confirmations(const std::string& id, uint32_t& count) override {
    return !faults.readFails() && world.chain.confirmations(id, count);
  }
  bool globalIndexes(const std::string& id, std::vector<uint64_t>& indexes) override {
    if (faults.readFails()) return false;
    indexes = world.chain.transactions.at(id).globalIndexes;
    return !indexes.empty();
  }
  bool randomOutputs(uint64_t amount, uint64_t count, std::vector<RandomOutputEntry>& entries) override {
    if (faults.readFails()) return false;
    const std::vector<Crypto::PublicKey>& known = world.chain.outputs[amount];
    entries.clear();
    for (size_t i = 0; i < known.size() && entries.size() < count; ++i) entries.push_back({known.size() - 1 - i, known[known.size() - 1 - i]});
    return true;
  }
  bool outputsAt(uint64_t amount, const std::vector<uint64_t>& indexes, std::vector<RandomOutputEntry>& entries) override {
    if (faults.readFails()) return false;
    entries.clear();
    for (uint64_t index : indexes) {
      const std::vector<Crypto::PublicKey>& known = world.chain.outputs[amount];
      entries.push_back({index, index < known.size() ? known[index] : Crypto::PublicKey{}});
    }
    return true;
  }
  SpentState imageState(const Crypto::KeyImage& image) override {
    if (faults.readFails()) return SpentState::Unknown;
    return world.chain.spentImages.count(Common::podToHex(image)) ? SpentState::Spent : SpentState::Unspent;
  }
  bool relay(const std::string& txHex) override {
    bool relayed = false;
    faults.around([&] { relayed = world.chain.relay(txHex); });
    return relayed;
  }

  bool spendableBalance(uint64_t& atomic) override {
    atomic = world.bobBalance;
    return !faults.readFails();
  }
  bool fundNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t, std::string& txHashHex) override {
    faults.around([&] {
      ++world.fundingCalls;
      if (world.walletSendsNothing) return;
      FakeTx tx;
      tx.unlockTime = world.fundingUnlockTime;
      TxOutputInfo change{};
      change.amount = 1 * COIN;
      change.targetKey = FakeChain::randomKey();
      tx.outputs.push_back(change);
      for (const auto& note : notes) {
        TxOutputInfo output{};
        output.amount = note.second;
        Common::podFromHex(note.first, output.targetKey);
        tx.outputs.insert(tx.outputs.begin(), output);
      }
      txHashHex = Common::podToHex(Crypto::rand<Crypto::Hash>());
      world.chain.transactions[txHashHex] = tx;
    });
    return !world.walletReportsFailure && !world.walletSendsNothing;
  }
  bool confirmedOutgoing(std::vector<FuegoRpcWire::WalletTransferRef>& transfers) override {
    if (faults.readFails()) return false;
    for (const auto& entry : world.chain.transactions) {
      if (entry.second.minedAt == 0) continue;
      FuegoRpcWire::WalletTransferRef transfer;
      transfer.txHashHex = entry.first;
      transfer.blockHeight = entry.second.minedAt;
      transfers.push_back(transfer);
    }
    return true;
  }
  bool address(std::string& text) override {
    text = name;
    return !faults.readFails();
  }

  bool height(SwapPair, uint64_t& height) override {
    height = world.chain.counterpartyHeight;
    return !faults.readFails();
  }
  ChainClientResult lock(const SwapParams& params) override {
    ChainClientResult result{};
    faults.around([&] {
      ++world.counterparty.locks;
      if (world.onLock) world.onLock(params);
      if (world.lockOutcome) {
        result = world.lockOutcome();
        return;
      }
      world.counterparty.lockedAt = world.chain.counterpartyHeight;
      world.counterparty.timeout = params.ctrTimeoutBlock;
      result.success = true;
      result.txId = "ctr-lock";
    });
    return result;
  }
  bool claimHasNoConfirmation(const SwapParams&) override { return !faults.readFails() && !world.counterparty.claimConfirmed; }

  bool save(const SwapStateMachine& sm) override {
    bool saved = false;
    faults.around([&] {
      if (conflictOnNextSave) {
        conflictOnNextSave = false;
        stored.bumpRecordVersion();
        return;
      }
      if (sm.recordVersion() != stored.recordVersion()) return;
      const_cast<SwapStateMachine&>(sm).bumpRecordVersion();
      stored = sm;
      saved = true;
    });
    return saved;
  }
  bool load(const std::string&, SwapStateMachine& sm) override {
    sm = stored;
    return true;
  }
  void send(const SwapParams& params, PeerMessage message) override {
    signPeerMessage(message, params.ourSwapPubKey, params.ourSwapSecKey);
    faults.around([&] { peer->inbox.push_back(serializePeerMessage(message)); });
  }
  bool parseAddress(const std::string& text, CryptoNote::AccountPublicAddress& address) override {
    const auto known = addressBook().find(text);
    if (known == addressBook().end()) return false;
    address = known->second;
    return true;
  }
  uint64_t minimumFee(size_t outputCount) override { return std::max<uint64_t>(feeFloor, 1000 * outputCount); }
  std::string fundingRefusal(const SwapParams&) override { return ""; }

  SwapStateMachine current() const { return stored; }
  static bool knowsImages(const SwapStateMachine& sm) {
    const std::vector<NoteEscrowNote>& notes = sm.params().noteEscrow.notes;
    return !notes.empty() && notes[0].note.imagesKnown;
  }
  SwapState state() { return current().currentState(); }

  std::string receive(const std::string& wire) {
    PeerMessage message;
    SwapStateMachine sm = current();
    check(deserializePeerMessage(wire, message) && verifyPeerMessage(message, sm.params().peerSwapPubKey),
          "a sent message parses and verifies");
    bool changed = false;
    const std::string refusal = driver->handleMessage(sm, message, changed);
    if (refusal.empty() && changed) save(sm);
    return refusal;
  }
  void receiveAll() {
    while (!inbox.empty()) {
      const std::string wire = inbox.front();
      inbox.pop_front();
      receive(wire);
    }
  }
};

struct Swap {
  World world;
  Faults faults;
  Party alice{world, faults, "alice"};
  Party bob{world, faults, "bob"};

  Swap() {
    alice.peer = &bob;
    bob.peer = &alice;
    uint64_t ctrWindow = 0;
    uint64_t xfgWindow = 0;
    check(automaticCounterpartyWindowBlocks(PAIR, CONFIRMATIONS, ctrWindow) &&
              automaticXfgWindowBlocks(PAIR, CONFIRMATIONS, ctrWindow, xfgWindow),
          "automatic windows exist");
    SwapParams alicePart{};
    SwapParams bobPart{};
    for (SwapParams* part : {&alicePart, &bobPart}) {
      part->swapId = "driverswap";
      part->xfgAmount = SWAP_AMOUNT;
      part->ctrAmount = 1000000;
      part->pair = PAIR;
      part->amountProtocolVersion = 2;
      part->requiredConfirmations = CONFIRMATIONS;
      part->ctrTimeoutBlock = world.chain.counterpartyHeight + ctrWindow;
      part->xfgTimeoutHeight = static_cast<uint32_t>(world.chain.height + xfgWindow);
      Crypto::generate_keys(part->ourSwapPubKey, part->ourSwapSecKey);
    }
    alicePart.role = SwapRole::ALICE;
    alicePart.xfgTimeoutHeight += 7;
    bobPart.role = SwapRole::BOB;
    alicePart.peerSwapPubKey = bobPart.ourSwapPubKey;
    bobPart.peerSwapPubKey = alicePart.ourSwapPubKey;
    Crypto::generate_keys(bobPart.adaptorPoint, bobPart.adaptorSecret);
    alicePart.adaptorPoint = bobPart.adaptorPoint;
    store(alice, alicePart);
    store(bob, bobPart);
  }

  void store(Party& party, const SwapParams& params) {
    SwapStateMachine sm(params);
    check(sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED), "the keys are exchanged");
    check(party.save(sm), "the first record is stored");
  }

  static void edit(Party& party, const std::function<void(SwapParams&)>& change) {
    SwapStateMachine sm = party.current();
    change(sm.params());
    check(party.save(sm), "an edited record is stored");
  }

  bool counterpartyLockIsBuried() const {
    return world.counterparty.lockedAt != 0 &&
           world.chain.counterpartyHeight >= world.counterparty.lockedAt + CONFIRMATIONS;
  }

  void bobClaimsCounterparty(SwapStateMachine& sm) {
    if (world.counterparty.refunded || !counterpartyLockIsBuried() || !sm.params().escrowRefundTxHex.empty()) return;
    if (!sm.params().ctrClaimAttempted) {
      if (!counterpartyWindowSufficient(PAIR, CONFIRMATIONS, world.counterparty.lockedAt, world.counterparty.timeout)) return;
      sm.params().ctrLockTxId = "ctr-lock";
      sm.params().ctrClaimAttempted = true;
      if (!sm.transition(SwapState::ADAPTOR_CTR_LOCKED) || !bob.save(sm)) return;
    }
    if (world.chain.counterpartyHeight >= world.counterparty.timeout) return;
    faults.around([&] {
      world.counterparty.claimed = true;
      world.counterparty.revealed = sm.params().adaptorSecret;
    });
  }

  void runBob() {
    bob.receiveAll();
    SwapStateMachine sm = bob.current();
    if (sm.isTerminal()) return;
    bob.driver->tick(sm);
    const SwapState state = sm.currentState();
    if (state == SwapState::ADAPTOR_PRESIGS_READY || state == SwapState::ADAPTOR_CTR_LOCKED) bobClaimsCounterparty(sm);
    if (world.chain.height >= sm.params().noteEscrow.refundHeight && !sm.params().noteEscrow.notes.empty())
      bob.driver->refund(sm, false);
  }

  void runAlice() {
    alice.receiveAll();
    SwapStateMachine sm = alice.current();
    if (sm.isTerminal()) return;
    alice.driver->tick(sm);
    if (sm.currentState() == SwapState::ADAPTOR_PRESIGS_READY) alice.driver->lockCounterparty(sm);
    if (world.counterparty.locks == 0) return;
    if (world.counterparty.claimed) {
      if (sm.params().escrowClaimTxHex.empty()) sm.params().adaptorSecret = world.counterparty.revealed;
      alice.driver->claim(sm);
    } else if (world.chain.counterpartyHeight >= world.counterparty.timeout) {
      world.counterparty.refunded = true;
    }
  }

  void turn(Party& party, void (Swap::*run)()) {
    if (party.silent) return;
    try {
      (this->*run)();
    } catch (const Crash&) {
      party.restartFromDisk();
    }
  }

  void round(uint32_t blocks = 1) {
    turn(bob, &Swap::runBob);
    turn(alice, &Swap::runAlice);
    world.chain.mine(blocks);
  }

  bool runUntil(const std::function<bool()>& reached, size_t rounds = 60) {
    for (size_t i = 0; i < rounds; ++i) {
      if (reached()) return true;
      round();
    }
    return reached();
  }

  bool runUntilStates(SwapState aliceState, SwapState bobState) {
    return runUntil([&] { return alice.state() == aliceState && bob.state() == bobState; });
  }

  uint32_t refundHeight() { return bob.current().params().xfgTimeoutHeight; }

  void runToTheEnd() {
    for (size_t i = 0; i < 45; ++i) round();
    while (world.chain.height < refundHeight() + 40) round(40);
    for (size_t i = 0; i < 10; ++i) round();
  }

  size_t spends(bool refunds) const {
    return std::count_if(world.chain.spends.begin(), world.chain.spends.end(),
                         [refunds](const std::pair<const std::string, Spend>& entry) { return entry.second.isRefund == refunds; });
  }

  bool bobCanStillRefund() {
    SwapStateMachine sm = bob.current();
    NoteSwapSession session(sm.params(), [this](const std::string& text, CryptoNote::AccountPublicAddress& address) {
      return bob.parseAddress(text, address);
    });
    SwapParams& params = sm.params();
    if (params.noteEscrow.fundingTxHash == Crypto::Hash{}) {
      std::vector<NoteFundingOutput> outputs;
      const auto& funding = *world.chain.transactions.begin();
      for (const NoteEscrowNote& entry : params.noteEscrow.notes)
        for (size_t i = 0; i < funding.second.outputs.size(); ++i)
          if (funding.second.outputs[i].targetKey == entry.note.key)
            outputs.push_back({entry.note.key, entry.note.terms.amount, uint32_t(i), uint32_t(i)});
      Crypto::Hash hash;
      Common::podFromHex(funding.first, hash);
      if (!session.recordFunding(hash, outputs)) return false;
    }
    CryptoNote::Transaction tx;
    return session.refundTransaction(addressBook()["bob"], [this](size_t n) { return bob.minimumFee(n); }, tx);
  }

  void checkOutcome() {
    check(world.fundingCalls <= 1, "at most one funding call");
    check(world.counterparty.locks <= 1, "at most one counterparty lock");
    check(world.chain.spends.size() <= 1, "the notes are spent by one transaction");
    const bool aliceGotXfg = spends(false) == 1;
    const bool bobGotXfg = spends(true) == 1;
    check(!(world.counterparty.claimed && bobGotXfg), "Bob does not get both sides");
    check(!aliceGotXfg || world.counterparty.claimed, "Alice gets the XFG only after Bob was paid");
    if (world.chain.transactions.empty()) return;
    if (aliceGotXfg || bobGotXfg) return;
    check(bobCanStillRefund(), "unspent notes stay refundable by Bob");
    const bool bobIsPaid = world.counterparty.claimed;
    check(bob.silent || (alice.silent && bobIsPaid), "live parties do not leave the notes unspent");
  }
};

// The independent restatement of what must hold on chain when Alice locks.
static void checkLockConditions(Swap& swap, const SwapParams& params) {
  const FakeChain& chain = swap.world.chain;
  const auto tx = chain.transactions.find(Common::podToHex(params.escrowTxHash));
  check(tx != chain.transactions.end() && tx->second.minedAt != 0 && chain.height - tx->second.minedAt >= 10,
        "a lock needs a funding with 10 confirmations");
  check(tx->second.unlockTime == 0, "a lock needs an unlocked funding");
  check(chain.spentImages.empty(), "a lock needs unspent notes");
  check(chain.majorVersion >= 11, "a lock needs v11");
  uint64_t paid = 0;
  for (const NoteEscrowNote& entry : params.noteEscrow.notes) {
    check(chain.outputs.at(entry.note.terms.amount)[entry.note.globalIndex] == entry.note.key,
          "a lock needs the note at its signed index");
    for (size_t i = 0; i < entry.ring.keys.size(); ++i)
      check(chain.outputs.at(entry.note.terms.amount)[entry.ring.globalIndices[i]] == entry.ring.keys[i],
            "a lock needs unchanged ring members");
    check(entry.ring.keys.size() == RING_SIZE, "a lock needs rings of 9");
    paid += entry.note.terms.amount;
  }
  check(paid == SWAP_AMOUNT, "a lock needs the full amount");
  check(counterpartyWindowSufficient(PAIR, CONFIRMATIONS, chain.counterpartyHeight, params.ctrTimeoutBlock),
        "a lock needs a long enough counterparty window");
  check(params.ctrLockAttempted, "the lock intent is on record");
}

static std::unique_ptr<Swap> newSwap(const std::string& run) {
  g_run = run;
  std::unique_ptr<Swap> swap(new Swap());
  Swap* view = swap.get();
  swap->world.onLock = [view](const SwapParams& params) { checkLockConditions(*view, params); };
  return swap;
}

static void testHappyPath(size_t& effects, size_t& reads) {
  auto swap = newSwap("happy path");
  swap->faults.effects = swap->faults.reads = 0;
  swap->runToTheEnd();
  effects = swap->faults.effects;
  reads = swap->faults.reads;
  swap->checkOutcome();
  check(swap->world.fundingCalls == 1 && swap->world.counterparty.locks == 1, "one funding and one lock");
  check(swap->spends(false) == 1 && swap->world.counterparty.claimed, "both sides are paid");
}

static void testCrashes(size_t effects, size_t shard, size_t shards) {
  size_t runs = 0;
  size_t crashes = 0;
  for (FaultKind kind : {FaultKind::CrashBefore, FaultKind::CrashAfter}) {
    for (int silentParty = 0; silentParty < 3; ++silentParty) {
      for (size_t target = shard; target < effects + 2; target += shards) {
        auto swap = newSwap("crash " + std::string(kind == FaultKind::CrashBefore ? "before" : "after") + " effect " +
                            std::to_string(target) + ", then silent: " + std::to_string(silentParty));
        swap->faults = Faults();
        swap->faults.kind = kind;
        swap->faults.target = target;
        swap->alice.reloadsThroughJson = swap->bob.reloadsThroughJson = silentParty == 0;
        for (size_t i = 0; i < 45; ++i) {
          swap->round();
          if (!swap->faults.fired) continue;
          swap->alice.silent = silentParty == 1;
          swap->bob.silent = silentParty == 2;
        }
        swap->runToTheEnd();
        swap->checkOutcome();
        ++runs;
        crashes += swap->faults.fired;
      }
    }
  }
  check(crashes * 10 >= runs * 9, "the injected crashes happen");
}

static void testFailedReads(size_t reads, size_t shard, size_t shards) {
  for (size_t target = shard; target < reads; target += shards) {
    auto swap = newSwap("failed read " + std::to_string(target));
    swap->faults = Faults();
    swap->faults.kind = FaultKind::ReadFails;
    swap->faults.target = target;
    swap->runToTheEnd();
    swap->checkOutcome();
  }
}

static void testReorganizations() {
  for (bool moves : {false, true}) {
    for (size_t at = 1; at < 40; ++at) {
      auto swap = newSwap("reorganization at round " + std::to_string(at) + (moves ? " moving" : " keeping") + " indexes");
      for (size_t i = 0; i < at; ++i) swap->round();
      if (moves && swap->world.counterparty.locks != 0) break;
      swap->world.chain.reorganize(moves);
      swap->runToTheEnd();
      swap->checkOutcome();
      const bool completed = swap->spends(false) == 1;
      const bool cancelled = swap->world.counterparty.locks == 0 && swap->spends(true) == 1;
      check(completed || (moves && cancelled), "a reorganization delays the swap, or moves signed notes and cancels it before the lock");
    }
  }
}

static void testSilentParties() {
  for (size_t at = 0; at < 40; at += 1) {
    for (bool aliceLeaves : {true, false}) {
      auto swap = newSwap(std::string(aliceLeaves ? "Alice" : "Bob") + " leaves at round " + std::to_string(at));
      for (size_t i = 0; i < at; ++i) swap->round();
      (aliceLeaves ? swap->alice : swap->bob).silent = true;
      swap->runToTheEnd();
      swap->checkOutcome();
    }
  }
}

static const SwapState KEYS = SwapState::ADAPTOR_KEYS_EXCHANGED;
static const SwapState FUNDED = SwapState::ADAPTOR_ESCROW_FUNDED;
static const SwapState SIGNED = SwapState::ADAPTOR_PRESIGS_READY;

static void aliceSendsHerImages(Swap& swap) {
  check(swap.runUntil([&] { return Party::knowsImages(swap.alice.current()); }, 5), "Alice made her images");
  check(!Party::knowsImages(swap.bob.current()) && !swap.bob.inbox.empty(), "Bob has yet to read them");
  swap.world.chain.counterpartyHeight += 2;
}

static void testFundingGate() {
  const auto refuses = [](const std::string& label, const std::string& reason, const std::function<void(Swap&)>& spoil) {
    auto swap = newSwap("funding gate: " + label);
    aliceSendsHerImages(*swap);
    spoil(*swap);
    swap->bob.logger.text.clear();
    for (size_t i = 0; i < 4; ++i) swap->turn(swap->bob, &Swap::runBob);
    check(swap->bob.logger.text.find(reason) != std::string::npos, "refused with \"" + reason + "\", got \"" + swap->bob.logger.text + "\"");
    check(swap->world.fundingCalls == 0, "nothing is funded");
    check(swap->bob.current().params().noteEscrow.fundingAttemptHeight == 0, "no attempt is recorded");
  };
  refuses("node below v11", "v11", [](Swap& s) { s.world.chain.majorVersion = 10; });
  refuses("balance short by the fee", "does not cover", [](Swap& s) { s.world.bobBalance = SWAP_AMOUNT; });
  refuses("too few decoys", "decoys", [](Swap& s) { s.world.chain.outputs[3 * COIN].resize(7); });
  refuses("a spent image", "unspent", [](Swap& s) {
    for (const NoteEscrowNote& e : s.alice.current().params().noteEscrow.notes)
      s.world.chain.spentImages[Common::podToHex(e.note.keyImage)] = "other";
  });
  refuses("a short counterparty window", "window is too short", [](Swap& s) { s.world.chain.counterpartyHeight += 90; });
  refuses("an XFG refund that comes too early", "outlast", [](Swap& s) { s.world.chain.height += 300; });
  refuses("another refund height", "another refund height", [](Swap& s) { Swap::edit(s.bob, [](SwapParams& p) { ++p.xfgTimeoutHeight; }); });
  refuses("a secret that does not open T", "does not open T", [](Swap& s) {
    Swap::edit(s.bob, [](SwapParams& p) { Crypto::PublicKey unused; Crypto::generate_keys(unused, p.adaptorSecret); });
  });
  refuses("our swap key does not match", "our swap key", [](Swap& s) {
    Swap::edit(s.bob, [](SwapParams& p) { p.ourSwapPubKey = FakeChain::randomKey(); });
  });
  refuses("a refund that cannot pay its fee", "refund transaction does not build", [](Swap& s) { s.bob.feeFloor = SWAP_AMOUNT; });
  refuses("a wallet without an address", "refund transaction does not build", [](Swap& s) { s.bob.name = "stranger"; });

  auto swap = newSwap("funding gate: every condition holds");
  aliceSendsHerImages(*swap);
  swap->turn(swap->alice, &Swap::runAlice);
  check(swap->world.fundingCalls == 0, "nothing is funded before the images are exchanged");
  check(swap->runUntil([&] { return swap->world.fundingCalls == 1; }, 5), "the same swap funds when nothing is spoiled");
  check(swap->bob.current().params().noteEscrow.fundingAttemptHeight != 0, "the attempt is on record");
}

static void testUnknownFundingOutcome() {
  auto swap = newSwap("the wallet reports failure after sending");
  swap->world.walletReportsFailure = true;
  swap->runToTheEnd();
  swap->checkOutcome();
  check(swap->spends(false) == 1, "the funding is found in the wallet and the swap completes");

  swap = newSwap("the wallet sent nothing");
  swap->world.walletSendsNothing = true;
  check(swap->runUntil([&] { return swap->world.fundingCalls == 1; }, 5), "the wallet is asked once");
  const uint32_t attempt = swap->bob.current().params().noteEscrow.fundingAttemptHeight;
  for (size_t i = 0; i < 20; ++i) swap->round();
  check(swap->world.fundingCalls == 1 && swap->bob.state() == KEYS, "it is not asked again and the swap is not failed");
  swap->world.chain.height = attempt + 179;
  SwapStateMachine sm = swap->bob.current();
  check(!swap->bob.driver->abandonFunding(sm), "not abandoned before 180 blocks");
  swap->world.chain.height = attempt + 180;
  FakeTx late;
  for (const NoteEscrowNote& entry : sm.params().noteEscrow.notes) {
    TxOutputInfo output{};
    output.amount = entry.note.terms.amount;
    output.targetKey = entry.note.key;
    late.outputs.push_back(output);
  }
  late.minedAt = attempt + 1;
  const std::string lateId = Common::podToHex(Crypto::rand<Crypto::Hash>());
  swap->world.chain.transactions[lateId] = late;
  sm = swap->bob.current();
  check(!swap->bob.driver->abandonFunding(sm), "not abandoned while the funding exists");
  swap->world.chain.transactions[lateId].dropped = true;
  swap->world.chain.transactions[lateId].minedAt = 0;
  const std::string image = Common::podToHex(sm.params().noteEscrow.notes[0].note.keyImage);
  swap->world.chain.spentImages[image] = "other";
  sm = swap->bob.current();
  check(!swap->bob.driver->abandonFunding(sm), "not abandoned while an image is spent");
  swap->world.chain.spentImages.clear();
  check(swap->bob.driver->abandonFunding(sm) && swap->bob.state() == SwapState::FAILED, "abandoned once nothing is left");
}

static void testSaveConflictSendsNothing() {
  auto swap = newSwap("a save conflict before funding");
  check(swap->runUntil([&] { return !swap->bob.inbox.empty() && swap->bob.current().params().noteEscrow.notes.size() == 2; }, 3),
        "Alice's images are on their way");
  swap->bob.receiveAll();
  swap->bob.conflictOnNextSave = true;
  SwapStateMachine sm = swap->bob.current();
  swap->bob.driver->tick(sm);
  check(swap->world.fundingCalls == 0, "an attempt that was not saved is not made");
  swap->runToTheEnd();
  swap->checkOutcome();
  check(swap->spends(false) == 1, "the swap completes after the conflict");

  swap = newSwap("a save conflict while planning");
  swap->bob.conflictOnNextSave = true;
  sm = swap->bob.current();
  swap->bob.driver->tick(sm);
  check(swap->alice.inbox.empty(), "nothing unsaved is sent");
}

static ChainClientResult lockThatSendsNothing() {
  ChainClientResult held;
  held.nothingSent = true;
  return held;
}

static void testLockGate() {
  const auto refuses = [](const std::string& label, const std::string& reason, const std::function<void(Swap&)>& spoil) {
    auto swap = newSwap("lock gate: " + label);
    swap->world.lockOutcome = lockThatSendsNothing;
    check(swap->runUntilStates(SIGNED, SIGNED), "both sides signed");
    check(swap->alice.driver->lockRefusal(swap->alice.current().params()).empty(), "the gate is open before it is spoiled");
    const size_t locks = swap->world.counterparty.locks;
    spoil(*swap);
    SwapStateMachine sm = swap->alice.current();
    const std::string refusal = swap->alice.driver->lockRefusal(sm.params());
    check(refusal.find(reason) != std::string::npos, "refused with \"" + reason + "\", got \"" + refusal + "\"");
    check(!swap->alice.driver->lockCounterparty(sm) && swap->world.counterparty.locks == locks, "nothing is locked");
  };
  const auto fundingOf = [](Swap& s) -> FakeTx& { return s.world.chain.transactions.begin()->second; };
  refuses("time-locked funding", "time-locked", [&](Swap& s) { fundingOf(s).unlockTime = 1; });
  refuses("missing funding", "not found", [&](Swap& s) { fundingOf(s).dropped = true; });
  refuses("9 confirmations", "9 of 10", [&](Swap& s) { fundingOf(s).minedAt = s.world.chain.height - 9; });
  refuses("a note paid twice", "exactly once", [&](Swap& s) {
    fundingOf(s).outputs.push_back(fundingOf(s).outputs[0]);
    fundingOf(s).globalIndexes.push_back(30);
  });
  refuses("a wrong amount", "another amount", [&](Swap& s) { --fundingOf(s).outputs[0].amount; });
  refuses("a moved note", "moved", [&](Swap& s) { ++fundingOf(s).globalIndexes[0]; });
  refuses("a changed ring member", "ring members", [](Swap& s) {
    const NoteEscrowNote entry = s.alice.current().params().noteEscrow.notes[0];
    const size_t decoy = entry.ring.realIndex == 0 ? 1 : 0;
    s.world.chain.outputs[entry.note.terms.amount][entry.ring.globalIndices[decoy]] = FakeChain::randomKey();
  });
  refuses("a spent image", "unspent", [](Swap& s) {
    s.world.chain.spentImages[Common::podToHex(s.alice.current().params().noteEscrow.notes[1].note.keyImage)] = "other";
  });
  refuses("a missing presignature", "does not assemble", [](Swap& s) {
    Swap::edit(s.alice, [](SwapParams& p) { p.noteEscrow.notes[1].peerResponseReceived = false; });
  });
  refuses("a short counterparty window", "window is too short", [](Swap& s) { s.world.chain.counterpartyHeight += 90; });
  refuses("a refund that comes too early", "outlast", [](Swap& s) { s.world.chain.height += 300; });
  refuses("a node below v11", "v11", [](Swap& s) { s.world.chain.majorVersion = 10; });
  refuses("an unknown T", "T is not known", [](Swap& s) {
    Swap::edit(s.alice, [](SwapParams& p) { p.adaptorPoint = Crypto::PublicKey{}; });
  });
}

static void testLockOutcomes() {
  auto swap = newSwap("a lock with an unknown outcome");
  swap->world.lockOutcome = [] {
    ChainClientResult lost;
    lost.error = "connection lost";
    return lost;
  };
  for (size_t i = 0; i < 50; ++i) swap->round();
  check(swap->world.counterparty.locks == 1, "an unknown lock is not repeated");
  check(swap->alice.state() == SIGNED && swap->alice.current().params().ctrLockAttempted, "the intent stays on record");

  swap = newSwap("a lock that sent nothing");
  swap->world.lockOutcome = lockThatSendsNothing;
  for (size_t i = 0; i < 30; ++i) swap->round();
  check(swap->world.counterparty.locks > 1 && !swap->alice.current().params().ctrLockAttempted, "it is tried again");
}

static void testTermsAndNotices() {
  auto swap = newSwap("terms before Alice knows the heights");
  swap->runBob();
  const std::string terms = swap->alice.inbox.front();
  check(!swap->alice.receive(terms).empty(), "terms wait for the chain heights");
  SwapStateMachine sm = swap->alice.current();
  swap->alice.driver->tick(sm);
  check(swap->alice.receive(terms).empty(), "the resent terms are accepted");
  const uint64_t version = swap->alice.stored.recordVersion();
  check(swap->alice.receive(terms).empty() && swap->alice.stored.recordVersion() == version, "a repeat changes nothing");
  check(swap->alice.current().params().xfgTimeoutHeight == swap->refundHeight(), "Alice adopts the refund height");

  swap = newSwap("terms with a refund that comes too early");
  Swap::edit(swap->bob, [&](SwapParams& p) { p.xfgTimeoutHeight = swap->world.chain.height + 180; });
  sm = swap->alice.current();
  swap->alice.driver->tick(sm);
  swap->runBob();
  check(!swap->alice.receive(swap->alice.inbox.front()).empty(), "early refund terms are refused");
  check(!NoteEscrowDriver::usesNotes(swap->alice.current().params()), "nothing of them is kept");

  swap = newSwap("a second funding notice");
  check(swap->runUntilStates(FUNDED, FUNDED), "the funding confirms");
  PeerMessage notice;
  notice.type = PeerMessageType::ESCROW_FUNDED;
  notice.swapId = "driverswap";
  notice.escrowFunded.escrowTxHash = Crypto::rand<Crypto::Hash>();
  bool changed = false;
  sm = swap->alice.current();
  check(!swap->alice.driver->handleMessage(sm, notice, changed).empty() && !changed, "another hash is refused");
}

static void testLockedFundingNeverSigns() {
  auto swap = newSwap("Bob funds with a time lock");
  swap->world.fundingUnlockTime = 100500;
  swap->runToTheEnd();
  check(swap->world.counterparty.locks == 0 && swap->alice.state() == KEYS, "Alice neither signs nor locks");
}

static void testClaimIsSavedFirst() {
  auto swap = newSwap("a claim whose save fails");
  check(swap->runUntil([&] { return swap->world.counterparty.locks == 1; }), "Alice locks");
  swap->alice.silent = true;
  check(swap->runUntil([&] { return swap->world.counterparty.claimed; }), "Bob claims the counterparty coin");
  SwapStateMachine sm = swap->alice.current();
  sm.params().adaptorSecret = swap->world.counterparty.revealed;
  swap->alice.conflictOnNextSave = true;
  check(swap->alice.driver->claim(sm) == NoteSpendProgress::Refused && swap->world.chain.spends.empty(),
        "an unsaved claim is not relayed");
}

static void testRefundHold() {
  auto swap = newSwap("a refund while the counterparty claim is out");
  swap->world.lockOutcome = lockThatSendsNothing;
  check(swap->runUntilStates(SIGNED, SIGNED), "both sides signed");
  swap->alice.silent = true;
  Swap::edit(swap->bob, [](SwapParams& p) { p.ctrClaimAttempted = true; p.ctrClaimTxId = "ctr-claim"; });
  const uint32_t refundHeight = swap->refundHeight();
  const uint64_t buried = swap->bob.current().params().ctrTimeoutBlock + CONFIRMATIONS + 1;
  const auto refund = [&](bool lost) {
    SwapStateMachine sm = swap->bob.current();
    return swap->bob.driver->refund(sm, lost);
  };
  swap->world.chain.counterpartyHeight = buried;
  swap->world.chain.height = refundHeight - 1;
  check(refund(true) == NoteSpendProgress::Refused, "never before the refund height");
  swap->world.chain.height = refundHeight;
  check(refund(false) == NoteSpendProgress::Refused, "held while the claim may be out");
  swap->world.chain.counterpartyHeight = buried - 1;
  check(refund(true) == NoteSpendProgress::Refused, "held until the counterparty timeout is buried");
  swap->world.chain.counterpartyHeight = buried;
  swap->world.counterparty.claimConfirmed = true;
  check(refund(true) == NoteSpendProgress::Refused, "held when the claim confirmed");
  swap->world.counterparty.claimConfirmed = false;
  const std::string image = Common::podToHex(swap->bob.current().params().noteEscrow.notes[0].note.keyImage);
  swap->world.chain.spentImages[image] = "other";
  check(refund(true) == NoteSpendProgress::Refused, "refused when a note is spent");
  swap->world.chain.spentImages.clear();
  check(refund(true) == NoteSpendProgress::Pending && swap->spends(true) == 1, "the operator lifts the hold");
  swap->world.chain.mine(1);
  const std::string saved = swap->bob.current().params().escrowRefundTxHex;
  swap->world.chain.mine(5);
  check(refund(false) == NoteSpendProgress::Confirmed, "the saved refund is followed to 6 confirmations");
  check(swap->bob.current().params().escrowRefundTxHex == saved, "the refund bytes are not rebuilt");
}

static void testUrgentClaim() {
  auto swap = newSwap("urgent claims");
  swap->world.lockOutcome = lockThatSendsNothing;
  check(swap->runUntilStates(SIGNED, SIGNED), "both sides signed");
  SwapParams params = swap->alice.current().params();
  const uint32_t refundHeight = params.noteEscrow.refundHeight;
  check(!NoteEscrowDriver::claimIsUrgent(params, refundHeight), "not without t");
  Crypto::PublicKey unused;
  Crypto::generate_keys(unused, params.adaptorSecret);
  check(!NoteEscrowDriver::claimIsUrgent(params, refundHeight), "not with another secret");
  params.adaptorSecret = swap->bob.current().params().adaptorSecret;
  check(!NoteEscrowDriver::claimIsUrgent(params, refundHeight - 13), "not 13 blocks early");
  check(NoteEscrowDriver::claimIsUrgent(params, refundHeight - 12), "urgent 12 blocks before the refund");
}

int main(int argc, char** argv) {
  const std::string part = argc > 1 ? argv[1] : "scenarios";
  const size_t shard = argc > 3 ? std::strtoul(argv[2], nullptr, 10) : 0;
  const size_t shards = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 1;
  size_t effects = 0;
  size_t reads = 0;
  testHappyPath(effects, reads);
  if (part == "scenarios" || part == "rules") {
    testFundingGate();
    testUnknownFundingOutcome();
    testSaveConflictSendsNothing();
    testLockGate();
    testLockOutcomes();
    testTermsAndNotices();
    testLockedFundingNeverSigns();
    testClaimIsSavedFirst();
    testRefundHold();
    testUrgentClaim();
  }
  if (part == "crashes") testCrashes(effects, shard, shards);
  if (part == "scenarios" || part == "reads") testFailedReads(reads, shard, shards);
  if (part == "scenarios" || part == "peers") {
    testReorganizations();
    testSilentParties();
  }
  std::printf("%s: %zu effects and %zu reads per run, %d checks, 0 failures\n", part.c_str(), effects, reads, g_checks);
  return 0;
}
