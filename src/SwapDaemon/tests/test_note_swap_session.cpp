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

#include "CryptoNoteCore/TransactionExtra.h"
#include "SwapDaemon/NoteSwapSession.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "crypto/SwapNote.h"
#include "crypto/SwapNoteRing.h"
#include "crypto/crypto.h"

extern "C" {
#include "crypto/crypto-ops.h"
}

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n%d checks, %d failures\n", label, g_checks, g_failures);
    std::exit(1);
  }
}

static const char* const ENCRYPTION_KEY = "0123456789abcdef0123456789abcdef";
static const char* const PAYOUT = "alice-payout";
constexpr uint64_t COIN = 10000000ULL;
constexpr uint32_t REFUND_HEIGHT = 5000;
constexpr uint32_t CURRENT_HEIGHT = 1000;

static CryptoNote::AccountPublicAddress payoutAddress() {
  static CryptoNote::AccountPublicAddress address = [] {
    CryptoNote::AccountPublicAddress a;
    Crypto::SecretKey s;
    Crypto::generate_keys(a.spendPublicKey, s);
    Crypto::generate_keys(a.viewPublicKey, s);
    return a;
  }();
  return address;
}

static bool parsePayout(const std::string& text, CryptoNote::AccountPublicAddress& address) {
  if (text != PAYOUT) return false;
  address = payoutAddress();
  return true;
}

static uint64_t feeFloor(size_t outputs) { return std::max<uint64_t>(8000, 1000 * outputs); }

struct Party {
  SwapParams params{};
  NoteSwapSession session(NoteSwapSession::Round round = NoteSwapSession::Round::Claim) {
    return NoteSwapSession(params, parsePayout, round);
  }
};

static PeerMessage signedMessage(const Party& from, PeerMessage message) {
  message.swapId = from.params.swapId;
  signPeerMessage(message, from.params.ourSwapPubKey, from.params.ourSwapSecKey);
  return message;
}

static bool deliver(const Party& from, const Party& to, PeerMessage message, PeerMessage& received) {
  message = signedMessage(from, message);
  return deserializePeerMessage(serializePeerMessage(message), received) &&
         verifyPeerMessage(received, to.params.peerSwapPubKey) && received.swapId == to.params.swapId;
}

struct Swap {
  Party alice;
  Party bob;
};

static void setUp(Swap& swap, uint64_t xfgAmount) {
  const std::string swapId = "session-swap-" + std::to_string(xfgAmount);
  for (Party* party : {&swap.alice, &swap.bob}) {
    party->params = SwapParams{};
    party->params.swapId = swapId;
    party->params.xfgAmount = xfgAmount;
    party->params.pair = SwapPair::BCH;
    Crypto::generate_keys(party->params.ourSwapPubKey, party->params.ourSwapSecKey);
  }
  swap.alice.params.role = SwapRole::ALICE;
  swap.bob.params.role = SwapRole::BOB;
  swap.alice.params.peerSwapPubKey = swap.bob.params.ourSwapPubKey;
  swap.bob.params.peerSwapPubKey = swap.alice.params.ourSwapPubKey;
  Crypto::generate_keys(swap.bob.params.adaptorPoint, swap.bob.params.adaptorSecret);
  swap.alice.params.adaptorPoint = swap.bob.params.adaptorPoint;
}

static std::vector<NoteFundingOutput> fundingOutputsOf(const Party& bob, bool fee = false) {
  std::vector<NoteFundingOutput> outputs;
  uint32_t order = static_cast<uint32_t>(bob.params.noteEscrow.notes.size());
  for (const NoteEscrowNote& entry : bob.params.noteEscrow.notes) {
    if (entry.fee != fee) continue;
    NoteFundingOutput output;
    output.key = entry.note.key;
    output.amount = entry.note.terms.amount;
    output.outputIndex = order;
    output.globalIndex = 20 + order * 3;
    outputs.push_back(output);
    --order;
  }
  return outputs;
}

static size_t escrowNotes(const Party& party) {
  size_t count = 0;
  for (const NoteEscrowNote& entry : party.params.noteEscrow.notes) count += entry.fee ? 0 : 1;
  return count;
}

static bool recordBothFundings(NoteSwapSession& session, const Party& bob, const Crypto::Hash& escrow,
                               const Crypto::Hash& fee) {
  return session.recordFunding(fee, fundingOutputsOf(bob, true), true) &&
         session.recordFunding(escrow, fundingOutputsOf(bob), false);
}

static Crypto::PublicKey randomKey() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  return pub;
}

static std::vector<SwapNoteRingMembers> ringsFor(const Party& alice, size_t ringSize) {
  std::vector<SwapNoteRingMembers> rings;
  for (const NoteEscrowNote& entry : alice.params.noteEscrow.notes) {
    SwapNoteRingMembers ring;
    for (size_t m = 0; m < ringSize; ++m) {
      ring.globalIndices.push_back(entry.note.globalIndex + 1000 * static_cast<uint32_t>(m));
      ring.keys.push_back(randomKey());
    }
    ring.realIndex = 0;
    ring.keys[0] = entry.note.key;
    rings.push_back(ring);
  }
  return rings;
}

static SwapStateMachine roundTrip(const Party& party) {
  SwapStateMachine machine(party.params);
  machine.setEncryptionKey(ENCRYPTION_KEY);
  SwapStateMachine loaded = SwapStateMachine::deserialize(machine.serialize());
  loaded.setEncryptionKey(ENCRYPTION_KEY);
  loaded.decryptStoredSecret();
  return loaded;
}

static void reloadInPlace(Party& party) {
  SwapParams reloaded = roundTrip(party).params();
  party.params.noteEscrow = reloaded.noteEscrow;
}

static bool exchangeCommitments(Swap& swap);

