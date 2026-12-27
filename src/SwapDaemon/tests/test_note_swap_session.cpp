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
#include "CryptoNoteCore/TransactionExtra.h"
#include "crypto/SwapNote.h"
#include "crypto/SwapNoteRing.h"
#include "crypto/crypto.h"

extern "C" {
#include "crypto/crypto-ops.h"
}

#include <set>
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
    output.amount = entry.note.terms.amount;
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

  if (beforeCommit && !beforeCommit(swap)) return false;
  return exchangeCommitments(swap);
}

static bool exchangeCommitments(Swap& swap) {
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  PeerMessage wire;
  MsgNoteNonceCommit aliceCommit;
  MsgNoteNonceCommit bobCommit;
  if (!alice.makeNonceCommit(aliceCommit)) return false;
  PeerMessage commitMessage;
  commitMessage.type = PeerMessageType::NOTE_NONCE_COMMIT;
  bool restarted = false;
  commitMessage.noteNonceCommit = aliceCommit;
  if (!deliver(swap.alice, swap.bob, commitMessage, wire) || !bob.acceptNonceCommit(wire.noteNonceCommit, restarted).empty())
    return false;
  if (!bob.makeNonceCommit(bobCommit)) return false;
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

static bool spendAll(NoteSwapSession session, const Crypto::SecretKey* secret, std::vector<CryptoNote::Transaction>& spends) {
  spends.assign(session.groupCount(), CryptoNote::Transaction());
  for (size_t group = 0; group < spends.size(); ++group) {
    if (!session.spendTransaction(group, secret, spends[group])) return false;
  }
  return !spends.empty();
}

static std::vector<std::vector<SwapNoteRingMembers>> ringsByGroup(uint64_t xfgAmount,
                                                                 const std::vector<SwapNoteRingMembers>& rings) {
  SwapNotePlan plan;
  std::vector<std::vector<SwapNoteRingMembers>> grouped;
  if (!planSwapNotes(xfgAmount, plan)) return grouped;
  for (const std::vector<size_t>& group : plan.spendGroups()) {
    grouped.emplace_back();
    for (size_t note : group) grouped.back().push_back(rings[note]);
  }
  return grouped;
}

static bool allVerify(const std::vector<CryptoNote::Transaction>& spends, uint64_t xfgAmount,
                      const std::vector<SwapNoteRingMembers>& rings) {
  const std::vector<std::vector<SwapNoteRingMembers>> grouped = ringsByGroup(xfgAmount, rings);
  if (spends.size() != grouped.size()) return false;
  for (size_t group = 0; group < spends.size(); ++group) {
    if (!swapClaimVerifies(spends[group], grouped[group])) return false;
  }
  return !spends.empty();
}

static std::vector<std::vector<Crypto::Signature>> signaturesInNoteOrder(const std::vector<CryptoNote::Transaction>& spends) {
  std::vector<std::vector<Crypto::Signature>> signatures;
  for (const CryptoNote::Transaction& tx : spends)
    signatures.insert(signatures.end(), tx.signatures.begin(), tx.signatures.end());
  return signatures;
}

static std::vector<std::string> prefixHashes(const std::vector<CryptoNote::Transaction>& spends) {
  std::vector<std::string> hashes;
  for (const CryptoNote::Transaction& tx : spends) {
    Crypto::Hash hash;
    CryptoNote::getObjectHash(static_cast<const CryptoNote::TransactionPrefix&>(tx), hash);
    hashes.push_back(Common::podToHex(hash));
  }
  return hashes;
}

// No two transactions of one swap may show a public key, an output key, a key image or a ring response in common.
static bool shareNothing(const std::vector<CryptoNote::Transaction>& spends) {
  std::set<std::string> seen;
  const auto first = [&seen](const std::string& value) { return seen.insert(value).second; };
  for (const CryptoNote::Transaction& tx : spends) {
    if (!first("tx" + Common::podToHex(CryptoNote::getTransactionPublicKeyFromExtra(tx.extra)))) return false;
    for (const CryptoNote::TransactionOutput& output : tx.outputs) {
      if (!first("out" + Common::podToHex(boost::get<CryptoNote::KeyOutput>(output.target).key))) return false;
    }
    for (const CryptoNote::TransactionInput& input : tx.inputs) {
      if (!first("image" + Common::podToHex(boost::get<CryptoNote::KeyInput>(input).keyImage))) return false;
    }
    for (const std::vector<Crypto::Signature>& ring : tx.signatures) {
      for (const Crypto::Signature& signature : ring) {
        const std::string bytes = Common::podToHex(signature);
        if (!first("c" + bytes.substr(0, bytes.size() / 2)) || !first("r" + bytes.substr(bytes.size() / 2))) return false;
      }
    }
  }
  return true;
}

static Crypto::Hash swapHashOf(const Party& party) {
  Crypto::Hash hash;
  Crypto::cn_fast_hash(party.params.swapId.data(), party.params.swapId.size(), hash);
  return hash;
}

static void checkFeeTransaction(const Swap& swap, const CryptoNote::Transaction& tx, uint64_t xfgAmount) {
  std::vector<CryptoNote::TransactionExtraField> fields;
  check(CryptoNote::parseTransactionExtra(tx.extra, fields) && fields.size() == 1, "the fee transaction carries one tag");
  CryptoNote::TransactionExtraAuntPolFee fee;
  check(CryptoNote::findTransactionExtraFieldByType(fields, fee), "and it is the AuntPoL fee tag");
  check(fee.amount == xfgAmount / 50, "the tag claims 2% of the swap");
  check(sameHash(fee.binding, swapFeeBinding(swapHashOf(swap.alice))), "the tag is bound to this swap");
  check(tx.outputs.empty(), "the fee transaction pays no output");
  uint64_t inputTotal = 0;
  for (const CryptoNote::TransactionInput& input : tx.inputs) inputTotal += boost::get<CryptoNote::KeyInput>(input).amount;
  check(inputTotal == xfgAmount / 50 + SWAP_FEE_NETWORK_NOTE, "the miner gets the 0.001 XFG note");
}

static void testFullFlow(uint64_t xfgAmount, size_t swapNotes, size_t ringSize, bool crashMidway) {
  Swap swap;
  setUp(swap, xfgAmount);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, ringSize, rings), "terms, funding, images, rings and commitments are agreed");
  SwapNotePlan plan;
  check(planSwapNotes(xfgAmount, plan) && plan.swapNotes.size() == swapNotes, "the size splits as expected");
  check(swap.alice.params.noteEscrow.notes.size() == plan.amounts().size() &&
            swap.bob.params.noteEscrow.notes.size() == plan.amounts().size(),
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
  check(alice.claimCount() == swapNotes && alice.groupCount() == swapNotes + 1, "one claim per swap note and the fee group");
  std::vector<CryptoNote::Transaction> alicePresigned;
  std::vector<CryptoNote::Transaction> bobPresigned;
  std::vector<CryptoNote::Transaction> claims;
  check(spendAll(alice, nullptr, alicePresigned) && spendAll(bob, nullptr, bobPresigned),
        "both parties assemble the presigned claims");
  check(prefixHashes(alicePresigned) == prefixHashes(bobPresigned), "both parties assemble the same presigned claims");
  const std::vector<std::vector<SwapNoteRingMembers>> grouped = ringsByGroup(xfgAmount, rings);
  for (size_t group = 0; group < alicePresigned.size(); ++group)
    check(!swapClaimVerifies(alicePresigned[group], grouped[group]), "no presigned claim verifies without the adaptor secret");
  check(spendAll(alice, &swap.bob.params.adaptorSecret, claims), "Alice completes every claim with the adaptor secret");
  for (size_t group = 0; group < claims.size(); ++group) {
    check(swapClaimVerifies(claims[group], grouped[group]), "every claim verifies alone as a ring signature");
    check(claims[group].inputs.size() == (group < swapNotes ? 1 : plan.feeNotes.size()), "a claim spends its own notes");
  }
  checkFeeTransaction(swap, claims.back(), xfgAmount);
  check(shareNothing(claims), "no two claims share a public key, output key, key image or ring response");
  Crypto::SecretKey wrongSecret;
  Crypto::PublicKey wrongPublic;
  Crypto::generate_keys(wrongPublic, wrongSecret);
  CryptoNote::Transaction wrongClaim;
  check(!alice.spendTransaction(0, &wrongSecret, wrongClaim), "a wrong adaptor secret does not complete a claim");
  check(!alice.spendTransaction(alice.groupCount(), &swap.bob.params.adaptorSecret, wrongClaim), "there is no claim past the groups");
}

