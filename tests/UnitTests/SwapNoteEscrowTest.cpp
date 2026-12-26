#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "SwapDaemon/SwapFee.h"
#include "SwapDaemon/SwapNoteEscrow.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteCore/WalletOutputs.h"
#include "Logging/ConsoleLogger.h"

using namespace XfgSwap;

static int checksRun = 0;
static int checksFailed = 0;

#define CHECK(cond)                                                               \
  do {                                                                            \
    ++checksRun;                                                                  \
    if (!(cond)) {                                                                \
      ++checksFailed;                                                             \
      std::printf("FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__);               \
    }                                                                             \
  } while (0)

namespace {

constexpr uint64_t COIN = 10000000ULL;

bool same(const Crypto::Hash& a, const Crypto::Hash& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

void testNotePlanning() {
  std::vector<uint64_t> amounts;
  CHECK(planSwapNotes(10 * COIN, amounts) && amounts == std::vector<uint64_t>({10 * COIN}));
  CHECK(planSwapNotes(13 * COIN, amounts) && amounts == std::vector<uint64_t>({10 * COIN, 3 * COIN}));
  CHECK(planSwapNotes(1444000000ULL, amounts) && amounts.size() == 7);
  CHECK(!planSwapNotes(0, amounts) && amounts.empty());
  CHECK(!planSwapNotes(10 * COIN + 1, amounts));
  CHECK(!planSwapNotes(10 * COIN + 500, amounts));

  const uint64_t largestNote = 10000000000ULL;
  const uint64_t thirtyThree = 33 * largestNote;
  const uint64_t thirtyTwoOrFewer = 32 * largestNote;
  std::vector<uint64_t> notes;
  CryptoNote::splitIntoNotes(CryptoNote::AssetType::XFG, thirtyThree, notes);
  CHECK(notes.size() > MAX_SWAP_NOTES);
  CHECK(!planSwapNotes(thirtyThree, amounts));
  notes.clear();
  CryptoNote::splitIntoNotes(CryptoNote::AssetType::XFG, thirtyTwoOrFewer, notes);
  CHECK(notes.size() == MAX_SWAP_NOTES);
  CHECK(planSwapNotes(thirtyTwoOrFewer, amounts) && amounts.size() == notes.size());
}

struct OfferFixture {
  Crypto::SecretKey partyASecret;
  Crypto::SecretKey partyBSecret;
  Crypto::SecretKey refundSecret;
  Crypto::Hash swapId{};
  SwapNoteOffer offer;
  SwapNoteAgreement agreement;

  OfferFixture() {
    Crypto::generate_keys(offer.keys.partyAKey, partyASecret);
    Crypto::generate_keys(offer.keys.partyBKey, partyBSecret);
    swapId.data[3] = 9;
    deriveSwapRefundKey(partyBSecret, swapId, refundSecret, offer.keys.refundKey);
    offer.keys.binding = swapNoteBinding(swapId);
    offer.keys.refundHeight = 5000;
    planSwapNotes(13 * COIN, offer.amounts);
    std::vector<SwapNote> notes;
    deriveSwapNotes(offer.keys, offer.amounts, notes);
    for (const SwapNote& note : notes) offer.noteKeys.push_back(note.key);
    agreement.binding = offer.keys.binding;
    agreement.partyAKey = offer.keys.partyAKey;
    agreement.partyBKey = offer.keys.partyBKey;
    agreement.xfgAmount = 13 * COIN;
    agreement.earliestRefundHeight = 4900;
    agreement.currentHeight = 4000;
  }
};

void testAliceRefusesBadNoteTerms() {
  OfferFixture honest;
  CHECK(swapNoteOfferRefusal(honest.offer, honest.agreement).empty());

  struct Case {
    const char* label;
    const char* reason;
    std::function<void(OfferFixture&)> corrupt;
  };
  const std::vector<Case> cases = {
      {"refund height one block too early", "earlier than the agreed timelock", [](OfferFixture& f) { f.offer.keys.refundHeight = f.agreement.earliestRefundHeight - 1; }},
      {"refund height in the past", "not in the future", [](OfferFixture& f) { f.agreement.currentHeight = f.offer.keys.refundHeight; }},
      {"binding of another swap", "not bound to this swap", [](OfferFixture& f) { f.offer.keys.binding.data[0] ^= 1; }},
      {"party A key replaced", "different party A key", [](OfferFixture& f) { f.offer.keys.partyAKey = f.offer.keys.refundKey; }},
      {"party B key replaced", "different party B key", [](OfferFixture& f) { f.offer.keys.partyBKey = f.offer.keys.refundKey; }},
      {"refund key equal to party B", "repeats a swap key", [](OfferFixture& f) { f.offer.keys.refundKey = f.offer.keys.partyBKey; }},
      {"refund key equal to party A", "repeats a swap key", [](OfferFixture& f) { f.offer.keys.refundKey = f.offer.keys.partyAKey; }},
      {"refund scheme unknown", "unknown refund signature scheme", [](OfferFixture& f) { f.offer.keys.refundScheme = 2; }},
      {"refund scheme zero", "unknown refund signature scheme", [](OfferFixture& f) { f.offer.keys.refundScheme = 0; }},
      {"refund key not in the subgroup", "prime-order subgroup",
       [](OfferFixture& f) {
         const unsigned char ORDER_TWO[32] = {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
         std::memcpy(&f.offer.keys.refundKey, ORDER_TWO, 32);
       }},
      {"no notes", "outside 1..32", [](OfferFixture& f) { f.offer.amounts.clear(); f.offer.noteKeys.clear(); }},
      {"note keys missing", "note key count differs", [](OfferFixture& f) { f.offer.noteKeys.pop_back(); }},
      {"amount not canonical", "not a canonical denomination", [](OfferFixture& f) { f.offer.amounts[0] += 1; }},
      {"amounts sum differs", "do not add up", [](OfferFixture& f) { f.agreement.xfgAmount += 1000; }},
      {"amounts not the agreed split", "not the agreed split", [](OfferFixture& f) { std::swap(f.offer.amounts[0], f.offer.amounts[1]); }},
      {"note key of another note", "differs from the key the terms derive", [](OfferFixture& f) { std::swap(f.offer.noteKeys[0], f.offer.noteKeys[1]); }},
      {"note key flipped", "differs from the key the terms derive", [](OfferFixture& f) { f.offer.noteKeys[1].data[2] ^= 1; }},
      {"more than thirty-two notes", "outside 1..32",
       [](OfferFixture& f) {
         f.offer.amounts.assign(33, 1000);
         f.offer.noteKeys.assign(33, f.offer.keys.partyAKey);
       }},
  };
  for (const Case& item : cases) {
    OfferFixture fixture;
    item.corrupt(fixture);
    const std::string refusal = swapNoteOfferRefusal(fixture.offer, fixture.agreement);
    ++checksRun;
    if (refusal.find(item.reason) == std::string::npos) {
      ++checksFailed;
      std::printf("FAIL: [%s] refused as \"%s\", wanted \"%s\"\n", item.label, refusal.c_str(), item.reason);
    }
  }
}

void testNoteKeyCommitsToTheRefundScheme() {
  OfferFixture fixture;
  std::vector<SwapNote> honest;
  CHECK(deriveSwapNotes(fixture.offer.keys, fixture.offer.amounts, honest));
  CHECK(!honest.empty());
  for (const SwapNote& note : honest) CHECK(note.terms.refundScheme == Crypto::SIGNATURE_SCHEME_ED25519);
  for (uint8_t scheme : {uint8_t(0), uint8_t(2), uint8_t(255)}) {
    SwapNoteKeys other = fixture.offer.keys;
    other.refundScheme = scheme;
    std::vector<SwapNote> changed;
    CHECK(deriveSwapNotes(other, fixture.offer.amounts, changed));
    CHECK(changed.size() == honest.size());
    for (size_t i = 0; i < honest.size(); ++i) {
      CHECK(std::memcmp(&honest[i].key, &changed[i].key, sizeof(Crypto::PublicKey)) != 0);
      Crypto::EllipticCurveScalar honestTweak;
      Crypto::EllipticCurveScalar changedTweak;
      CHECK(Crypto::swapNoteTweak(honest[i].terms, honestTweak) && Crypto::swapNoteTweak(changed[i].terms, changedTweak));
      CHECK(std::memcmp(&honestTweak, &changedTweak, sizeof(honestTweak)) != 0);
    }
  }
}

void testSignerEnforcesCommitThenRevealThenSingleUse() {
  Crypto::Hash binding{};
  binding.data[0] = 7;
  Crypto::PublicKey noteKey;
  Crypto::SecretKey noteSecret;
  Crypto::generate_keys(noteKey, noteSecret);

  SwapNoteSigner alice(binding, 0, noteKey);
  SwapNoteSigner bob(binding, 0, noteKey);
  Crypto::SwapNoteNonce scratch;
  Crypto::DLEQProof scratchProof;
  CHECK(!alice.revealNonce(Crypto::SwapNoteRole::PartyA, scratch, scratchProof));
  CHECK(alice.prepare());
  CHECK(!alice.prepare());
  CHECK(bob.prepare());
  CHECK(!alice.revealNonce(Crypto::SwapNoteRole::PartyA, scratch, scratchProof));

  Crypto::SwapNoteNonce bobNonceEarly = bob.ourPublicNonce();
  Crypto::DLEQProof bobProof;
  CHECK(!alice.acceptPeerNonce(Crypto::SwapNoteRole::PartyB, bobNonceEarly.point, bobNonceEarly.hashedPoint, bobProof));

  CHECK(alice.acceptPeerCommitment(bob.commitment()));
  CHECK(bob.acceptPeerCommitment(alice.commitment()));
  CHECK(alice.acceptPeerCommitment(bob.commitment()));
  Crypto::Hash other = bob.commitment();
  other.data[0] ^= 1;
  CHECK(!alice.acceptPeerCommitment(other));

  Crypto::SwapNoteNonce unrelated;
  CHECK(Crypto::generateSwapNoteNonce(noteKey, unrelated));
  const Crypto::SwapNoteRole aliceRole = Crypto::SwapNoteRole::PartyA;
  const Crypto::SwapNoteRole bobRole = Crypto::SwapNoteRole::PartyB;
  Crypto::DLEQProof unrelatedProof;
  const Crypto::Hash unrelatedContext =
      Crypto::swapNoteNonceProofContext(binding, 0, bobRole, bob.commitment());
  CHECK(Crypto::generateSwapNoteNonceProof(unrelated, noteKey, unrelatedContext, unrelatedProof));
  CHECK(!alice.acceptPeerNonce(bobRole, unrelated.point, unrelated.hashedPoint, unrelatedProof));
  CHECK(!alice.acceptPeerNonce(bobRole, bobNonceEarly.point, unrelated.hashedPoint, unrelatedProof));
  CHECK(!alice.acceptPeerNonce(bobRole, unrelated.point, bobNonceEarly.hashedPoint, unrelatedProof));

  Crypto::EllipticCurveScalar challenge{};
  challenge.data[0] = 5;
  Crypto::SecretKey partial;
  Crypto::PublicKey partialPublic;
  Crypto::generate_keys(partialPublic, partial);
  Crypto::EllipticCurveScalar response;
  CHECK(!alice.partialResponse(challenge, partial, response));

  CHECK(alice.revealNonce(aliceRole, scratch, scratchProof));
  CHECK(!alice.partialResponse(challenge, partial, response));
  Crypto::SwapNoteNonce bobRevealed;
  CHECK(bob.revealNonce(bobRole, bobRevealed, bobProof));
  CHECK(!alice.acceptPeerNonce(aliceRole, bobRevealed.point, bobRevealed.hashedPoint, bobProof));
  Crypto::DLEQProof tamperedProof = bobProof;
  tamperedProof.challenge.data[0] ^= 1;
  CHECK(!alice.acceptPeerNonce(bobRole, bobRevealed.point, bobRevealed.hashedPoint, tamperedProof));
  CHECK(alice.acceptPeerNonce(bobRole, bobRevealed.point, bobRevealed.hashedPoint, bobProof));
  CHECK(!alice.acceptPeerNonce(bobRole, bobRevealed.point, bobRevealed.hashedPoint, bobProof));
  CHECK(alice.readyForChallenge());

  const SwapNoteSignerState beforeSigning = alice.state();
  CHECK(alice.partialResponse(challenge, partial, response));
  CHECK(alice.state().nonceConsumed);
  CHECK(!alice.readyForChallenge());
  CHECK(!alice.partialResponse(challenge, partial, response));

  SwapNoteSignerState reloaded = alice.state();
  SwapNoteSigner restored(reloaded);
  CHECK(!restored.partialResponse(challenge, partial, response));
  Crypto::SecretKey zero{};
  CHECK(std::memcmp(&restored.state().ourNonce.secret, &zero, sizeof(zero)) == 0);

  SwapNoteSignerState marked = beforeSigning;
  marked.nonceConsumed = true;
  SwapNoteSigner markedSigner(marked);
  CHECK(!markedSigner.partialResponse(challenge, partial, response));

  CHECK(!beforeSigning.nonceConsumed);
  SwapNoteSigner resumed(beforeSigning);
  CHECK(resumed.partialResponse(challenge, partial, response));
}

SwapNote noteWithKeys(uint32_t globalIndex) {
  SwapNote note;
  Crypto::SecretKey secret;
  Crypto::generate_keys(note.key, secret);
  note.globalIndex = globalIndex;
  return note;
}

Crypto::PublicKey freshKey() {
  Crypto::PublicKey key;
  Crypto::SecretKey secret;
  Crypto::generate_keys(key, secret);
  return key;
}

void testRingMembersMustCarryTheNoteAndBeSorted() {
  const SwapNote note = noteWithKeys(40);
  SwapNoteRingMembers honest;
  honest.globalIndices = {10, 40, 90};
  honest.keys = {freshKey(), note.key, freshKey()};
  honest.realIndex = 1;
  CHECK(ringMembersAreSound(honest, note, 3));
  CHECK(!ringMembersAreSound(honest, note, 4));

  SwapNoteRingMembers unsorted = honest;
  std::swap(unsorted.globalIndices[0], unsorted.globalIndices[2]);
  CHECK(!ringMembersAreSound(unsorted, note, 3));

  SwapNoteRingMembers repeated = honest;
  repeated.globalIndices[2] = 40;
  CHECK(!ringMembersAreSound(repeated, note, 3));

  SwapNoteRingMembers wrongIndex = honest;
  wrongIndex.globalIndices[1] = 41;
  CHECK(!ringMembersAreSound(wrongIndex, note, 3));

  SwapNoteRingMembers wrongKey = honest;
  wrongKey.keys[1] = freshKey();
  CHECK(!ringMembersAreSound(wrongKey, note, 3));

  SwapNoteRingMembers outOfRange = honest;
  outOfRange.realIndex = 3;
  CHECK(!ringMembersAreSound(outOfRange, note, 3));

  SwapNoteRingMembers invalidDecoy = honest;
  std::memset(&invalidDecoy.keys[0], 0xff, sizeof(Crypto::PublicKey));
  CHECK(!ringMembersAreSound(invalidDecoy, note, 3));

  SwapNoteRingMembers ragged = honest;
  ragged.keys.pop_back();
  CHECK(!ringMembersAreSound(ragged, note, 2));

  SwapNoteRingMembers largest;
  for (uint32_t index = 0; index <= CryptoNote::parameters::MAX_TX_MIXIN_SIZE; ++index) {
    largest.globalIndices.push_back(index);
    largest.keys.push_back(index == 0 ? note.key : freshKey());
  }
  SwapNote first = note;
  first.globalIndex = 0;
  CHECK(ringMembersAreSound(largest, first, 3));
  largest.globalIndices.push_back(CryptoNote::parameters::MAX_TX_MIXIN_SIZE + 1);
  largest.keys.push_back(freshKey());
  CHECK(!ringMembersAreSound(largest, first, 3));
}

void testPayoutPlanKeepsTheFeeAndTheOutputFloor() {
  const MinimumFee floor = [](size_t outputs) { return std::max<uint64_t>(8000, 1000 * outputs); };
  std::vector<uint64_t> payout;
  CHECK(!planSwapPayout(0, floor, payout));
  CHECK(!planSwapPayout(8000, floor, payout));
  CHECK(planSwapPayout(10 * COIN, floor, payout));
  uint64_t paid = 0;
  for (uint64_t amount : payout) paid += amount;
  CHECK(10 * COIN - paid >= floor(payout.size()));

  const uint64_t manyNotes = 1444000000ULL;
  CHECK(planSwapPayout(manyNotes, floor, payout) && payout.size() > 1);
  paid = 0;
  for (uint64_t amount : payout) paid += amount;
  CHECK(manyNotes - paid >= floor(payout.size()));

  const MinimumFee steep = [](size_t outputs) { return 100000ULL * outputs; };
  CHECK(planSwapPayout(manyNotes, steep, payout));
  paid = 0;
  for (uint64_t amount : payout) paid += amount;
  CHECK(manyNotes - paid >= steep(payout.size()));
}

void testClaimTxKeyIsSharedAndBoundToTheSwapAndDestination() {
  Crypto::SecretKey aliceSecret;
  Crypto::SecretKey bobSecret;
  Crypto::PublicKey alicePublic;
  Crypto::PublicKey bobPublic;
  Crypto::generate_keys(alicePublic, aliceSecret);
  Crypto::generate_keys(bobPublic, bobSecret);
  CryptoNote::AccountPublicAddress destination;
  destination.spendPublicKey = freshKey();
  destination.viewPublicKey = freshKey();
  Crypto::Hash binding{};
  binding.data[0] = 3;

  std::vector<SwapNote> spent{noteWithKeys(40)};
  std::vector<SwapNoteRingMembers> rings(1);
  rings[0].globalIndices = {10, 40, 90};

  CryptoNote::KeyPair first;
  CryptoNote::KeyPair second;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, destination, 0, spent, rings, first));
  CHECK(swapClaimTxKey(bobSecret, alicePublic, binding, destination, 0, spent, rings, second));
  CHECK(std::memcmp(&first.secretKey, &second.secretKey, sizeof(first.secretKey)) == 0);
  CHECK(std::memcmp(&first.publicKey, &second.publicKey, sizeof(first.publicKey)) == 0);

  CryptoNote::KeyPair otherSwap;
  Crypto::Hash otherBinding = binding;
  otherBinding.data[0] = 4;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, otherBinding, destination, 0, spent, rings, otherSwap));
  CHECK(std::memcmp(&first.secretKey, &otherSwap.secretKey, sizeof(first.secretKey)) != 0);

  CryptoNote::KeyPair otherSpend;
  CryptoNote::AccountPublicAddress changedSpend = destination;
  changedSpend.spendPublicKey = freshKey();
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, changedSpend, 0, spent, rings, otherSpend));
  CHECK(std::memcmp(&first.secretKey, &otherSpend.secretKey, sizeof(first.secretKey)) != 0);

  CryptoNote::KeyPair otherView;
  CryptoNote::AccountPublicAddress changedView = destination;
  changedView.viewPublicKey = freshKey();
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, changedView, 0, spent, rings, otherView));
  CHECK(std::memcmp(&first.secretKey, &otherView.secretKey, sizeof(first.secretKey)) != 0);

  CryptoNote::KeyPair otherNote;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, destination, 1, spent, rings, otherNote));
  CHECK(std::memcmp(&first.secretKey, &otherNote.secretKey, sizeof(first.secretKey)) != 0);

  std::vector<SwapNoteRingMembers> otherRings = rings;
  otherRings[0].globalIndices[2] = 91;
  CryptoNote::KeyPair otherRing;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, destination, 0, spent, otherRings, otherRing));
  CHECK(std::memcmp(&first.secretKey, &otherRing.secretKey, sizeof(first.secretKey)) != 0);

  std::vector<SwapNote> otherSpent = spent;
  otherSpent[0].keyImage.data[0] ^= 1;
  CryptoNote::KeyPair otherImage;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, destination, 0, otherSpent, rings, otherImage));
  CHECK(std::memcmp(&first.secretKey, &otherImage.secretKey, sizeof(first.secretKey)) != 0);
}