// Runs the exchange up to, and including, both parties' nonce commitments.
static bool agreeOnNotes(Swap& swap, size_t ringSize, std::vector<SwapNoteRingMembers>& rings,
                         const std::function<bool(Swap&)>& beforeCommit = nullptr) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  PeerMessage wire;

  MsgNoteTerms terms;
  if (!bob.planAsFunder(REFUND_HEIGHT, terms)) return false;
  PeerMessage termsMessage;
  termsMessage.type = PeerMessageType::NOTE_TERMS;
  termsMessage.noteTerms = terms;
  if (!deliver(swap.bob, swap.alice, termsMessage, wire)) return false;
  if (!alice.acceptTerms(wire.noteTerms, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty()) return false;

  const Crypto::Hash fundingTx = Crypto::rand<Crypto::Hash>();
  const Crypto::Hash feeTx = Crypto::rand<Crypto::Hash>();
  if (!recordBothFundings(bob, swap.bob, fundingTx, feeTx) || !recordBothFundings(alice, swap.bob, fundingTx, feeTx))
    return false;

  MsgNoteKeyImages bobImages;
  MsgNoteKeyImages aliceImages;
  if (!bob.makeKeyImages(bobImages) || !alice.makeKeyImages(aliceImages)) return false;
  PeerMessage imageMessage;
  imageMessage.type = PeerMessageType::NOTE_KEY_IMAGES;
  imageMessage.noteKeyImages = bobImages;
  if (!deliver(swap.bob, swap.alice, imageMessage, wire) || !alice.acceptKeyImages(wire.noteKeyImages).empty()) return false;
  imageMessage.noteKeyImages = aliceImages;
  if (!deliver(swap.alice, swap.bob, imageMessage, wire) || !bob.acceptKeyImages(wire.noteKeyImages).empty()) return false;
  if (!alice.allImagesKnown() || !bob.allImagesKnown()) return false;

  rings = ringsFor(swap.alice, ringSize);
  MsgNoteRings ringMessage;
  if (!alice.proposeRings(rings, PAYOUT, ringSize, ringMessage)) return false;
  PeerMessage ringWire;
  ringWire.type = PeerMessageType::NOTE_RINGS;
  ringWire.noteRings = ringMessage;
  if (!deliver(swap.alice, swap.bob, ringWire, wire) || !bob.acceptRings(wire.noteRings, ringSize).empty()) return false;

  if (beforeCommit && !beforeCommit(swap)) return false;
  return exchangeCommitments(swap);
}

static bool exchangeCommitments(Swap& swap) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  PeerMessage wire;
  MsgNoteNonceCommit aliceCommit;
  MsgNoteNonceCommit bobCommit;
  if (!alice.makeNonceCommit(aliceCommit) || !bob.makeNonceCommit(bobCommit)) return false;
  PeerMessage commitMessage;
  commitMessage.type = PeerMessageType::NOTE_NONCE_COMMIT;
  bool restarted = false;
  commitMessage.noteNonceCommit = aliceCommit;
  if (!deliver(swap.alice, swap.bob, commitMessage, wire) || !bob.acceptNonceCommit(wire.noteNonceCommit, restarted).empty())
    return false;
  commitMessage.noteNonceCommit = bobCommit;
  if (!deliver(swap.bob, swap.alice, commitMessage, wire) || !alice.acceptNonceCommit(wire.noteNonceCommit, restarted).empty())
    return false;
  return true;
}

static bool revealNonces(Swap& swap) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  MsgNoteNonceReveal aliceReveal;
  MsgNoteNonceReveal bobReveal;
  if (!alice.makeNonceReveal(aliceReveal) || !bob.makeNonceReveal(bobReveal)) return false;
  PeerMessage message;
  PeerMessage wire;
  message.type = PeerMessageType::NOTE_NONCE_REVEAL;
  message.noteNonceReveal = aliceReveal;
  if (!deliver(swap.alice, swap.bob, message, wire) || !bob.acceptNonceReveal(wire.noteNonceReveal).empty()) return false;
  message.noteNonceReveal = bobReveal;
  return deliver(swap.bob, swap.alice, message, wire) && alice.acceptNonceReveal(wire.noteNonceReveal).empty();
}

struct Presigs {
  MsgNotePresig alice;
  MsgNotePresig bob;
};

// The claimer signs first; the funder signs only once the claimer's partial
// responses have verified.
static bool signBoth(Swap& swap, Presigs& presigs) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  PeerMessage message;
  PeerMessage wire;
  if (!alice.makePresig(feeFloor, presigs.alice)) return false;
  message.type = PeerMessageType::NOTE_PRESIG;
  message.notePresig = presigs.alice;
  if (!deliver(swap.alice, swap.bob, message, wire) || !bob.acceptPresig(wire.notePresig, feeFloor).empty()) return false;
  return bob.makePresig(feeFloor, presigs.bob);
}

// Delivers the funder's partial responses to the claimer.
static bool exchangePresigs(Swap& swap, const Presigs& presigs) {
  NoteSwapSession alice = swap.alice.session();
  PeerMessage message;
  PeerMessage wire;
  message.type = PeerMessageType::NOTE_PRESIG;
  message.notePresig = presigs.bob;
  return deliver(swap.bob, swap.alice, message, wire) && alice.acceptPresig(wire.notePresig, feeFloor).empty();
}

static bool sameHash(const Crypto::Hash& a, const Crypto::Hash& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

static bool claimsVerify(const std::vector<CryptoNote::Transaction>& txs, const std::vector<SwapNoteRingMembers>& rings,
                         const Party& party) {
  const std::vector<NoteEscrowNote>& notes = party.params.noteEscrow.notes;
  bool all = !txs.empty() && txs.size() == rings.size() && txs.size() == notes.size();
  std::vector<SwapNoteRingMembers> feeRings;
  CryptoNote::Transaction feeTx;
  for (size_t i = 0; all && i < txs.size(); ++i) {
    if (notes[i].fee) {
      feeRings.push_back(rings[i]);
      feeTx = txs[i];
    } else {
      all = swapClaimVerifies(txs[i], rings[i]);
    }
  }
  return all && swapFeeNotesVerify(feeTx, feeRings);
}

static bool samePrefixes(const std::vector<CryptoNote::Transaction>& a, const std::vector<CryptoNote::Transaction>& b) {
  bool same = !a.empty() && a.size() == b.size();
  for (size_t i = 0; same && i < a.size(); ++i) {
    Crypto::Hash first;
    Crypto::Hash second;
    CryptoNote::getObjectHash(static_cast<const CryptoNote::TransactionPrefix&>(a[i]), first);
    CryptoNote::getObjectHash(static_cast<const CryptoNote::TransactionPrefix&>(b[i]), second);
    same = sameHash(first, second);
  }
  return same;
}

static bool oneNoteEach(const std::vector<CryptoNote::Transaction>& txs, const Party& party) {
  bool each = txs.size() == party.params.noteEscrow.notes.size();
  for (size_t i = 0; each && i < txs.size(); ++i) {
    if (party.params.noteEscrow.notes[i].fee) continue;
    each = txs[i].inputs.size() == 1 &&
           std::memcmp(&boost::get<CryptoNote::KeyInput>(txs[i].inputs[0]).keyImage,
                       &party.params.noteEscrow.notes[i].note.keyImage, sizeof(Crypto::KeyImage)) == 0;
  }
  return each;
}

static void testFullFlow(uint64_t xfgAmount, size_t expectedNotes, size_t ringSize, bool crashMidway) {
  Swap swap;
  setUp(swap, xfgAmount);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, ringSize, rings), "terms, funding, images, rings and commitments are agreed");
  check(escrowNotes(swap.alice) == expectedNotes && escrowNotes(swap.bob) == expectedNotes &&
            swap.alice.params.noteEscrow.notes.size() == swap.bob.params.noteEscrow.notes.size() &&
            swap.alice.params.noteEscrow.notes.size() > expectedNotes,
        "both parties hold the planned notes");
  if (crashMidway) {
    reloadInPlace(swap.alice);
    reloadInPlace(swap.bob);
  }
  check(revealNonces(swap), "nonces reveal against their commitments");
  if (crashMidway) {
    reloadInPlace(swap.alice);
    reloadInPlace(swap.bob);
  }
  Presigs presigs;
  check(signBoth(swap, presigs), "both parties sign every note once");
  check(exchangePresigs(swap, presigs), "peer partial responses verify");

  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  std::vector<CryptoNote::Transaction> alicePresigned;
  std::vector<CryptoNote::Transaction> bobPresigned;
  std::vector<CryptoNote::Transaction> claim;
  check(alice.claimTransactions(nullptr, alicePresigned) && bob.claimTransactions(nullptr, bobPresigned),
        "both parties assemble the presigned claim");
  check(samePrefixes(alicePresigned, bobPresigned), "both parties assemble the same presigned claims");
  check(!claimsVerify(alicePresigned, rings, swap.alice), "the presigned claim does not verify without the adaptor secret");
  check(alice.claimTransactions(&swap.bob.params.adaptorSecret, claim), "Alice completes the claim with the adaptor secret");
  check(claimsVerify(claim, rings, swap.alice), "the completed claim verifies as a ring signature");
  Crypto::SecretKey wrongSecret;
  Crypto::PublicKey wrongPublic;
  Crypto::generate_keys(wrongPublic, wrongSecret);
  std::vector<CryptoNote::Transaction> wrongClaim;
  check(!alice.claimTransactions(&wrongSecret, wrongClaim), "a wrong adaptor secret does not complete the claim");
  check(claim.size() == swap.alice.params.noteEscrow.notes.size() && oneNoteEach(claim, swap.alice),
        "each claim spends one note, its own");
}