static bool sameResponses(const MsgNotePresig& a, const MsgNotePresig& b) {
  if (a.responses.size() != b.responses.size()) return false;
  for (size_t i = 0; i < a.responses.size(); ++i) {
    if (std::memcmp(&a.responses[i], &b.responses[i], sizeof(a.responses[i])) != 0) return false;
  }
  return true;
}

static void testOtherNotesAreNeverGrouped() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && swap.alice.session().groupCount() > 0, "the agreed notes are grouped");
  swap.alice.params.noteEscrow.notes.front().note.terms.amount += 1;
  check(swap.alice.session().groupCount() == 0, "the same count of other notes is not grouped");
}

// Alice signs another fee transaction than the agreed one; Bob must refuse her presignature.
static void testFeeTransactionCannotBeRedirected() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  const SwapParams before = swap.alice.params;
  MsgNotePresig honest;
  check(swap.alice.session().makePresig(feeFloor, honest), "Alice signs");

  SwapNotePlan plan;
  check(planSwapNotes(13 * COIN, plan), "the size plans");
  const std::vector<size_t> feeGroup = plan.spendGroups().back();
  std::vector<SwapNote> notes;
  std::vector<SwapNoteRingMembers> feeRings;
  for (size_t index : feeGroup) {
    notes.push_back(before.noteEscrow.notes[index].note);
    feeRings.push_back(before.noteEscrow.notes[index].ring);
  }
  CryptoNote::Transaction agreed;
  Crypto::Hash agreedPrefix;
  const Crypto::Hash binding = swapFeeBinding(swapHashOf(swap.alice));
  check(buildSwapFeeSkeleton(notes, feeRings, plan.protocolFee, binding, agreed, agreedPrefix), "the fee transaction builds");

  const auto signedOver = [&](const CryptoNote::Transaction& tx) {
    Crypto::Hash prefix;
    CryptoNote::getObjectHash(static_cast<const CryptoNote::TransactionPrefix&>(tx), prefix);
    Crypto::EllipticCurvePoint shared;
    check(Crypto::swapNoteSharedPoint(before.ourSwapSecKey, before.peerSwapPubKey, shared), "a shared point");
    MsgNotePresig message = honest;
    for (size_t position = 0; position < feeGroup.size(); ++position) {
      const NoteEscrowNote& entry = before.noteEscrow.notes[feeGroup[position]];
      SwapNoteSigner signer(entry.signer);
      Crypto::PublicKey aggregate;
      Crypto::PublicKey aggregateHashed;
      Crypto::SwapNoteRingTerms terms;
      Crypto::SwapNoteRingChallenge challenge;
      Crypto::SecretKey partialSecret;
      check(aggregateNoteNonces(signer.ourPublicNonce(), signer.peerPublicNonce(), before.adaptorPoint, entry.adaptorHashed,
                                aggregate, aggregateHashed) &&
                makeNoteRingTerms(prefix, entry.ring, entry.note, shared, aggregate, aggregateHashed, terms) &&
                Crypto::swapNoteRingChallenge(terms, aggregate, aggregateHashed, challenge) &&
                ourPartialSecretOfNote(Crypto::SwapNoteRole::PartyA, before.ourSwapSecKey, entry.note, partialSecret) &&
                signer.partialResponse(challenge.realChallenge, partialSecret, message.responses[feeGroup[position]]),
            "Alice signs the altered transaction");
    }
    return message;
  };
  const auto bobAccepts = [&](const MsgNotePresig& message) {
    Party bob = swap.bob;
    return bob.session().acceptPresig(message, feeFloor).empty();
  };
  check(sameResponses(signedOver(agreed), honest) && bobAccepts(honest), "the agreed fee transaction is accepted");

  const auto withTag = [&](uint64_t amount, const Crypto::Hash& tagBinding) {
    CryptoNote::Transaction tx = agreed;
    tx.extra.clear();
    check(CryptoNote::addAuntPolFeeToExtra(tx.extra, amount, tagBinding), "a tag");
    return tx;
  };
  check(!bobAccepts(signedOver(withTag(plan.protocolFee - 1000, binding))), "a changed amount is refused");
  Crypto::Hash otherBinding = binding;
  otherBinding.data[0] ^= 1;
  check(!bobAccepts(signedOver(withTag(plan.protocolFee, otherBinding))), "a changed binding is refused");
  CryptoNote::Transaction fewerInputs = agreed;
  fewerInputs.inputs.pop_back();
  check(!bobAccepts(signedOver(fewerInputs)), "a changed input is refused");
  CryptoNote::Transaction withOutput = agreed;
  CryptoNote::TransactionOutput output;
  output.amount = SWAP_FEE_NETWORK_NOTE;
  output.target = CryptoNote::KeyOutput{randomKey()};
  withOutput.outputs.push_back(output);
  check(!bobAccepts(signedOver(withOutput)), "an added output is refused");
}

