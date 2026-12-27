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

#include "FakeNoteChain.h"

#include <utility>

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
    const bool peerKeepsWriting = std::exchange(party.conflictOnEverySave, false);
    check(party.save(sm), "an edited record is stored");
    party.conflictOnEverySave = peerKeepsWriting;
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
      if (!world.counterparty.claimed) world.counterparty.claimedAt = world.chain.counterpartyHeight;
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
    if (world.counterparty.claimed && !sm.params().noteEscrow.notes.empty()) bob.driver->claim(sm);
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
      if (sm.params().noteEscrow.spends.empty()) sm.params().adaptorSecret = world.counterparty.revealed;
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
                         [refunds](const std::pair<const std::string, Spend>& entry) {
                           return !entry.second.isFee && entry.second.isRefund == refunds;
                         });
  }

  size_t feeSpends() const {
    return std::count_if(world.chain.spends.begin(), world.chain.spends.end(),
                         [](const std::pair<const std::string, Spend>& entry) { return entry.second.isFee; });
  }

  static size_t claimTransactions() {
    SwapNotePlan plan;
    planSwapNotes(SWAP_AMOUNT, plan);
    return plan.swapNotes.size();
  }

  bool claimedInFull() const { return spends(false) == claimTransactions(); }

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
    check(spends(true) <= 1 && spends(false) <= claimTransactions(), "one refund at most and no claim twice");
    const bool aliceGotXfg = spends(false) != 0;
    const bool bobGotXfg = spends(true) == 1;
    check(!(world.counterparty.claimed && bobGotXfg), "Bob does not get both sides");
    check(!aliceGotXfg || world.counterparty.claimed, "Alice gets the XFG only after Bob was paid");
    check(feeSpends() <= (world.counterparty.claimed && !bobGotXfg ? 1u : 0u),
          "the fee is paid at most once, and only when Bob was paid");
    const bool someoneCanPayTheFee = (!bob.silent && !bob.skipsFee) || (!alice.silent && !alice.skipsFee && claimedInFull());
    if (world.counterparty.claimed && !bobGotXfg && someoneCanPayTheFee)
      check(feeSpends() == 1, "a swap that paid Bob pays its fee");
    if (world.chain.transactions.empty()) return;
    if (claimedInFull() || bobGotXfg) return;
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
  check(paid == SWAP_AMOUNT + SWAP_AMOUNT / 50 + SWAP_FEE_NETWORK_NOTE, "a lock needs the full amount and the fee notes");
  check(counterpartyWindowSufficient(PAIR, CONFIRMATIONS, chain.counterpartyHeight, params.ctrTimeoutBlock),
        "a lock needs a long enough counterparty window");
  check(params.ctrLockAttempted, "the lock intent is on record");
}

// What must hold whenever a party hands a spend of the notes to the node.
static void checkRelay(Swap& swap, const std::string& sender, const std::string& txHex) {
  Party& party = sender == "alice" ? swap.alice : swap.bob;
  const SwapParams params = party.current().params();
  const bool fee = Party::isFeeTransaction(txHex);
  const bool urgent = uint64_t(swap.world.chain.height) + XFG_URGENT_CLAIM_BLOCKS >= params.noteEscrow.refundHeight;
  if (!params.escrowRefundTxHex.empty() || params.noteEscrow.spends.empty()) return;
  if (sender == "bob") {
    check(swap.world.counterpartyClaimBuried(), "Bob sends nothing that shows t before his claim is buried");
    check(fee || urgent, "Bob leaves the claims to Alice until they are late");
    return;
  }
  if (fee) {
    check(swap.spends(false) == Swap::claimTransactions(), "Alice pays the fee after every claim is out");
    return;
  }
  for (const NoteSpend& spend : params.noteEscrow.spends)
    if (spend.txHex == txHex) check(urgent || swap.world.chain.height >= spend.sendHeight, "a claim is not sent early");
}