static void testCrashAfterSigningResendsTheStoredResponses() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "the session reaches the signing step");
  MsgNoteNonceReveal revealed;
  check(swap.alice.session().makeNonceReveal(revealed), "the claimer's reveal can be sent again");
  MsgNotePresig lost;
  check(swap.alice.session().makePresig(feeFloor, lost), "the claimer signs; the message is lost");

  reloadInPlace(swap.alice);
  MsgNoteNonceReveal afterRestart;
  check(swap.alice.session().makeNonceReveal(afterRestart) && afterRestart.proofs.size() == revealed.proofs.size() &&
            std::memcmp(afterRestart.proofs.data(), revealed.proofs.data(),
                        revealed.proofs.size() * sizeof(Crypto::DLEQProof)) == 0,
        "after a restart the reveal is the stored one, though the nonce is spent");
  MsgNotePresig again;
  check(!swap.alice.session().makePresig(feeFloor, again), "a restarted claimer does not sign a second time");
  Presigs presigs;
  for (const NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    presigs.alice.responses.push_back(entry.ourResponse);
  }
  check(presigs.alice.responses.size() == lost.responses.size() &&
            std::memcmp(presigs.alice.responses.data(), lost.responses.data(),
                        lost.responses.size() * sizeof(Crypto::EllipticCurveScalar)) == 0,
        "the stored responses are the bytes that were sent");
  NoteSwapSession bob = swap.bob.session();
  check(bob.acceptPresig(presigs.alice, feeFloor).empty() && bob.makePresig(feeFloor, presigs.bob) &&
            swap.alice.session().acceptPresig(presigs.bob, feeFloor).empty(),
        "the resent responses complete the exchange");
  std::vector<CryptoNote::Transaction> claim;
  check(swap.alice.session().claimTransactions(&swap.bob.params.adaptorSecret, claim) && claimsVerify(claim, rings, swap.alice),
        "the claim verifies");
}

static void testSigningWithoutTheNonceSecretIsRefused() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "the session reaches the signing step");
  for (NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    std::memset(&entry.signer.ourNonce.secret, 0, sizeof(entry.signer.ourNonce.secret));
  }
  MsgNotePresig presig;
  check(!swap.alice.session().makePresig(feeFloor, presig) && presig.responses.empty(),
        "a nonce secret that was never decrypted signs nothing");
  check(!swap.alice.session().signedOurPresig(), "and the nonce is not marked spent");
}

static void testCooperativeRefundSignsWithoutTheAdaptor() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "the claim round reaches the signing step");
  MsgNotePresig claimPresig;
  check(swap.alice.session().makePresig(feeFloor, claimPresig), "the claimer signs the claim");

  NoteSwapSession alice = swap.alice.session(NoteSwapSession::Round::CooperativeRefund);
  NoteSwapSession bob = swap.bob.session(NoteSwapSession::Round::CooperativeRefund);
  MsgNoteRings message;
  check(!alice.proposeRings(rings, PAYOUT, 3, message), "the claimer does not propose the refund");
  check(bob.proposeRings(rings, PAYOUT, 3, message) && alice.acceptRings(message, 3).empty(),
        "the funder proposes the refund rings and payout");
  MsgNoteNonceCommit aliceCommit;
  MsgNoteNonceCommit bobCommit;
  MsgNoteNonceReveal aliceReveal;
  MsgNoteNonceReveal bobReveal;
  bool restarted = false;
  check(alice.makeNonceCommit(aliceCommit) && bob.makeNonceCommit(bobCommit) &&
            alice.acceptNonceCommit(bobCommit, restarted).empty() && bob.acceptNonceCommit(aliceCommit, restarted).empty() &&
            alice.makeNonceReveal(aliceReveal) && bob.makeNonceReveal(bobReveal) &&
            alice.acceptNonceReveal(bobReveal).empty() && bob.acceptNonceReveal(aliceReveal).empty(),
        "the refund round runs its own nonces");
  for (const NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    check(std::memcmp(&entry.signer.ourNonce.point, &entry.refundRound.signer.ourNonce.point,
                      sizeof(Crypto::PublicKey)) != 0,
          "the two rounds never share a nonce");
  }
  MsgNotePresig alicePartial;
  MsgNotePresig bobPartial;
  std::vector<CryptoNote::Transaction> refund;
  check(!bob.makePresig(feeFloor, bobPartial), "the funder does not sign first");
  check(alice.makePresig(feeFloor, alicePartial) && bob.acceptPresig(alicePartial, feeFloor).empty() &&
            bob.makePresig(feeFloor, bobPartial) && bob.claimTransactions(nullptr, refund),
        "the claimer's partial lets the funder complete the refund");
  check(claimsVerify(refund, rings, swap.alice), "the refund verifies as a ring signature without any adaptor secret");
  std::vector<CryptoNote::Transaction> withAdaptor;
  check(!bob.claimTransactions(&swap.bob.params.adaptorSecret, withAdaptor), "the refund takes no adaptor secret");
  std::vector<CryptoNote::Transaction> claim;
  check(!swap.alice.session().claimTransactions(&swap.bob.params.adaptorSecret, claim),
        "the claim round is still waiting for the funder's partials");
}