void testRefundOnlyForTheFundersRefundKey() {
  Crypto::SecretKey refundSecret;
  Crypto::PublicKey refundPublic;
  Crypto::generate_keys(refundPublic, refundSecret);
  SwapNote note = noteWithKeys(5);
  note.terms.refundKey = freshKey();
  note.terms.amount = 10 * COIN;
  note.imagesKnown = true;
  SwapPayout payout;
  payout.address.spendPublicKey = freshKey();
  payout.address.viewPublicKey = freshKey();
  Crypto::generate_keys(payout.txKey.publicKey, payout.txKey.secretKey);
  const MinimumFee floor = [](size_t outputs) { return std::max<uint64_t>(8000, 1000 * outputs); };
  CryptoNote::Transaction tx;
  CHECK(!buildSwapRefund({note}, refundSecret, payout, floor, tx));
  note.terms.refundKey = refundPublic;
  CHECK(buildSwapRefund({note}, refundSecret, payout, floor, tx));
  note.imagesKnown = false;
  CHECK(!buildSwapRefund({note}, refundSecret, payout, floor, tx));
}

void testSignerRefusesTorsionNoncesAndSigningBeforeReveal() {
  Crypto::Hash binding{};
  binding.data[0] = 11;
  Crypto::PublicKey noteKey = freshKey();

  const unsigned char ORDER_TWO[32] = {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
  Crypto::PublicKey torsion;
  std::memcpy(&torsion, ORDER_TWO, 32);
  SwapNoteSigner victim(binding, 0, noteKey);
  CHECK(victim.prepare());
  CHECK(victim.acceptPeerCommitment(Crypto::swapNoteNonceCommitment(binding, 0, torsion, torsion)));
  Crypto::DLEQProof noProof;
  CHECK(!victim.acceptPeerNonce(Crypto::SwapNoteRole::PartyB, torsion, torsion, noProof));

  SwapNoteSigner quiet(binding, 0, noteKey);
  SwapNoteSigner peer(binding, 0, noteKey);
  CHECK(quiet.prepare() && peer.prepare());
  CHECK(quiet.acceptPeerCommitment(peer.commitment()));
  Crypto::SwapNoteNonce peerNonce;
  Crypto::DLEQProof peerProof;
  CHECK(peer.acceptPeerCommitment(quiet.commitment()));
  CHECK(peer.revealNonce(Crypto::SwapNoteRole::PartyB, peerNonce, peerProof));
  CHECK(quiet.acceptPeerNonce(Crypto::SwapNoteRole::PartyB, peerNonce.point, peerNonce.hashedPoint, peerProof));
  Crypto::EllipticCurveScalar challenge{};
  challenge.data[0] = 9;
  Crypto::SecretKey partialSecret;
  Crypto::PublicKey partialPublic;
  Crypto::generate_keys(partialPublic, partialSecret);
  Crypto::EllipticCurveScalar response;
  CHECK(!quiet.partialResponse(challenge, partialSecret, response));
}

}  // namespace

