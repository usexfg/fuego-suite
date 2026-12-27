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

#pragma once

#include "SwapDaemon/NoteEscrowDriver.h"
#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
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
#include <ctime>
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
  bool isFee = false;
  uint32_t minedAt = 0;
};

struct FakeChain {
  uint32_t height = 100000;
  uint8_t majorVersion = 11;
  uint64_t secondsSinceBlock = 0;
  uint64_t blockTime() const { return static_cast<uint64_t>(std::time(nullptr)) - secondsSinceBlock; }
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
    SwapNotePlan plan;
    planSwapNotes(SWAP_AMOUNT, plan);
    for (uint64_t amount : plan.amounts()) outputs[amount] = decoys;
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
    spend.isFee = !spend.isRefund && tx.outputs.empty();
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
  uint64_t claimedAt = 0;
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
  std::function<void(const std::string&, const std::string&)> onRelay;
  std::function<void()> afterImageRead;

  bool counterpartyClaimBuried() const {
    return counterparty.claimed && chain.counterpartyHeight >= counterparty.claimedAt + CONFIRMATIONS;
  }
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
  bool skipsFee = false;
  bool conflictOnNextSave = false;
  bool conflictOnEverySave = false;
  bool diskFails = false;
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
    tip.blockTime = world.chain.blockTime();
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
    const bool spent = world.chain.spentImages.count(Common::podToHex(image)) != 0;
    if (world.afterImageRead) world.afterImageRead();
    return spent ? SpentState::Spent : SpentState::Unspent;
  }
  bool relay(const std::string& txHex) override {
    if (skipsFee && isFeeTransaction(txHex)) return false;
    if (world.onRelay) world.onRelay(name, txHex);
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
    const auto known = addressBook().find(name);
    text = known == addressBook().end()
               ? "no address"
               : CryptoNote::getAccountAddressAsStr(CryptoNote::parameters::CRYPTONOTE_PUBLIC_ADDRESS_BASE58_PREFIX, known->second);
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
  bool claimConfirmed(const SwapParams&) override { return !faults.readFails() && world.counterpartyClaimBuried(); }

  static bool isFeeTransaction(const std::string& txHex) {
    CryptoNote::BinaryArray blob;
    CryptoNote::Transaction tx;
    return Common::fromHex(txHex, blob) && CryptoNote::fromBinaryArray(tx, blob) && tx.outputs.empty();
  }

  bool save(const SwapStateMachine& sm) override {
    bool saved = false;
    faults.around([&] {
      if (diskFails) return;
      if (conflictOnNextSave || conflictOnEverySave) {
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
  bool update(SwapStateMachine& sm, const std::function<bool(SwapStateMachine&)>& change) override {
    bool updated = false;
    faults.around([&] {
      SwapStateMachine latest = stored;
      if (diskFails || !change(latest)) return;
      latest.bumpRecordVersion();
      stored = latest;
      sm = latest;
      updated = true;
    });
    return updated;
  }
  void send(const SwapParams& params, PeerMessage message) override {
    signPeerMessage(message, params.ourSwapPubKey, params.ourSwapSecKey);
    faults.around([&] { peer->inbox.push_back(serializePeerMessage(message)); });
  }
  bool parseAddress(const std::string& text, CryptoNote::AccountPublicAddress& address) override {
    uint64_t prefix = 0;
    return CryptoNote::parseAccountAddressString(prefix, address, text);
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