static void testCommitmentsAreStableAndRestartIsRefusedOnceSigned() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  agreeOnNotes(swap, 1, rings);
  NoteSwapSession alice = swap.alice.session();
  MsgNoteNonceCommit first;
  MsgNoteNonceCommit second;
  check(alice.makeNonceCommit(first) && alice.makeNonceCommit(second) && first.commitments == second.commitments,
        "committing twice resends the same commitments");
  revealNonces(swap);
  Presigs presigs;
  signBoth(swap, presigs);
  exchangePresigs(swap, presigs);
  MsgNoteNonceCommit fresh;
  Swap other;
  setUp(other, 13 * COIN);
  other.alice.params.swapId = swap.alice.params.swapId;
  other.alice.params.noteEscrow = swap.alice.params.noteEscrow;
  for (NoteEscrowNote& entry : other.alice.params.noteEscrow.notes) restartSigningSession(entry.note, entry);
  NoteSwapSession restarted = other.alice.session();
  check(restarted.makeNonceCommit(fresh), "a restarted peer commits again");
  bool bobRestarted = false;
  NoteSwapSession bob = swap.bob.session();
  check(!bob.acceptNonceCommit(fresh, bobRestarted).empty() && !bobRestarted,
        "a restart is refused once the peer's presignatures are held");
}