static void testFeeNotesAreSignedLikeTheOthers() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  Presigs presigs;
  check(signBoth(swap, presigs) && exchangePresigs(swap, presigs), "both sign");
  check(swap.alice.session().allPeerPresigsAccepted(), "every presignature is held");
  swap.alice.params.noteEscrow.notes.back().peerResponseReceived = false;
  check(!swap.alice.session().allPeerPresigsAccepted(), "a missing fee presignature leaves the set incomplete");
  CryptoNote::Transaction early;
  check(!swap.alice.session().spendTransaction(0, &swap.bob.params.adaptorSecret, early),
        "no claim is assembled while a fee presignature is missing");
}

static bool sameReveal(const MsgNoteNonceReveal& a, const MsgNoteNonceReveal& b) {
  if (a.points.size() != b.points.size() || a.proofs.size() != b.proofs.size()) return false;
  for (size_t i = 0; i < a.points.size(); ++i) {
    if (std::memcmp(&a.points[i], &b.points[i], sizeof(a.points[i])) != 0 ||
        std::memcmp(&a.hashedPoints[i], &b.hashedPoints[i], sizeof(a.hashedPoints[i])) != 0 ||
        std::memcmp(&a.proofs[i], &b.proofs[i], sizeof(a.proofs[i])) != 0)
      return false;
  }
  return true;
}