void testFeeNotesHoldTheWholeFeeAndTheNetworkFee() {
  const uint64_t networkFee = CryptoNote::parameters::MINIMUM_FEE_8KH;
  size_t sizes = 0, wrong = 0, mostNotes = 0;
  for (uint64_t scale = 1; scale <= maxSwapAmount(); scale *= 10) {
    for (uint64_t digits = 1; digits < 100; ++digits) {
      const uint64_t amount = digits * scale;
      if (amount < 30000 || amount > maxSwapAmount() || amount % SWAP_NOTE_UNIT != 0) continue;
      ++sizes;
      const uint64_t fee = swapProtocolFee(amount);
      std::vector<uint64_t> notes;
      uint64_t total = 0;
      if (planSwapFeeNotes(fee, networkFee, notes)) {
        for (uint64_t note : notes) total += note;
      }
      mostNotes = std::max(mostNotes, notes.size());
      if (fee * 50 != amount || total < fee + networkFee || total >= fee + networkFee + SWAP_NOTE_UNIT) ++wrong;
    }
  }
  CHECK(sizes > 400);
  CHECK(wrong == 0);
  CHECK(mostNotes <= MAX_SWAP_NOTES);
  Crypto::Hash binding{};
  binding.data[0] = 1;
  CHECK(!same(swapFeeNoteBinding(binding), binding));
  Crypto::EllipticCurvePoint shared{};
  shared.data[0] = 7;
  uint32_t lowest = UINT32_MAX, highest = 0;
  for (uint32_t swap = 0; swap < 2000; ++swap) {
    std::memcpy(binding.data, &swap, sizeof(swap));
    const uint32_t due = swapFeeSendHeight(shared, binding, 1000, 2000);
    lowest = std::min(lowest, due);
    highest = std::max(highest, due);
  }
  CHECK(lowest == 1001 && highest == 1024);
  CHECK(swapFeeSendHeight(shared, binding, 1000, 1061) == 1001);
  CHECK(swapFeeSendHeight(shared, binding, 1000, 1060) == 1000);
  CHECK(swapFeeSendHeight(shared, binding, 1000, 900) == 1000);
}