static std::unique_ptr<Swap> newSwap(const std::string& run) {
  g_run = run;
  std::unique_ptr<Swap> swap(new Swap());
  Swap* view = swap.get();
  swap->world.onLock = [view](const SwapParams& params) { checkLockConditions(*view, params); };
  swap->world.onRelay = [view](const std::string& sender, const std::string& txHex) { checkRelay(*view, sender, txHex); };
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
  check(swap->claimedInFull() && swap->world.counterparty.claimed, "both sides are paid");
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
      const bool completed = swap->claimedInFull();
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
  refuses("stalled node", "too old", [](Swap& s) { s.world.chain.secondsSinceBlock = MAX_TIP_AGE_SEC + 60; });
  refuses("balance short by the fee", "does not cover", [](Swap& s) { s.world.bobBalance = SWAP_AMOUNT; });
  refuses("balance short by the protocol fee", "does not cover",
          [](Swap& s) { s.world.bobBalance = SWAP_AMOUNT + SWAP_AMOUNT / 100; });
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
  refuses("a refund that cannot pay its fee", "refund transaction does not build", [](Swap& s) { s.bob.feeFloor = 2 * SWAP_AMOUNT; });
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
  check(swap->claimedInFull(), "the funding is found in the wallet and the swap completes");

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
  check(swap->runUntil([&] { return !swap->bob.inbox.empty() && swap->bob.current().params().noteEscrow.notes.size() == 7; }, 3),
        "Alice's images are on their way");
  swap->bob.receiveAll();
  swap->bob.conflictOnNextSave = true;
  SwapStateMachine sm = swap->bob.current();
  swap->bob.driver->tick(sm);
  check(swap->world.fundingCalls == 0, "an attempt that was not saved is not made");
  swap->runToTheEnd();
  swap->checkOutcome();
  check(swap->claimedInFull(), "the swap completes after the conflict");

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
  refuses("a missing fee presignature", "do not assemble", [](Swap& s) {
    Swap::edit(s.alice, [](SwapParams& p) { p.noteEscrow.notes.back().peerResponseReceived = false; });
  });
  refuses("a missing presignature", "do not assemble", [](Swap& s) {
    Swap::edit(s.alice, [](SwapParams& p) { p.noteEscrow.notes[1].peerResponseReceived = false; });
  });
  refuses("a short counterparty window", "window is too short", [](Swap& s) { s.world.chain.counterpartyHeight += 90; });
  refuses("a refund that comes too early", "outlast", [](Swap& s) { s.world.chain.height += 300; });
  refuses("a node below v11", "v11", [](Swap& s) { s.world.chain.majorVersion = 10; });
  refuses("a stalled node", "too old", [](Swap& s) { s.world.chain.secondsSinceBlock = MAX_TIP_AGE_SEC + 60; });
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
  const SwapStateMachine stale = sm;
  swap->alice.diskFails = true;
  check(swap->alice.driver->claim(sm) == NoteSpendProgress::Refused && swap->world.chain.spends.empty(),
        "an unsaved claim is not relayed");

  g_run = "a claim while the peer keeps writing";
  swap->alice.diskFails = false;
  swap->alice.conflictOnEverySave = true;
  sm = stale;
  Swap::edit(swap->alice, [](SwapParams& p) { p.escrowRefundTxHex = "00"; });
  check(swap->alice.driver->claim(sm) == NoteSpendProgress::Refused && swap->world.chain.spends.empty(),
        "a stored refund forbids the claim");
  Swap::edit(swap->alice, [](SwapParams& p) { p.escrowRefundTxHex.clear(); });
  sm = stale;
  check(swap->alice.driver->claim(sm) == NoteSpendProgress::Pending, "the claim still goes out");
  for (size_t block = 0; block < 6; ++block) {
    swap->world.chain.mine(1);
    swap->alice.driver->claim(sm);
  }
  check(swap->claimedInFull() && swap->feeSpends() == 1, "every claim and the fee are on chain");
  const SwapParams stored = swap->alice.current().params();
  check(std::all_of(stored.noteEscrow.spends.begin(), stored.noteEscrow.spends.end(),
                    [](const NoteSpend& spend) { return !spend.txHex.empty() && !spend.txId.empty(); }),
        "every group's transaction is on record");
  check(stored.noteEscrow.spends.size() == Swap::claimTransactions() + 1 && Common::podToHex(stored.adaptorSecret) == Common::podToHex(swap->world.counterparty.revealed),
        "the claim and t are on record");

  g_run = "a claim saved by an older record";
  Swap::edit(swap->alice, [](SwapParams& p) {
    p.escrowClaimTxHex = p.noteEscrow.spends[0].txHex;
    p.escrowClaimTxId = p.noteEscrow.spends[0].txId;
    p.noteEscrow.spends.clear();
  });
  sm = swap->alice.current();
  const size_t onChain = swap->world.chain.spends.size();
  check(swap->alice.driver->claim(sm) != NoteSpendProgress::Refused && sm.params().noteEscrow.spends.empty() &&
            swap->world.chain.spends.size() == onChain,
        "it is relayed as it is and nothing else is signed");
}