static void testCrashAfterSigningKeepsTheSession() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "the session reaches the signing step");
  MsgNoteNonceReveal revealBefore;
  check(swap.alice.session().makeNonceReveal(revealBefore), "the claimer's reveal is known");
  Presigs presigs;
  check(swap.alice.session().makePresig(feeFloor, presigs.alice), "the claimer signs; the message is lost");

  reloadInPlace(swap.alice);
  NoteSwapSession alice = swap.alice.session();
  check(alice.signedOurPresig(), "a reloaded signed session is kept");
  MsgNoteNonceReveal revealAfter;
  check(alice.makeNonceReveal(revealAfter) && sameReveal(revealBefore, revealAfter),
        "the reveal is rebuilt with its first proof after signing and reloading");
  check(swap.bob.session().acceptNonceReveal(revealAfter).empty(), "the peer takes the repeated reveal");
  MsgNoteNonceReveal otherPoint = revealAfter;
  otherPoint.points[0] = otherPoint.hashedPoints[0];
  check(!swap.bob.session().acceptNonceReveal(otherPoint).empty(), "a second reveal with another nonce is refused");
  MsgNotePresig resent;
  check(alice.makePresig(feeFloor, resent) && sameResponses(resent, presigs.alice), "the stored responses are sent again");

  check(swap.bob.session().acceptPresig(resent, feeFloor).empty() &&
            swap.bob.session().acceptPresig(resent, feeFloor).empty(),
        "an identical second presignature is accepted");
  MsgNotePresig otherResponse = resent;
  otherResponse.responses[0].data[0] ^= 1;
  check(!swap.bob.session().acceptPresig(otherResponse, feeFloor).empty(), "a different second presignature is refused");
  check(swap.bob.session().makePresig(feeFloor, presigs.bob), "the funder signs; the message is lost");
  reloadInPlace(swap.bob);
  MsgNotePresig bobResent;
  check(swap.bob.session().makePresig(feeFloor, bobResent) && sameResponses(bobResent, presigs.bob),
        "the funder's stored responses are sent again");
  check(swap.alice.session().acceptPresig(bobResent, feeFloor).empty(), "the claimer accepts them");
  reloadInPlace(swap.alice);

  std::vector<CryptoNote::Transaction> claims;
  check(spendAll(swap.alice.session(), &swap.bob.params.adaptorSecret, claims) && allVerify(claims, 13 * COIN, rings),
        "the claims of the first session verify after every reload");
}