static void testNoSecondSignatureInOneSession() {
  Swap swap;
  setUp(swap, 10 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  agreeOnNotes(swap, 1, rings);
  revealNonces(swap);
  Presigs presigs;
  check(signBoth(swap, presigs), "first signature is made");
  NoteSwapSession alice = swap.alice.session();
  MsgNotePresig again;
  check(!alice.makePresig(feeFloor, again), "a second signature in the same session is refused");
  reloadInPlace(swap.alice);
  NoteSwapSession reloaded = swap.alice.session();
  check(!reloaded.makePresig(feeFloor, again), "a reloaded session cannot sign again");
}

static void testAdversarialInputs() {
  Swap swap;
  setUp(swap, 13 * COIN);
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  MsgNoteTerms terms;
  check(bob.planAsFunder(REFUND_HEIGHT, terms), "terms are planned");
  check(!bob.planAsFunder(REFUND_HEIGHT, terms), "terms cannot be planned twice");
  check(!alice.planAsFunder(REFUND_HEIGHT, terms), "the claimer cannot plan terms");

  MsgNoteTerms early = terms;
  early.refundHeight = CURRENT_HEIGHT + 5;
  check(!alice.acceptTerms(early, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "a refund height before the timelock is refused");
  MsgNoteTerms shifted = terms;
  shifted.amounts[0] += 1000;
  check(!alice.acceptTerms(shifted, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "changed amounts are refused");
  MsgNoteTerms foreignKey = terms;
  foreignKey.noteKeys[0] = randomKey();
  check(!alice.acceptTerms(foreignKey, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "a note key that is not derived is refused");
  check(alice.acceptTerms(terms, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "honest terms are accepted");
  check(!alice.acceptTerms(terms, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "terms are accepted once");

  std::vector<NoteFundingOutput> outputs = fundingOutputsOf(swap.bob);
  const Crypto::Hash fundingTx = Crypto::rand<Crypto::Hash>();
  std::vector<NoteFundingOutput> wrongKey = outputs;
  wrongKey[0].key = randomKey();
  check(!alice.recordFunding(fundingTx, wrongKey, false), "funding outputs that miss a note key are refused");
  std::vector<NoteFundingOutput> missing(outputs.begin(), outputs.end() - 1);
  check(!alice.recordFunding(fundingTx, missing, false), "funding with fewer outputs than notes is refused");
  check(bob.recordFunding(fundingTx, outputs, false) && alice.recordFunding(fundingTx, outputs, false),
        "matching funding is recorded");

  MsgNoteKeyImages bobImages;
  MsgNoteKeyImages aliceImages;
  check(bob.makeKeyImages(bobImages) && alice.makeKeyImages(aliceImages), "images are made");
  MsgNoteKeyImages noAdaptors = bobImages;
  noAdaptors.adaptorHashed.clear();
  noAdaptors.adaptorProofs.clear();
  check(!alice.acceptKeyImages(noAdaptors).empty(), "funder images without adaptors are refused");
  MsgNoteKeyImages badAdaptor = bobImages;
  badAdaptor.adaptorHashed[0] = randomKey();
  check(!alice.acceptKeyImages(badAdaptor).empty(), "a forged hashed adaptor is refused");
  MsgNoteKeyImages swapped = bobImages;
  std::swap(swapped.images[0], swapped.images[1]);
  check(!alice.acceptKeyImages(swapped).empty(), "images in the wrong note order are refused");
  MsgNoteKeyImages badProof = bobImages;
  badProof.proofs[0].response.data[0] ^= 1;
  check(!alice.acceptKeyImages(badProof).empty(), "a broken image proof is refused");
  check(alice.acceptKeyImages(bobImages).empty(), "honest funder images are accepted");
  check(!alice.acceptKeyImages(bobImages).empty(), "images are accepted once");
  check(bob.acceptKeyImages(aliceImages).empty(), "honest claimer images are accepted");
  MsgNoteKeyImages claimerWithAdaptors = aliceImages;
  claimerWithAdaptors.adaptorHashed = bobImages.adaptorHashed;
  claimerWithAdaptors.adaptorProofs = bobImages.adaptorProofs;
  NoteSwapSession freshBob = swap.bob.session();
  check(!freshBob.acceptKeyImages(claimerWithAdaptors).empty(), "claimer images carrying adaptors are refused");

  std::vector<SwapNoteRingMembers> rings = ringsFor(swap.alice, 3);
  MsgNoteRings message;
  std::vector<SwapNoteRingMembers> unsorted = rings;
  std::swap(unsorted[0].globalIndices[0], unsorted[0].globalIndices[1]);
  check(!alice.proposeRings(unsorted, PAYOUT, 3, message), "an unsorted ring is not proposed");
  std::vector<SwapNoteRingMembers> wrongReal = rings;
  wrongReal[1].keys[0] = randomKey();
  check(!alice.proposeRings(wrongReal, PAYOUT, 3, message), "a ring without the note key is not proposed");
  check(!alice.proposeRings(rings, "someone-else", 3, message), "an unparseable payout address is not proposed");
  check(!alice.proposeRings(rings, PAYOUT, 4, message), "a ring below the minimum size is not proposed");
  MsgNoteNonceCommit prematureCommit;
  check(!alice.makeNonceCommit(prematureCommit), "no nonce is committed before the rings are agreed");
  check(alice.proposeRings(rings, PAYOUT, 3, message), "sound rings are proposed");

  MsgNoteRings tampered = message;
  tampered.ringKeys[0][0] = randomKey();
  check(!bob.acceptRings(tampered, 3).empty(), "a ring that drops the note key is refused");
  MsgNoteRings noAddress = message;
  noAddress.payoutAddress = "unparseable";
  check(!bob.acceptRings(noAddress, 3).empty(), "rings with an unparseable payout address are refused");
  check(!alice.acceptRings(message, 3).empty(), "the claimer does not accept rings");
  check(bob.acceptRings(message, 3).empty(), "sound rings are accepted");

  MsgNoteNonceCommit commit;
  MsgNoteNonceCommit bobCommit;
  check(alice.makeNonceCommit(commit) && bob.makeNonceCommit(bobCommit), "commitments are made");
  MsgNoteNonceReveal early2;
  check(!alice.makeNonceReveal(early2), "no nonce is revealed before the peer commits");
  bool restarted = false;
  check(bob.acceptNonceCommit(commit, restarted).empty() && alice.acceptNonceCommit(bobCommit, restarted).empty(),
        "commitments are accepted");

  MsgNoteNonceReveal aliceReveal;
  MsgNoteNonceReveal bobReveal;
  check(alice.makeNonceReveal(aliceReveal) && bob.makeNonceReveal(bobReveal), "nonces are revealed");
  MsgNoteNonceReveal swappedReveal = bobReveal;
  std::swap(swappedReveal.points[0], swappedReveal.points[1]);
  check(!alice.acceptNonceReveal(swappedReveal).empty(), "nonces in the wrong note order are refused");
  MsgNoteNonceReveal otherNonce = bobReveal;
  otherNonce.points[0] = randomKey();
  check(!alice.acceptNonceReveal(otherNonce).empty(), "a nonce that differs from its commitment is refused");
  check(alice.acceptNonceReveal(bobReveal).empty() && bob.acceptNonceReveal(aliceReveal).empty(), "honest nonces are accepted");

  Presigs presigs;
  check(!bob.makePresig(feeFloor, presigs.bob), "the funder does not sign before the claimer's partials verify");
  check(alice.makePresig(feeFloor, presigs.alice), "the claimer signs first");
  check(bob.acceptPresig(presigs.alice, feeFloor).empty() && bob.makePresig(feeFloor, presigs.bob),
        "the funder signs after the claimer's partials verify");
  MsgNotePresig badResponse = presigs.bob;
  badResponse.responses[0].data[0] ^= 1;
  check(!alice.acceptPresig(badResponse, feeFloor).empty(), "a corrupted partial response is refused");
  MsgNotePresig reversed = presigs.bob;
  std::swap(reversed.responses[0], reversed.responses[1]);
  check(!alice.acceptPresig(reversed, feeFloor).empty(), "responses in the wrong note order are refused");
  MsgNotePresig ownResponses = presigs.alice;
  check(!alice.acceptPresig(ownResponses, feeFloor).empty(), "our own responses are not a peer's");
  std::vector<CryptoNote::Transaction> early3;
  check(!alice.claimTransactions(nullptr, early3), "no claim is assembled before the peer's responses arrive");
  check(alice.acceptPresig(presigs.bob, feeFloor).empty(), "the honest peer response is accepted");
}

static uint64_t auntPolAmountOf(const CryptoNote::Transaction& tx) {
  std::vector<CryptoNote::TransactionExtraField> fields;
  if (!CryptoNote::parseTransactionExtra(tx.extra, fields) || fields.size() != 1 ||
      fields[0].type() != typeid(CryptoNote::TransactionExtraAuntPolFee))
    return 0;
  return boost::get<CryptoNote::TransactionExtraAuntPolFee>(fields[0]).amount;
}

static void testFeeTransactionPaysExactlyTheFee() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  Presigs presigs;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap) && signBoth(swap, presigs) && exchangePresigs(swap, presigs),
        "the claim round completes");
  std::vector<CryptoNote::Transaction> alice;
  std::vector<CryptoNote::Transaction> bob;
  check(swap.alice.session().claimTransactions(&swap.bob.params.adaptorSecret, alice) &&
            swap.bob.session().claimTransactions(&swap.bob.params.adaptorSecret, bob) && alice.size() == bob.size(),
        "both sides complete the claim round");
  uint64_t total = 0;
  size_t feeNotes = 0;
  CryptoNote::Transaction fee;
  bool identical = true;
  for (size_t i = 0; i < alice.size() && i < bob.size(); ++i) {
    const NoteEscrowNote& entry = swap.alice.params.noteEscrow.notes[i];
    if (!entry.fee) continue;
    total += entry.note.terms.amount;
    ++feeNotes;
    identical = identical && CryptoNote::toBinaryArray(alice[i]) == CryptoNote::toBinaryArray(bob[i]);
    fee = alice[i];
  }
  check(identical, "both sides build the fee transaction byte for byte");
  check(fee.inputs.size() == feeNotes && feeNotes > 0 && fee.outputs.empty(), "one transaction spends every fee note");
  check(auntPolAmountOf(fee) == 13 * COIN / 50, "it pays exactly 2% of the swap");
  check(total >= 13 * COIN / 50 + 8000 && total < 13 * COIN / 50 + 8000 + 1000, "the network fee is on top");
  std::vector<CryptoNote::Transaction> presigned;
  std::vector<SwapNoteRingMembers> feeRings;
  CryptoNote::Transaction unfinished;
  check(swap.alice.session().claimTransactions(nullptr, presigned), "the presigned round assembles");
  for (size_t i = 0; i < presigned.size(); ++i) {
    if (!swap.alice.params.noteEscrow.notes[i].fee) continue;
    feeRings.push_back(rings[i]);
    unfinished = presigned[i];
  }
  check(!swapFeeNotesVerify(unfinished, feeRings), "without the secret the fee transaction does not verify");
  check(swapFeeNotesVerify(fee, feeRings), "with the secret it does");
}

static void testRefundBuildsOnlyForTheFunder() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  agreeOnNotes(swap, 1, rings);
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  CryptoNote::Transaction refund;
  check(!alice.refundTransaction(payoutAddress(), feeFloor, refund), "the claimer cannot build a refund");
  check(bob.refundTransaction(payoutAddress(), feeFloor, refund), "the funder builds a refund");
  check(refund.inputs.size() == swap.bob.params.noteEscrow.notes.size(), "the refund spends every unspent note");
  swap.bob.params.noteEscrow.notes[0].spent = true;
  CryptoNote::Transaction partial;
  check(bob.refundTransaction(payoutAddress(), feeFloor, partial) &&
            partial.inputs.size() == swap.bob.params.noteEscrow.notes.size() - 1,
        "a note already claimed is left out of the refund");
}

static bool subtractPoint(const Crypto::PublicKey& a, const Crypto::PublicKey& b, Crypto::PublicKey& out) {
  ge_p3 left;
  ge_p3 right;
  ge_cached rightCached;
  ge_p1p1 difference;
  ge_p3 result;
  if (ge_frombytes_vartime(&left, reinterpret_cast<const unsigned char*>(&a)) != 0) return false;
  if (ge_frombytes_vartime(&right, reinterpret_cast<const unsigned char*>(&b)) != 0) return false;
  ge_p3_to_cached(&rightCached, &right);
  ge_sub(&difference, &left, &rightCached);
  ge_p1p1_to_p3(&result, &difference);
  ge_p3_tobytes(reinterpret_cast<unsigned char*>(&out), &result);
  return true;
}

// The claimer commits to K = kG - T and K^H = k*Hp(Q) - T' so that the aggregate
// nonce cancels the adaptor point and she can finish the claim without t.
static bool commitRogueNonces(Swap& swap) {
  for (NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    if (!entry.adaptorKnown) return false;
    Crypto::PublicKey kG;
    Crypto::SecretKey k;
    Crypto::generate_keys(kG, k);
    Crypto::KeyImage kH;
    Crypto::generate_key_image(entry.note.key, k, kH);
    Crypto::PublicKey kHashed;
    std::memcpy(&kHashed, &kH, sizeof(kHashed));
    Crypto::SwapNoteNonce rogue;
    rogue.secret = k;
    if (!subtractPoint(kG, swap.alice.params.adaptorPoint, rogue.point) ||
        !subtractPoint(kHashed, entry.adaptorHashed, rogue.hashedPoint))
      return false;
    entry.signer.ourNonce = rogue;
    entry.signer.ourCommitment = Crypto::swapNoteNonceCommitment(entry.signer.binding, entry.signer.noteIndex,
                                                                 rogue.point, rogue.hashedPoint);
    entry.signer.prepared = true;
  }
  return true;
}

static void testRogueNonceIsRefused() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings, commitRogueNonces), "Bob accepts the claimer's rogue commitments");
  MsgNoteNonceReveal reveal;
  for (const NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    reveal.points.push_back(entry.signer.ourNonce.point);
    reveal.hashedPoints.push_back(entry.signer.ourNonce.hashedPoint);
    Crypto::DLEQProof attempt;
    std::memset(&attempt, 0, sizeof(attempt));
    const Crypto::Hash context = Crypto::swapNoteNonceProofContext(entry.signer.binding, entry.signer.noteIndex,
                                                                   Crypto::SwapNoteRole::PartyA, entry.signer.ourCommitment);
    Crypto::generateSwapNoteNonceProof(entry.signer.ourNonce, entry.signer.noteKey, context, attempt);
    reveal.proofs.push_back(attempt);
  }
  NoteSwapSession bob = swap.bob.session();
  check(!bob.acceptNonceReveal(reveal).empty(), "a nonce whose discrete log is unknown is refused");
  MsgNotePresig bobPresig;
  check(!bob.makePresig(feeFloor, bobPresig), "the funder does not sign against a refused nonce");
}