void testClaimPaysWhatTheWalletPaysForTheSameAmount() {
  Logging::ConsoleLogger logger(Logging::ERROR);
  const CryptoNote::Currency currency = CryptoNote::CurrencyBuilder(logger).currency();
  const MinimumFee floors = [&](size_t outputs) { return currency.minimumFee(CryptoNote::BLOCK_MAJOR_VERSION_11, outputs); };
  size_t aboveTheFloor = 0;
  for (uint64_t total = 10000; total < 40000000; total += 7000) {
    std::vector<uint64_t> claim;
    CryptoNote::XfgChange wallet;
    const bool planned = planSwapPayout(total, floors, claim);
    CHECK(planned == (CryptoNote::settleXfgChange(currency, total, 0, currency.minimumFee(), CryptoNote::BLOCK_MAJOR_VERSION_11, wallet) &&
                      !wallet.amounts.empty()));
    if (!planned) continue;
    std::sort(claim.begin(), claim.end());
    std::sort(wallet.amounts.begin(), wallet.amounts.end());
    CHECK(claim == wallet.amounts);
    uint64_t paid = 0;
    for (uint64_t amount : claim) paid += amount;
    CHECK(total - paid == wallet.fee);
    if (wallet.fee > floors(claim.size())) ++aboveTheFloor;
  }
  CHECK(aboveTheFloor > 0);
}