static void testConsumedNonceWithoutStoredResponseNeverSigns() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "setup reaches the signing step");
  swap.alice.params.noteEscrow.notes[0].signer.nonceConsumed = true;
  MsgNotePresig refused;
  check(!swap.alice.session().signedOurPresig() && !swap.alice.session().makePresig(feeFloor, refused),
        "a used nonce without its response signs nothing");
  reloadInPlace(swap.alice);
  for (const NoteEscrowNote& entry : swap.alice.params.noteEscrow.notes) {
    check(!entry.signer.prepared && !entry.signer.nonceConsumed && !entry.ourNonceProofStored,
          "the reloaded session starts from fresh state");
  }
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
  restartNoteSessions(other.alice.params.noteEscrow);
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
  check(alice.makePresig(feeFloor, again) && sameResponses(again, presigs.alice), "a second call makes no second signature");
  const Crypto::PublicKey otherAdaptor = randomKey();
  std::memcpy(&swap.alice.params.adaptorPoint, &otherAdaptor, sizeof(otherAdaptor));
  check(alice.makePresig(feeFloor, again) && sameResponses(again, presigs.alice),
        "changed terms never produce a second response for the nonce");
  reloadInPlace(swap.alice);
  NoteSwapSession reloaded = swap.alice.session();
  check(reloaded.makePresig(feeFloor, again) && sameResponses(again, presigs.alice), "nor does a reloaded session");
}

static void testSkippedSessionNumbersAreAdopted() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings), "both commit in session one");
  for (int restart = 0; restart < 3; ++restart) restartNoteSessions(swap.alice.params.noteEscrow);
  check(exchangeCommitments(swap) && swap.bob.params.noteEscrow.sessionNumber == 4,
        "Bob adopts the peer's number across restarts he never saw");
  Presigs presigs;
  check(revealNonces(swap) && signBoth(swap, presigs) && exchangePresigs(swap, presigs), "the adopted session completes");
}