static void testFunderSignsOnlyAfterClaimerPartialsVerify() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  Presigs presigs;
  check(!bob.makePresig(feeFloor, presigs.bob), "the funder cannot sign first");
  check(alice.makePresig(feeFloor, presigs.alice), "the claimer signs first");
  check(!alice.acceptPresig(presigs.alice, feeFloor).empty(), "the claimer's own partials are not a peer's");
  MsgNotePresig broken = presigs.alice;
  broken.responses[0].data[0] ^= 1;
  check(!bob.acceptPresig(broken, feeFloor).empty() && !bob.makePresig(feeFloor, presigs.bob),
        "a broken claimer partial keeps the funder from signing");
  check(bob.acceptPresig(presigs.alice, feeFloor).empty() && bob.makePresig(feeFloor, presigs.bob),
        "the funder signs after a verified claimer partial");
}

static void testNoRestartOnceThePeerPartialsAreHeld() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  Presigs presigs;
  MsgNotePresig aliceFirst;
  check(alice.makePresig(feeFloor, aliceFirst) && bob.acceptPresig(aliceFirst, feeFloor).empty(),
        "the funder holds the claimer's partials");

  Swap restarted = swap;
  for (NoteEscrowNote& entry : restarted.alice.params.noteEscrow.notes) restartSigningSession(entry.note, entry);
  MsgNoteNonceCommit fresh;
  check(restarted.alice.session().makeNonceCommit(fresh), "the claimer commits to new nonces");
  bool restartedSession = false;
  check(!bob.acceptNonceCommit(fresh, restartedSession).empty() && !restartedSession && bob.allPeerPresigsAccepted(),
        "the funder keeps the claimer's partials and refuses the new commitment");

  check(bob.makePresig(feeFloor, presigs.bob) && swap.bob.session().signedOurPresig(), "the funder signs");
  presigs.alice = aliceFirst;
  check(exchangePresigs(swap, presigs), "the claimer accepts the funder's partials");
  Swap restartedFunder = swap;
  for (NoteEscrowNote& entry : restartedFunder.bob.params.noteEscrow.notes) restartSigningSession(entry.note, entry);
  MsgNoteNonceCommit funderFresh;
  check(restartedFunder.bob.session().makeNonceCommit(funderFresh), "the funder commits to new nonces");
  check(!alice.acceptNonceCommit(funderFresh, restartedSession).empty() && !restartedSession &&
            alice.allPeerPresigsAccepted(),
        "the claimer keeps the funder's partials and refuses the new commitment");
  std::vector<CryptoNote::Transaction> claim;
  check(swap.alice.session().claimTransactions(&swap.bob.params.adaptorSecret, claim) && claimsVerify(claim, rings, swap.alice),
        "the claim still completes");
}