void testClaimIsCutLikeAPaymentAndItsChange() {
  Logging::ConsoleLogger logger(Logging::ERROR);
  const CryptoNote::Currency currency = CryptoNote::CurrencyBuilder(logger).currency();
  const MinimumFee floors = [&](size_t outputs) { return currency.minimumFee(CryptoNote::BLOCK_MAJOR_VERSION_11, outputs); };
  const auto sumOf = [](const std::vector<uint64_t>& amounts) {
    uint64_t total = 0;
    for (uint64_t amount : amounts) total += amount;
    return total;
  };
  CHECK(!noteCanPayItsClaim(3000, floors));
  CHECK(!noteCanPayItsClaim(8000, floors));
  CHECK(noteCanPayItsClaim(10000, floors));

  size_t cut = 0, total = 0, differing = 0;
  for (uint64_t note : CryptoNote::parameters::XFG_NOTE_DENOMINATIONS) {
    if (!noteCanPayItsClaim(note, floors)) continue;
    std::vector<uint64_t> previous;
    for (uint32_t i = 0; i < 400; ++i) {
      const uint64_t label[2] = {note, i};
      Crypto::SecretKey seed;
      const Crypto::Hash hash = Crypto::cn_fast_hash(label, sizeof(label));
      std::memcpy(&seed, &hash, sizeof(seed));
      std::vector<uint64_t> outputs, again;
      CHECK(planSwapCut(note, floors, seed, outputs) && planSwapCut(note, floors, seed, again) && outputs == again);
      CHECK(std::is_sorted(outputs.begin(), outputs.end()));
      const uint64_t paid = sumOf(outputs);
      CHECK(paid < note && note - paid >= floors(outputs.size()));
      if (note < 100000) continue;
      ++total;
      differing += outputs != previous;
      previous = outputs;
      // Some part of the outputs is a payment whose change the wallet would make of the rest.
      bool likeAWallet = false;
      for (size_t mask = 1; !likeAWallet && outputs.size() < 20 && mask < (size_t(1) << outputs.size()); ++mask) {
        std::vector<uint64_t> payment, change;
        for (size_t n = 0; n < outputs.size(); ++n) (mask >> n & 1 ? payment : change).push_back(outputs[n]);
        std::vector<uint64_t> expected;
        CryptoNote::splitIntoNotes(CryptoNote::AssetType::XFG, sumOf(payment), expected);
        std::sort(expected.begin(), expected.end());
        CryptoNote::XfgChange wallet;
        if (change.empty() || sumOf(payment) == sumOf(change) || expected != payment ||
            !CryptoNote::settleXfgChange(currency, note - sumOf(payment), payment.size(), currency.minimumFee(),
                                         CryptoNote::BLOCK_MAJOR_VERSION_11, wallet))
          continue;
        std::sort(wallet.amounts.begin(), wallet.amounts.end());
        likeAWallet = wallet.amounts == change && wallet.fee == note - paid;
      }
      cut += likeAWallet || outputs.size() >= 20;
    }
  }
  CHECK(total > 0 && cut == total);
  CHECK(differing > total / 2);
}

int main() {
  testClaimIsCutLikeAPaymentAndItsChange();
  testClaimPaysWhatTheWalletPaysForTheSameAmount();
  testNotePlanning();
  testFeeNotesHoldTheWholeFeeAndTheNetworkFee();
  testAliceRefusesBadNoteTerms();
  testNoteKeyCommitsToTheRefundScheme();
  testSignerEnforcesCommitThenRevealThenSingleUse();
  testRingMembersMustCarryTheNoteAndBeSorted();
  testPayoutPlanKeepsTheFeeAndTheOutputFloor();
  testClaimTxKeyIsSharedAndBoundToTheSwapAndDestination();
  testRefundOnlyForTheFundersRefundKey();
  testSignerRefusesTorsionNoncesAndSigningBeforeReveal();
  std::printf("Passed: %d / %d\n", checksRun - checksFailed, checksRun);
  return checksFailed == 0 ? 0 : 1;
}