// Bob has claimed the counterparty coin and it is buried; neither side has yet spent a note.
static std::unique_ptr<Swap> swapReadyToClaim(const std::string& run) {
  auto swap = newSwap(run);
  check(swap->runUntil([&] { return swap->world.counterparty.locks == 1; }), "Alice locks");
  swap->alice.silent = true;
  swap->bob.skipsFee = true;
  check(swap->runUntil([&] { return swap->world.counterpartyClaimBuried(); }), "Bob's claim is buried");
  swap->bob.skipsFee = false;
  swap->bob.silent = true;
  return swap;
}

static SwapStateMachine aliceKnowingTheSecret(Swap& swap) {
  SwapStateMachine sm = swap.alice.current();
  sm.params().adaptorSecret = swap.world.counterparty.revealed;
  return sm;
}

static void testClaimsAreSpreadUntilTheRefundIsNear() {
  std::set<uint32_t> delays;
  for (size_t trial = 0; trial < 12; ++trial) {
    auto swap = swapReadyToClaim("claims are spread, trial " + std::to_string(trial));
    SwapStateMachine sm = aliceKnowingTheSecret(*swap);
    const uint32_t start = swap->world.chain.height;
    check(swap->alice.driver->claim(sm) == NoteSpendProgress::Pending, "the claims are pending");
    const std::vector<NoteSpend> spends = sm.params().noteEscrow.spends;
    check(spends.size() == Swap::claimTransactions() + 1, "all claims and the fee are saved before the first is sent");
    for (size_t i = 0; i + 1 < spends.size(); ++i) {
      check(spends[i].sendHeight >= start && spends[i].sendHeight <= start + 5, "a claim waits at most five blocks");
      delays.insert(spends[i].sendHeight - start);
    }
    for (size_t block = 0; block < 5; ++block) {
      swap->world.chain.mine(1);
      swap->alice.driver->claim(sm);
    }
    check(swap->claimedInFull(), "every claim is out after five blocks");
  }
  check(delays.size() > 2, "the delays vary");

  auto swap = swapReadyToClaim("claims near the refund height");
  SwapStateMachine sm = aliceKnowingTheSecret(*swap);
  swap->world.chain.height = swap->refundHeight() - XFG_URGENT_CLAIM_BLOCKS;
  swap->alice.driver->claim(sm);
  check(swap->claimedInFull() && swap->feeSpends() == 1, "near the refund height everything goes out at once");

  for (size_t trial = 0; trial < 8; ++trial) {
    swap = swapReadyToClaim("claims still waiting when the refund comes near, trial " + std::to_string(trial));
    sm = aliceKnowingTheSecret(*swap);
    swap->world.chain.height = swap->refundHeight() - XFG_URGENT_CLAIM_BLOCKS - 1;
    swap->alice.driver->claim(sm);
    swap->world.chain.mine(1);
    swap->alice.driver->claim(sm);
    check(swap->claimedInFull(), "a waiting claim goes out at once");
  }
}

