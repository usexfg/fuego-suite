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
#include "SwapDaemon/SwapStateMachine.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "crypto/SwapNote.h"
#include "crypto/crypto.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", label);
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
  NoteSwapSession session() { return NoteSwapSession(params, parsePayout); }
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

static std::vector<NoteFundingOutput> fundingOutputsOf(const Party& bob) {
  std::vector<NoteFundingOutput> outputs;
  uint32_t order = static_cast<uint32_t>(bob.params.noteEscrow.notes.size());
  for (const NoteEscrowNote& entry : bob.params.noteEscrow.notes) {
    NoteFundingOutput output;
    output.key = entry.note.key;
    output.outputIndex = order;
    output.globalIndex = 20 + order * 3;
    outputs.push_back(output);
    --order;
  }
  return outputs;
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

// Runs the exchange up to, and including, both parties' nonce commitments.
static bool agreeOnNotes(Swap& swap, size_t ringSize, std::vector<SwapNoteRingMembers>& rings) {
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

  const std::vector<NoteFundingOutput> outputs = fundingOutputsOf(swap.bob);
  const Crypto::Hash fundingTx = Crypto::rand<Crypto::Hash>();
  if (!bob.recordFunding(fundingTx, outputs) || !alice.recordFunding(fundingTx, outputs)) return false;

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

static bool signBoth(Swap& swap, Presigs& presigs) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  return alice.makePresig(feeFloor, presigs.alice) && bob.makePresig(feeFloor, presigs.bob);
}

static bool exchangePresigs(Swap& swap, const Presigs& presigs) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  PeerMessage message;
  PeerMessage wire;
  message.type = PeerMessageType::NOTE_PRESIG;
  message.notePresig = presigs.alice;
  if (!deliver(swap.alice, swap.bob, message, wire) || !bob.acceptPresig(wire.notePresig, feeFloor).empty()) return false;
  message.notePresig = presigs.bob;
  return deliver(swap.bob, swap.alice, message, wire) && alice.acceptPresig(wire.notePresig, feeFloor).empty();
}

static bool sameHash(const Crypto::Hash& a, const Crypto::Hash& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

static void testFullFlow(uint64_t xfgAmount, size_t expectedNotes, size_t ringSize, bool crashMidway) {
  Swap swap;
  setUp(swap, xfgAmount);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, ringSize, rings), "terms, funding, images, rings and commitments are agreed");
  check(swap.alice.params.noteEscrow.notes.size() == expectedNotes && swap.bob.params.noteEscrow.notes.size() == expectedNotes,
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
  CryptoNote::Transaction alicePresigned;
  CryptoNote::Transaction bobPresigned;
  CryptoNote::Transaction claim;
  check(alice.claimTransaction(feeFloor, nullptr, alicePresigned) && bob.claimTransaction(feeFloor, nullptr, bobPresigned),
        "both parties assemble the presigned claim");
  Crypto::Hash aliceHash;
  Crypto::Hash bobHash;
  CryptoNote::getObjectHash(alicePresigned, aliceHash);
  CryptoNote::getObjectHash(bobPresigned, bobHash);
  check(sameHash(aliceHash, bobHash), "both parties assemble the same presigned claim");
  check(!swapClaimVerifies(alicePresigned, rings), "the presigned claim does not verify without the adaptor secret");
  check(alice.claimTransaction(feeFloor, &swap.bob.params.adaptorSecret, claim), "Alice completes the claim with the adaptor secret");
  check(swapClaimVerifies(claim, rings), "the completed claim verifies as a ring signature");
  Crypto::SecretKey wrongSecret;
  Crypto::PublicKey wrongPublic;
  Crypto::generate_keys(wrongPublic, wrongSecret);
  CryptoNote::Transaction wrongClaim;
  check(alice.claimTransaction(feeFloor, &wrongSecret, wrongClaim) && !swapClaimVerifies(wrongClaim, rings),
        "a wrong adaptor secret does not complete the claim");
  check(claim.inputs.size() == expectedNotes, "the claim spends every note");
}