static void testRingChangeRestartsSigningUntilPartialsAreHeld() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  std::vector<SwapNoteRingMembers> changed = ringsFor(swap.alice, 3);
  MsgNoteRings message;
  check(alice.proposeRings(changed, PAYOUT, 3, message), "the claimer re-proposes rings after the reveal");
  MsgNotePresig presig;
  check(!alice.makePresig(feeFloor, presig), "the claimer cannot sign over the new rings with the old nonces");
  check(bob.acceptRings(message, 3).empty(), "the funder accepts the new rings");
  check(!bob.makePresig(feeFloor, presig), "the funder cannot sign over the new rings with the old nonces");
  for (const NoteEscrowNote& entry : swap.bob.params.noteEscrow.notes) {
    check(!entry.signer.prepared && !entry.signer.peerCommitmentKnown, "the funder's nonce state is fresh");
  }
  check(exchangeCommitments(swap) && revealNonces(swap), "fresh nonces commit and reveal");
  Presigs presigs;
  check(signBoth(swap, presigs) && exchangePresigs(swap, presigs), "both sign over the new rings");
  std::vector<CryptoNote::Transaction> claim;
  check(swap.alice.session().claimTransactions(&swap.bob.params.adaptorSecret, claim) && claimsVerify(claim, changed, swap.alice),
        "the claim verifies over the new rings");
  check(!swap.alice.session().proposeRings(rings, PAYOUT, 3, message), "rings cannot change once the peer's partials are held");
  check(!swap.bob.session().acceptRings(message, 3).empty(), "rings cannot be accepted once the peer's partials are held");
}

static void testDifferentClaimsShareNoDecoyResponses() {
  Swap first;
  setUp(first, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(first, 4, rings) && revealNonces(first), "setup reaches the signing step");
  Swap second = first;
  Presigs presigs;
  check(signBoth(first, presigs) && exchangePresigs(first, presigs), "the first claim is presigned");
  std::vector<CryptoNote::Transaction> firstClaim;
  check(first.alice.session().claimTransactions(&first.bob.params.adaptorSecret, firstClaim), "the first claim completes");

  const auto raisedFloor = [](size_t outputs) { return feeFloor(outputs) + 3000; };
  NoteSwapSession alice = second.alice.session();
  NoteSwapSession bob = second.bob.session();
  MsgNoteRings message;
  check(alice.proposeRings(rings, PAYOUT, 4, message) && bob.acceptRings(message, 4).empty(), "the rings are re-agreed");
  check(exchangeCommitments(second) && revealNonces(second), "fresh nonces commit and reveal");
  Presigs again;
  MsgNotePresig fromAlice;
  MsgNotePresig fromBob;
  PeerMessage envelope;
  PeerMessage wire;
  envelope.type = PeerMessageType::NOTE_PRESIG;
  check(alice.makePresig(raisedFloor, fromAlice), "the claimer signs with a higher fee floor");
  envelope.notePresig = fromAlice;
  check(deliver(second.alice, second.bob, envelope, wire) && bob.acceptPresig(wire.notePresig, raisedFloor).empty() &&
            bob.makePresig(raisedFloor, fromBob),
        "the funder signs with a higher fee floor");
  envelope.notePresig = fromBob;
  check(deliver(second.bob, second.alice, envelope, wire) && alice.acceptPresig(wire.notePresig, raisedFloor).empty(),
        "the claimer accepts the funder's partials");
  std::vector<CryptoNote::Transaction> secondClaim;
  check(alice.claimTransactions(&second.bob.params.adaptorSecret, secondClaim), "the second claim completes");
  check(!samePrefixes(firstClaim, secondClaim), "the claims differ");
  for (size_t i = 0; i < rings.size(); ++i) {
    for (size_t j = 0; j < rings[i].keys.size(); ++j) {
      if (j == rings[i].realIndex) continue;
      check(std::memcmp(&firstClaim[i].signatures[0][j], &secondClaim[i].signatures[0][j], sizeof(Crypto::Signature)) != 0,
            "a decoy position repeats no response across different claims");
    }
  }
}

static void testFundingMustMatchEveryAmount() {
  Swap swap;
  setUp(swap, 13 * COIN);
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  MsgNoteTerms terms;
  PeerMessage termsMessage;
  PeerMessage wire;
  check(bob.planAsFunder(REFUND_HEIGHT, terms), "terms are planned");
  termsMessage.type = PeerMessageType::NOTE_TERMS;
  termsMessage.noteTerms = terms;
  check(deliver(swap.bob, swap.alice, termsMessage, wire) &&
            alice.acceptTerms(wire.noteTerms, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(),
        "terms are accepted");
  std::vector<NoteFundingOutput> outputs = fundingOutputsOf(swap.bob);
  const Crypto::Hash fundingTx = Crypto::rand<Crypto::Hash>();
  std::vector<NoteFundingOutput> offByOne = outputs;
  offByOne[1].amount += 1;
  check(!alice.recordFunding(fundingTx, offByOne, false), "an output that is one atomic unit off is refused");
  offByOne[1].amount -= 2;
  check(!alice.recordFunding(fundingTx, offByOne, false), "an output below the note amount is refused");
  check(alice.recordFunding(fundingTx, outputs, false), "outputs with matching amounts are recorded");
  check(!alice.recordFunding(fundingTx, outputs, true), "escrow outputs do not fund the fee notes");
}

static void testClaimFeeIsFixedAtPresig() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  const auto raisedFloor = [](size_t outputs) { return feeFloor(outputs) + 5000; };
  MsgNotePresig fromAlice;
  MsgNotePresig fromBob;
  check(alice.makePresig(feeFloor, fromAlice) && bob.acceptPresig(fromAlice, feeFloor).empty(), "the fee table is fixed");
  check(bob.makePresig(raisedFloor, fromBob), "a changed fee callback is ignored by the funder");
  check(alice.acceptPresig(fromBob, raisedFloor).empty(), "a changed fee callback is ignored by the claimer");
  std::vector<CryptoNote::Transaction> claim;
  std::vector<CryptoNote::Transaction> bobClaim;
  check(alice.claimTransactions(&swap.bob.params.adaptorSecret, claim) && claimsVerify(claim, rings, swap.alice),
        "the claim verifies with the fixed fee");
  check(bob.claimTransactions(nullptr, bobClaim), "the funder assembles the presigned claim");
  check(samePrefixes(claim, bobClaim), "both parties assemble the same claims");
  reloadInPlace(swap.alice);
  std::vector<CryptoNote::Transaction> reloadedClaim;
  check(swap.alice.session().claimTransactions(&swap.bob.params.adaptorSecret, reloadedClaim), "a reloaded session still claims");
  check(samePrefixes(claim, reloadedClaim), "the fee table survives a reload");
  for (size_t i = 0; i < claim.size(); ++i) {
    if (swap.alice.params.noteEscrow.notes[i].fee) continue;
    uint64_t paid = 0;
    for (const CryptoNote::TransactionOutput& output : claim[i].outputs) paid += output.amount;
    const uint64_t fee = swap.alice.params.noteEscrow.notes[i].note.terms.amount - paid;
    check(fee >= feeFloor(claim[i].outputs.size()) && fee < feeFloor(claim[i].outputs.size()) + 5000,
          "a claim pays the fee floor of the presig, not the changed one");
  }
}