static void testTheSwapIsNotFinalWithoutItsFee() {
  auto swap = swapReadyToClaim("neither side sends the fee");
  swap->alice.skipsFee = swap->bob.skipsFee = true;
  SwapStateMachine sm = aliceKnowingTheSecret(*swap);
  for (size_t block = 0; block < 20; ++block) {
    swap->alice.driver->claim(sm);
    swap->world.chain.mine(1);
  }
  check(swap->claimedInFull() && swap->feeSpends() == 0, "Alice has every claim");
  check(swap->alice.driver->claim(sm) == NoteSpendProgress::Pending && !swap->alice.driver->claimIsConfirmed(sm.params()),
        "a swap with its fee unpaid stays open");
  swap->alice.skipsFee = false;
  swap->alice.driver->claim(sm);
  swap->world.chain.mine(10);
  check(swap->feeSpends() == 1 && swap->alice.driver->claim(sm) == NoteSpendProgress::Confirmed &&
            swap->alice.driver->claimIsConfirmed(sm.params()),
        "it closes once the fee is buried");
}

static void testEitherSidePaysTheFee() {
  for (bool aliceSkips : {true, false}) {
    auto swap = newSwap(aliceSkips ? "Alice never sends the fee" : "Bob never sends the fee");
    (aliceSkips ? swap->alice : swap->bob).skipsFee = true;
    swap->runToTheEnd();
    swap->checkOutcome();
    check(swap->claimedInFull() && swap->feeSpends() == 1, "the other side pays it");
  }

  auto swap = swapReadyToClaim("Alice is gone once Bob has claimed");
  swap->bob.silent = false;
  for (size_t round = 0; round < 3; ++round) swap->round();
  check(swap->feeSpends() == 1 && swap->spends(false) == 0, "Bob pays the fee and leaves her claims to her");
}

static void testRefundWhileThePeerWrites() {
  auto swap = newSwap("a refund while the peer keeps writing");
  swap->world.lockOutcome = lockThatSendsNothing;
  check(swap->runUntilStates(SIGNED, SIGNED), "both sides signed");
  swap->alice.silent = true;
  swap->world.chain.height = swap->refundHeight();
  const SwapStateMachine stale = swap->bob.current();
  swap->bob.conflictOnEverySave = true;
  const auto refundFromStaleRecord = [&] {
    SwapStateMachine sm = stale;
    return swap->bob.driver->refund(sm, false);
  };
  Swap::edit(swap->bob, [](SwapParams& p) { p.ctrClaimAttempted = true; });
  check(refundFromStaleRecord() == NoteSpendProgress::Refused, "a counterparty claim made meanwhile holds the refund");
  Swap::edit(swap->bob, [](SwapParams& p) { p.ctrClaimAttempted = false; p.noteEscrow.spends = {{"00", "00"}}; });
  check(refundFromStaleRecord() == NoteSpendProgress::Refused, "a claim signed meanwhile forbids the refund");
  Swap::edit(swap->bob, [](SwapParams& p) { p.noteEscrow.spends.clear(); });
  check(swap->world.chain.spends.empty(), "nothing was sent");
  check(refundFromStaleRecord() == NoteSpendProgress::Pending && swap->spends(true) == 1, "the refund still goes out");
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
  for (const NoteEscrowNote& entry : swap->bob.current().params().noteEscrow.notes)
    swap->world.chain.spentImages[Common::podToHex(entry.note.keyImage)] = "claim";
  check(refund(true) == NoteSpendProgress::Refused, "refused when every note is spent");
  swap->world.chain.spentImages.clear();
  check(refund(true) == NoteSpendProgress::Pending && swap->spends(true) == 1, "the operator lifts the hold");
  swap->world.chain.mine(1);
  const std::string saved = swap->bob.current().params().escrowRefundTxHex;
  swap->world.chain.mine(5);
  check(refund(false) == NoteSpendProgress::Confirmed, "the saved refund is followed to 6 confirmations");
  check(swap->bob.current().params().escrowRefundTxHex == saved, "the refund bytes are not rebuilt");
}

