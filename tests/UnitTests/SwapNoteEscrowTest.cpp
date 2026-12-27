#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "SwapDaemon/SwapNoteEscrow.h"
#include "CryptoNoteCore/NoteDenominations.h"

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

uint64_t sumOfNotes(const std::vector<uint64_t>& amounts) {
  uint64_t total = 0;
  for (uint64_t amount : amounts) total += amount;
  return total;
}

std::vector<uint64_t> everyTwoDigitSizeUpTo(uint64_t largest) {
  std::vector<uint64_t> sizes;
  for (uint64_t scale = 1; scale <= largest; scale *= 10) {
    for (uint64_t digits = 1; digits < 100; ++digits) {
      const uint64_t size = digits * scale;
      if (size >= COIN && size <= largest) sizes.push_back(size);
    }
  }
  std::sort(sizes.begin(), sizes.end());
  sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
  return sizes;
}

void testEveryRoundSizePlansItsNotesAndFee() {
  using Amount = boost::multiprecision::uint256_t;
  const std::vector<uint64_t> sizes = everyTwoDigitSizeUpTo(9900 * COIN);
  CHECK(sizes.size() == 360);
  CHECK(sizes.front() == COIN && sizes.back() == 9900 * COIN);
  size_t wrong = 0;
  for (uint64_t size : sizes) {
    SwapNotePlan plan;
    SwapFeeQuote quote;
    const Amount counter = Amount(size) * 7 + 1;
    bool right = planSwapNotes(size, plan) && quoteSwapFees(size, counter, quote);
    right = right && sumOfNotes(plan.swapNotes) == size && plan.protocolFee == size / 50 &&
            sumOfNotes(plan.feeNotes) == size / 50 + 10000 && plan.feeNotes.back() == 10000 &&
            plan.amounts().size() == plan.swapNotes.size() + plan.feeNotes.size() &&
            plan.amounts().size() <= MAX_SWAP_NOTES;
    for (uint64_t note : plan.amounts())
      right = right && note >= 10000 && CryptoNote::isCanonicalNote(CryptoNote::AssetType::XFG, note);
    right = right && quote.feeEach == size / 100 && quote.protocolFee == plan.protocolFee &&
            quote.counterToLock == counter + (counter + 99) / 100;
    if (!right) {
      ++wrong;
      std::printf("FAIL: size %llu\n", static_cast<unsigned long long>(size));
    }
  }
  CHECK(wrong == 0);
}

void testSizeRule() {
  SwapNotePlan plan;
  CHECK(planSwapNotes(10 * COIN, plan) && plan.swapNotes == std::vector<uint64_t>({10 * COIN}));
  CHECK(plan.feeNotes == std::vector<uint64_t>({1000000, 1000000, 10000}));
  CHECK(planSwapNotes(13 * COIN, plan) && plan.swapNotes == std::vector<uint64_t>({10 * COIN, 3 * COIN}));
  CHECK(planSwapNotes(COIN, plan));
  CHECK(!planSwapNotes(0, plan) && plan.amounts().empty());
  CHECK(!planSwapNotes(COIN - COIN / 10, plan) && !planSwapNotes(99 * COIN / 100, plan));
  CHECK(!planSwapNotes(101 * COIN, plan));
  CHECK(!planSwapNotes(101 * COIN / 100, plan));
  CHECK(!planSwapNotes(144 * COIN / 10, plan));
  CHECK(!planSwapNotes(1444000000ULL, plan));
  CHECK(!planSwapNotes(10 * COIN + 1, plan));
  CHECK(planSwapNotes(26000 * COIN, plan) && plan.amounts().size() == MAX_SWAP_NOTES);
  CHECK(!planSwapNotes(27000 * COIN, plan));
  CHECK(!planSwapNotes(99 * 100000000000000000ULL, plan));
}

void testCounterAmountOverflow() {
  using Amount = boost::multiprecision::uint256_t;
  const Amount largest = (std::numeric_limits<Amount>::max)();
  SwapFeeQuote quote;
  CHECK(quoteSwapFees(10 * COIN, 1, quote) && quote.counterToLock == 2);
  CHECK(quoteSwapFees(10 * COIN, 100, quote) && quote.counterToLock == 101);
  CHECK(quoteSwapFees(10 * COIN, 101, quote) && quote.counterToLock == 103);
  CHECK(!quoteSwapFees(10 * COIN, 0, quote));
  CHECK(!quoteSwapFees(101 * COIN, 100, quote) && quote.counterToLock == 0);
  CHECK(!quoteSwapFees(10 * COIN, largest, quote));
  CHECK(!quoteSwapFees(10 * COIN, largest - largest / 200, quote));
  const Amount fits = largest / 101 * 100;
  CHECK(quoteSwapFees(10 * COIN, fits, quote) && quote.counterToLock == fits + (fits + 99) / 100);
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
    SwapNotePlan plan;
    planSwapNotes(13 * COIN, plan);
    offer.amounts = plan.amounts();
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
      {"amounts sum differs", "do not add up", [](OfferFixture& f) { f.agreement.xfgAmount += COIN; }},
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

  CryptoNote::KeyPair first;
  CryptoNote::KeyPair second;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, 0, destination, first));
  CHECK(swapClaimTxKey(bobSecret, alicePublic, binding, 0, destination, second));
  CHECK(std::memcmp(&first.secretKey, &second.secretKey, sizeof(first.secretKey)) == 0);
  CHECK(std::memcmp(&first.publicKey, &second.publicKey, sizeof(first.publicKey)) == 0);

  CryptoNote::KeyPair otherGroup;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, 1, destination, otherGroup));
  CHECK(std::memcmp(&first.secretKey, &otherGroup.secretKey, sizeof(first.secretKey)) != 0);

  CryptoNote::KeyPair otherSwap;
  Crypto::Hash otherBinding = binding;
  otherBinding.data[0] = 4;
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, otherBinding, 0, destination, otherSwap));
  CHECK(std::memcmp(&first.secretKey, &otherSwap.secretKey, sizeof(first.secretKey)) != 0);

  CryptoNote::KeyPair otherSpend;
  CryptoNote::AccountPublicAddress changedSpend = destination;
  changedSpend.spendPublicKey = freshKey();
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, 0, changedSpend, otherSpend));
  CHECK(std::memcmp(&first.secretKey, &otherSpend.secretKey, sizeof(first.secretKey)) != 0);

  CryptoNote::KeyPair otherView;
  CryptoNote::AccountPublicAddress changedView = destination;
  changedView.viewPublicKey = freshKey();
  CHECK(swapClaimTxKey(aliceSecret, bobPublic, binding, 0, changedView, otherView));
  CHECK(std::memcmp(&first.secretKey, &otherView.secretKey, sizeof(first.secretKey)) != 0);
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

int main() {
  testEveryRoundSizePlansItsNotesAndFee();
  testSizeRule();
  testCounterAmountOverflow();
  testAliceRefusesBadNoteTerms();
  testSignerEnforcesCommitThenRevealThenSingleUse();
  testRingMembersMustCarryTheNoteAndBeSorted();
  testPayoutPlanKeepsTheFeeAndTheOutputFloor();
  testClaimTxKeyIsSharedAndBoundToTheSwapAndDestination();
  testRefundOnlyForTheFundersRefundKey();
  testSignerRefusesTorsionNoncesAndSigningBeforeReveal();
  std::printf("Passed: %d / %d\n", checksRun - checksFailed, checksRun);
  return checksFailed == 0 ? 0 : 1;
}