static void testProvenButUncommittedNonceIsRefused() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings), "commitments are exchanged");
  MsgNoteNonceReveal reveal;
  for (const NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    Crypto::SwapNoteNonce other;
    check(Crypto::generateSwapNoteNonce(entry.signer.noteKey, other), "a different nonce is drawn");
    Crypto::DLEQProof knowledge;
    const Crypto::Hash context = Crypto::swapNoteNonceProofContext(entry.signer.binding, entry.signer.noteIndex,
                                                                   Crypto::SwapNoteRole::PartyA, entry.signer.ourCommitment);
    check(Crypto::generateSwapNoteNonceProof(other, entry.signer.noteKey, context, knowledge), "its proof is valid");
    reveal.points.push_back(other.point);
    reveal.hashedPoints.push_back(other.hashedPoint);
    reveal.proofs.push_back(knowledge);
  }
  check(!swap.bob.session().acceptNonceReveal(reveal).empty(), "a proven nonce that differs from its commitment is refused");
}

static void testChangedRingKeysShareNoDecoyResponses() {
  Swap first;
  setUp(first, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(first, 4, rings) && revealNonces(first), "setup reaches the signing step");
  Swap second = first;
  Presigs presigs;
  check(signBoth(first, presigs) && exchangePresigs(first, presigs), "the first claim is presigned");
  std::vector<CryptoNote::Transaction> firstClaim;
  check(first.alice.session().claimTransactions(&first.bob.params.adaptorSecret, firstClaim), "the first claim completes");

  std::vector<SwapNoteRingMembers> rebuilt = rings;
  for (SwapNoteRingMembers& ring : rebuilt) ring.keys[ring.realIndex == 1 ? 2 : 1] = randomKey();
  NoteSwapSession alice = second.alice.session();
  NoteSwapSession bob = second.bob.session();
  MsgNoteRings message;
  check(alice.proposeRings(rebuilt, PAYOUT, 4, message) && bob.acceptRings(message, 4).empty(),
        "rings with one changed decoy key and the same indices are agreed");
  check(exchangeCommitments(second) && revealNonces(second), "fresh nonces commit and reveal");
  Presigs again;
  check(signBoth(second, again) && exchangePresigs(second, again), "the second claim is presigned");
  std::vector<CryptoNote::Transaction> secondClaim;
  check(second.alice.session().claimTransactions(&second.bob.params.adaptorSecret, secondClaim), "the second claim completes");
  for (size_t i = 0; i < rings.size(); ++i) {
    for (size_t j = 0; j < rings[i].keys.size(); ++j) {
      if (j == rings[i].realIndex) continue;
      check(std::memcmp(&firstClaim[i].signatures[0][j], &secondClaim[i].signatures[0][j], sizeof(Crypto::Signature)) != 0,
            "a changed ring key repeats no decoy response");
    }
  }
}

static void testIdenticalClaimsFromFreshNoncesShareNoDecoyResponses() {
  Swap first;
  setUp(first, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(first, 4, rings) && revealNonces(first), "setup reaches the signing step");
  Swap second = first;
  Presigs presigs;
  check(signBoth(first, presigs) && exchangePresigs(first, presigs), "the first claim is presigned");
  std::vector<CryptoNote::Transaction> firstClaim;
  check(first.alice.session().claimTransactions(&first.bob.params.adaptorSecret, firstClaim), "the first claim completes");

  NoteSwapSession alice = second.alice.session();
  NoteSwapSession bob = second.bob.session();
  MsgNoteRings message;
  check(alice.proposeRings(rings, PAYOUT, 4, message) && bob.acceptRings(message, 4).empty(), "the same rings are re-agreed");
  check(exchangeCommitments(second) && revealNonces(second), "fresh nonces commit and reveal");
  Presigs again;
  check(signBoth(second, again) && exchangePresigs(second, again), "the second claim is presigned");
  std::vector<CryptoNote::Transaction> secondClaim;
  check(second.alice.session().claimTransactions(&second.bob.params.adaptorSecret, secondClaim), "the second claim completes");
  check(samePrefixes(firstClaim, secondClaim), "the two claims have the same prefix");
  for (size_t i = 0; i < rings.size(); ++i) {
    for (size_t j = 0; j < rings[i].keys.size(); ++j) {
      if (j == rings[i].realIndex) continue;
      check(std::memcmp(&firstClaim[i].signatures[0][j], &secondClaim[i].signatures[0][j], sizeof(Crypto::Signature)) != 0,
            "fresh nonces repeat no decoy response of an identical claim");
    }
  }
}

static void testRefusedPresigDoesNotFixTheFeeTable() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  MsgNotePresig fromAlice;
  check(alice.makePresig(feeFloor, fromAlice), "the claimer signs");
  const auto lowFloor = [](size_t) { return uint64_t(1); };
  MsgNotePresig broken = fromAlice;
  broken.responses[0].data[0] ^= 1;
  check(!bob.acceptPresig(broken, lowFloor).empty(), "a broken partial is refused");
  check(swap.bob.params.noteEscrow.claimFeeFloors.empty(), "a refused partial leaves the fee table unset");
  check(!bob.acceptPresig(fromAlice, lowFloor).empty(), "a partial signed over other fees is refused");
  check(swap.bob.params.noteEscrow.claimFeeFloors.empty(), "a partial over other fees leaves the fee table unset");
  check(bob.acceptPresig(fromAlice, feeFloor).empty(), "the honest partial is accepted");
  check(swap.bob.params.noteEscrow.claimFeeFloors.size() == CLAIM_FEE_TABLE_SIZE, "an accepted partial fixes the fee table");
}

int main() {
  testFeeTransactionPaysExactlyTheFee();
  testFullFlow(10 * COIN, 1, 1, false);
  testFullFlow(13 * COIN, 2, 3, false);
  testFullFlow(1444000000ULL, 7, 3, false);
  testFullFlow(13 * COIN, 2, 3, true);
  testFullFlow(1444000000ULL, 7, 1, true);
  testCrashAfterSigningResendsTheStoredResponses();
  testSigningWithoutTheNonceSecretIsRefused();
  testCooperativeRefundSignsWithoutTheAdaptor();
  testCommitmentsAreStableAndRestartIsRefusedOnceSigned();
  testNoSecondSignatureInOneSession();
  testAdversarialInputs();
  testRefundBuildsOnlyForTheFunder();
  testRogueNonceIsRefused();
  testProvenButUncommittedNonceIsRefused();
  testFunderSignsOnlyAfterClaimerPartialsVerify();
  testNoRestartOnceThePeerPartialsAreHeld();
  testRingChangeRestartsSigningUntilPartialsAreHeld();
  testDifferentClaimsShareNoDecoyResponses();
  testFundingMustMatchEveryAmount();
  testClaimFeeIsFixedAtPresig();
  testChangedRingKeysShareNoDecoyResponses();
  testIdenticalClaimsFromFreshNoncesShareNoDecoyResponses();
  testRefusedPresigDoesNotFixTheFeeTable();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