static void testCrashAfterSigningRestartsBothSessions() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "session one reaches the signing step");
  Presigs presigs;
  check(signBoth(swap, presigs), "both parties sign in session one");

  reloadInPlace(swap.alice);
  for (const NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    check(!entry.signer.prepared && !entry.signer.nonceConsumed, "a reloaded spent session holds fresh state");
  }
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  MsgNoteNonceCommit aliceCommit;
  check(alice.makeNonceCommit(aliceCommit), "Alice commits to new nonces");
  PeerMessage message;
  PeerMessage wire;
  message.type = PeerMessageType::NOTE_NONCE_COMMIT;
  message.noteNonceCommit = aliceCommit;
  bool restarted = false;
  check(deliver(swap.alice, swap.bob, message, wire) && bob.acceptNonceCommit(wire.noteNonceCommit, restarted).empty() &&
            restarted,
        "Bob restarts his session on a new commitment");
  MsgNoteNonceCommit bobCommit;
  check(bob.makeNonceCommit(bobCommit), "Bob commits to new nonces");
  message.noteNonceCommit = bobCommit;
  check(deliver(swap.bob, swap.alice, message, wire) && alice.acceptNonceCommit(wire.noteNonceCommit, restarted).empty(),
        "Alice accepts Bob's new commitment");
  check(revealNonces(swap), "the new nonces reveal");
  Presigs second;
  check(signBoth(swap, second) && exchangePresigs(swap, second), "the second session signs and verifies");
  check(!exchangePresigs(swap, presigs), "partial responses of the first session do not verify in the second");

  CryptoNote::Transaction claim;
  NoteSwapSession finalAlice = swap.alice.session();
  check(finalAlice.claimTransaction(feeFloor, &swap.bob.params.adaptorSecret, claim) && swapClaimVerifies(claim, rings),
        "the claim of the second session verifies");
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
  for (NoteEscrowNote& entry : other.alice.params.noteEscrow.notes) restartSigningSession(entry);
  NoteSwapSession restarted = other.alice.session();
  check(restarted.makeNonceCommit(fresh), "a restarted peer commits again");
  bool bobRestarted = false;
  NoteSwapSession bob = swap.bob.session();
  check(!bob.acceptNonceCommit(fresh, bobRestarted).empty() && !bobRestarted,
        "a restart is refused once a full presignature is held");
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
  check(!alice.recordFunding(fundingTx, wrongKey), "funding outputs that miss a note key are refused");
  std::vector<NoteFundingOutput> missing(outputs.begin(), outputs.end() - 1);
  check(!alice.recordFunding(fundingTx, missing), "funding with fewer outputs than notes is refused");
  check(bob.recordFunding(fundingTx, outputs) && alice.recordFunding(fundingTx, outputs), "matching funding is recorded");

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
  check(alice.makePresig(feeFloor, presigs.alice) && bob.makePresig(feeFloor, presigs.bob), "both sign");
  MsgNotePresig badResponse = presigs.bob;
  badResponse.responses[0].data[0] ^= 1;
  check(!alice.acceptPresig(badResponse, feeFloor).empty(), "a corrupted partial response is refused");
  MsgNotePresig reversed = presigs.bob;
  std::swap(reversed.responses[0], reversed.responses[1]);
  check(!alice.acceptPresig(reversed, feeFloor).empty(), "responses in the wrong note order are refused");
  MsgNotePresig ownResponses = presigs.alice;
  check(!alice.acceptPresig(ownResponses, feeFloor).empty(), "our own responses are not a peer's");
  CryptoNote::Transaction early3;
  check(!alice.claimTransaction(feeFloor, nullptr, early3), "no claim is assembled before the peer's responses arrive");
  check(alice.acceptPresig(presigs.bob, feeFloor).empty(), "the honest peer response is accepted");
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
  swap.bob.params.noteEscrow.notes[0].claimed = true;
  CryptoNote::Transaction partial;
  check(bob.refundTransaction(payoutAddress(), feeFloor, partial) &&
            partial.inputs.size() == swap.bob.params.noteEscrow.notes.size() - 1,
        "a note already claimed is left out of the refund");
}

int main() {
  testFullFlow(10 * COIN, 1, 1, false);
  testFullFlow(13 * COIN, 2, 3, false);
  testFullFlow(1444000000ULL, 7, 3, false);
  testFullFlow(13 * COIN, 2, 3, true);
  testFullFlow(1444000000ULL, 7, 1, true);
  testCrashAfterSigningRestartsBothSessions();
  testCommitmentsAreStableAndRestartIsRefusedOnceSigned();
  testNoSecondSignatureInOneSession();
  testAdversarialInputs();
  testRefundBuildsOnlyForTheFunder();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