// Alice has t and claims some of the notes, although Bob's counterparty claim was lost.
static void testNotesLeftByClaimsAreRefunded() {
  auto swap = newSwap("a refund of an escrow that is partly claimed");
  swap->world.lockOutcome = lockThatSendsNothing;
  check(swap->runUntilStates(SIGNED, SIGNED), "both sides signed");
  swap->alice.silent = true;
  Swap::edit(swap->bob, [](SwapParams& p) { p.ctrClaimAttempted = true; p.ctrClaimTxId = "ctr-claim"; });
  FakeChain& chain = swap->world.chain;
  chain.counterpartyHeight = swap->bob.current().params().ctrTimeoutBlock + CONFIRMATIONS + 1;
  chain.height = swap->refundHeight();
  const std::vector<NoteEscrowNote> notes = swap->bob.current().params().noteEscrow.notes;
  const auto image = [&notes](size_t index) { return Common::podToHex(notes[index].note.keyImage); };
  const auto refund = [&swap] {
    SwapStateMachine sm = swap->bob.current();
    return swap->bob.driver->refund(sm, true);
  };
  const auto savedId = [&swap] { return swap->bob.current().params().escrowRefundTxId; };
  const auto refundedBy = [&chain](const std::string& id) { return chain.spends.at(id).images.size(); };

  chain.spentImages[image(0)] = "claim";
  check(refund() == NoteSpendProgress::Pending && refundedBy(savedId()) == notes.size() - 1,
        "the notes nobody claimed are refunded");

  const std::string overtaken = savedId();
  chain.spends.clear();
  chain.spentImages = {{image(0), "claim"}, {image(1), "claim"}};
  check(refund() == NoteSpendProgress::Pending && savedId() != overtaken && refundedBy(savedId()) == notes.size() - 2,
        "a refund that lost a note to a claim is replaced");

  const std::string replacement = savedId();
  chain.mine(6);
  check(refund() == NoteSpendProgress::Confirmed && savedId() == replacement, "it is followed to six confirmations");
  chain.spentImages.erase(image(1));
  check(refund() == NoteSpendProgress::Pending && savedId() != replacement && refundedBy(savedId()) == 1,
        "a note whose claim was reorganized away is refunded too");
  chain.mine(6);
  check(refund() == NoteSpendProgress::Confirmed, "the refund ends when no note is left");
}

static void testARefundMinedBetweenTwoReadsIsNotReplaced() {
  auto swap = newSwap("a refund mined while its notes are read");
  swap->world.lockOutcome = lockThatSendsNothing;
  check(swap->runUntilStates(SIGNED, SIGNED), "both sides signed");
  swap->alice.silent = true;
  FakeChain& chain = swap->world.chain;
  chain.height = swap->refundHeight();
  const auto refund = [&swap] {
    SwapStateMachine sm = swap->bob.current();
    return swap->bob.driver->refund(sm, false);
  };
  check(refund() == NoteSpendProgress::Pending, "the refund is saved and sent");
  const std::string saved = swap->bob.current().params().escrowRefundTxId;
  const std::map<std::string, std::string> spent = chain.spentImages;
  chain.spentImages.clear();
  size_t reads = 0;
  swap->world.afterImageRead = [&] {
    if (++reads == 1) chain.spentImages = spent;
  };
  check(refund() == NoteSpendProgress::Pending && swap->bob.current().params().escrowRefundTxId == saved,
        "the saved refund stays on record");
  swap->world.afterImageRead = nullptr;
  chain.mine(6);
  check(refund() == NoteSpendProgress::Confirmed, "and completes");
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
    testClaimsAreSpreadUntilTheRefundIsNear();
    testTheSwapIsNotFinalWithoutItsFee();
    testEitherSidePaysTheFee();
    testRefundWhileThePeerWrites();
    testRefundHold();
    testNotesLeftByClaimsAreRefunded();
    testARefundMinedBetweenTwoReadsIsNotReplaced();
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