static void testSessionNumbersOrderRestarts() {
  Swap swap;
  setUp(swap, 13 * COIN);
  std::vector<SwapNoteRingMembers> rings;
  check(agreeOnNotes(swap, 3, rings) && revealNonces(swap), "session one reveals its nonces");
  NoteSwapSession alice = swap.alice.session();
  NoteSwapSession bob = swap.bob.session();
  MsgNoteNonceCommit firstCommit;
  MsgNoteNonceReveal firstReveal;
  MsgNotePresig firstPresig;
  check(alice.makeNonceCommit(firstCommit) && firstCommit.sessionNumber == 1 && alice.makeNonceReveal(firstReveal) &&
            alice.makePresig(feeFloor, firstPresig),
        "Alice signs in session one");

  MsgNoteNonceCommit forged = firstCommit;
  forged.commitments[0].data[0] ^= 1;
  bool restarted = false;
  check(!bob.acceptNonceCommit(forged, restarted).empty() && !restarted && bob.allNoncesAccepted(),
        "another commitment under the current number is refused and restarts nothing");

  restartNoteSessions(swap.alice.params.noteEscrow);
  MsgNoteNonceCommit secondCommit;
  check(alice.makeNonceCommit(secondCommit) && secondCommit.sessionNumber == 2, "a restart moves to session two");
  check(!bob.acceptNonceReveal([&] { MsgNoteNonceReveal early = firstReveal; early.sessionNumber = 2; return early; }()).empty(),
        "a reveal of a session that was not committed is refused");
  MsgNoteNonceCommit unreachable = secondCommit;
  unreachable.sessionNumber = MAX_NOTE_SESSION_NUMBER + 1;
  check(!bob.acceptNonceCommit(unreachable, restarted).empty() && !restarted, "an absurd session number is refused");
  check(bob.acceptNonceCommit(secondCommit, restarted).empty() && restarted &&
            swap.bob.params.noteEscrow.sessionNumber == 2 && !bob.allNoncesAccepted(),
        "a higher number restarts Bob and he adopts it");
  reloadInPlace(swap.bob);
  check(swap.bob.params.noteEscrow.sessionNumber == 2, "the number survives a reload");

  check(bob.acceptNonceCommit(firstCommit, restarted).empty() && !restarted, "a late commitment of session one is ignored");
  check(bob.acceptNonceReveal(firstReveal).empty() && !bob.allNoncesAccepted(), "so is its reveal");
  check(bob.acceptPresig(firstPresig, feeFloor).empty() && !bob.allPeerPresigsAccepted(), "and its presignature");
  check(bob.acceptNonceCommit(secondCommit, restarted).empty() && !restarted, "the commitment of session two still stands");

  MsgNoteRings sameRings;
  sameRings.payoutAddress = PAYOUT;
  for (const SwapNoteRingMembers& ring : rings) {
    sameRings.globalIndices.push_back(ring.globalIndices);
    sameRings.ringKeys.push_back(ring.keys);
    sameRings.realIndices.push_back(static_cast<uint32_t>(ring.realIndex));
  }
  check(bob.acceptRings(sameRings, 3).empty() && swap.bob.params.noteEscrow.sessionNumber == 2,
        "rings that are already agreed restart nothing");
  Presigs presigs;
  check(exchangeCommitments(swap) && revealNonces(swap) && signBoth(swap, presigs) && exchangePresigs(swap, presigs),
        "session two completes");
  std::vector<CryptoNote::Transaction> claims;
  check(spendAll(alice, &swap.bob.params.adaptorSecret, claims) && allVerify(claims, 13 * COIN, rings),
        "and its claims verify");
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
  check(alice.acceptTerms(terms, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "identical terms are a repeat, not an error");
  MsgNoteTerms secondTerms = terms;
  ++secondTerms.refundHeight;
  check(!alice.acceptTerms(secondTerms, REFUND_HEIGHT - 100, CURRENT_HEIGHT).empty(), "other terms after the first are refused");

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
  check(alice.acceptKeyImages(bobImages).empty(), "identical images are a repeat, not an error");
  MsgNoteKeyImages otherImages = bobImages;
  otherImages.images[0] = Crypto::rand<Crypto::KeyImage>();
  check(!alice.acceptKeyImages(otherImages).empty(), "other images after the first are refused");
  MsgNoteKeyImages otherAdaptors = bobImages;
  otherAdaptors.adaptorHashed[0] = randomKey();
  check(!alice.acceptKeyImages(otherAdaptors).empty(), "other adaptor points after the first are refused");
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
  CryptoNote::Transaction early3;
  check(!alice.spendTransaction(0, nullptr, early3), "no claim is assembled before the peer's responses arrive");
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
  restartNoteSessions(restarted.alice.params.noteEscrow);
  MsgNoteNonceCommit fresh;
  check(restarted.alice.session().makeNonceCommit(fresh), "the claimer commits to new nonces");
  bool restartedSession = false;
  check(!bob.acceptNonceCommit(fresh, restartedSession).empty() && !restartedSession && bob.allPeerPresigsAccepted(),
        "the funder keeps the claimer's partials and refuses the new commitment");

  check(bob.makePresig(feeFloor, presigs.bob) && swap.bob.session().signedOurPresig(), "the funder signs");
  presigs.alice = aliceFirst;
  check(exchangePresigs(swap, presigs), "the claimer accepts the funder's partials");
  Swap restartedFunder = swap;
  restartNoteSessions(restartedFunder.bob.params.noteEscrow);
  MsgNoteNonceCommit funderFresh;
  check(restartedFunder.bob.session().makeNonceCommit(funderFresh), "the funder commits to new nonces");
  check(!alice.acceptNonceCommit(funderFresh, restartedSession).empty() && !restartedSession &&
            alice.allPeerPresigsAccepted(),
        "the claimer keeps the funder's partials and refuses the new commitment");
  std::vector<CryptoNote::Transaction> claims;
  check(spendAll(swap.alice.session(), &swap.bob.params.adaptorSecret, claims) && allVerify(claims, 13 * COIN, rings),
        "the claims still complete");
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
  std::vector<CryptoNote::Transaction> claims;
  check(spendAll(swap.alice.session(), &swap.bob.params.adaptorSecret, claims) && allVerify(claims, 13 * COIN, changed),
        "the claims verify over the new rings");
  check(!swap.alice.session().proposeRings(rings, PAYOUT, 3, message), "rings cannot change once the peer's partials are held");
  check(swap.bob.session().acceptRings(message, 3).empty(), "a repeat of the agreed rings is a success");
  message.ringKeys[0][1] = randomKey();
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
  std::vector<CryptoNote::Transaction> firstClaims;
  check(spendAll(first.alice.session(), &first.bob.params.adaptorSecret, firstClaims), "the first claims complete");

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
  std::vector<CryptoNote::Transaction> secondClaims;
  check(spendAll(alice, &second.bob.params.adaptorSecret, secondClaims), "the second claims complete");
  const std::vector<std::string> firstPrefixes = prefixHashes(firstClaims);
  const std::vector<std::string> secondPrefixes = prefixHashes(secondClaims);
  for (size_t group = 0; group < alice.claimCount(); ++group)
    check(firstPrefixes[group] != secondPrefixes[group], "the claims differ");
  for (size_t i = 0; i < rings.size(); ++i) {
    for (size_t j = 0; j < rings[i].keys.size(); ++j) {
      if (j == rings[i].realIndex) continue;
      check(std::memcmp(&signaturesInNoteOrder(firstClaims)[i][j], &signaturesInNoteOrder(secondClaims)[i][j], sizeof(Crypto::Signature)) != 0,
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
  check(!alice.recordFunding(fundingTx, offByOne), "an output that is one atomic unit off is refused");
  offByOne[1].amount -= 2;
  check(!alice.recordFunding(fundingTx, offByOne), "an output below the note amount is refused");
  check(alice.recordFunding(fundingTx, outputs), "outputs with matching amounts are recorded");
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
  std::vector<CryptoNote::Transaction> claims;
  std::vector<CryptoNote::Transaction> bobClaims;
  check(spendAll(alice, &swap.bob.params.adaptorSecret, claims) && allVerify(claims, 13 * COIN, rings),
        "the claims verify with the fixed fee");
  check(spendAll(bob, nullptr, bobClaims), "the funder assembles the presigned claims");
  check(prefixHashes(claims) == prefixHashes(bobClaims), "both parties assemble the same claims");
  reloadInPlace(swap.alice);
  std::vector<CryptoNote::Transaction> reloadedClaims;
  check(spendAll(swap.alice.session(), &swap.bob.params.adaptorSecret, reloadedClaims), "a reloaded session still claims");
  check(prefixHashes(claims) == prefixHashes(reloadedClaims), "the fee table survives a reload");
  for (size_t group = 0; group < alice.claimCount(); ++group) {
    const CryptoNote::Transaction& claim = claims[group];
    uint64_t inputTotal = 0;
    for (const CryptoNote::TransactionInput& input : claim.inputs) inputTotal += boost::get<CryptoNote::KeyInput>(input).amount;
    uint64_t outputTotal = 0;
    for (const CryptoNote::TransactionOutput& output : claim.outputs) outputTotal += output.amount;
    check(inputTotal - outputTotal >= feeFloor(claim.outputs.size()) && inputTotal - outputTotal < feeFloor(claim.outputs.size()) + 5000,
          "every claim pays the fee floor of the presig, not the changed one");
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
  std::vector<CryptoNote::Transaction> firstClaims;
  check(spendAll(first.alice.session(), &first.bob.params.adaptorSecret, firstClaims), "the first claims complete");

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
  std::vector<CryptoNote::Transaction> secondClaims;
  check(spendAll(second.alice.session(), &second.bob.params.adaptorSecret, secondClaims), "the second claims complete");
  for (size_t i = 0; i < rings.size(); ++i) {
    for (size_t j = 0; j < rings[i].keys.size(); ++j) {
      if (j == rings[i].realIndex) continue;
      check(std::memcmp(&signaturesInNoteOrder(firstClaims)[i][j], &signaturesInNoteOrder(secondClaims)[i][j], sizeof(Crypto::Signature)) != 0,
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
  std::vector<CryptoNote::Transaction> firstClaims;
  check(spendAll(first.alice.session(), &first.bob.params.adaptorSecret, firstClaims), "the first claims complete");

  NoteSwapSession alice = second.alice.session();
  NoteSwapSession bob = second.bob.session();
  MsgNoteRings message;
  check(alice.proposeRings(rings, PAYOUT, 4, message) && bob.acceptRings(message, 4).empty(), "the same rings are re-agreed");
  check(exchangeCommitments(second) && revealNonces(second), "fresh nonces commit and reveal");
  Presigs again;
  check(signBoth(second, again) && exchangePresigs(second, again), "the second claim is presigned");
  std::vector<CryptoNote::Transaction> secondClaims;
  check(spendAll(second.alice.session(), &second.bob.params.adaptorSecret, secondClaims), "the second claims complete");
  check(prefixHashes(firstClaims) == prefixHashes(secondClaims), "the two sets of claims have the same prefixes");
  for (size_t i = 0; i < rings.size(); ++i) {
    for (size_t j = 0; j < rings[i].keys.size(); ++j) {
      if (j == rings[i].realIndex) continue;
      check(std::memcmp(&signaturesInNoteOrder(firstClaims)[i][j], &signaturesInNoteOrder(secondClaims)[i][j], sizeof(Crypto::Signature)) != 0,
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
  testOtherNotesAreNeverGrouped();
  testFeeTransactionCannotBeRedirected();
  testFeeNotesAreSignedLikeTheOthers();
  testFullFlow(10 * COIN, 1, 1, false);
  testFullFlow(13 * COIN, 2, 3, false);
  testFullFlow(58 * COIN, 7, 3, false);
  testFullFlow(13 * COIN, 2, 3, true);
  testFullFlow(58 * COIN, 7, 1, true);
  testFullFlow(23000 * COIN, 23, 2, false);
  testCrashAfterSigningKeepsTheSession();
  testConsumedNonceWithoutStoredResponseNeverSigns();
  testCommitmentsAreStableAndRestartIsRefusedOnceSigned();
  testNoSecondSignatureInOneSession();
  testSessionNumbersOrderRestarts();
  testSkippedSessionNumbersAreAdopted();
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
