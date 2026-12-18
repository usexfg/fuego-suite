#include <cstdio>
#include <cstring>
#include <functional>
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

void testFeeQuoteRoundsInTheProtocolsFavour() {
  SwapFeeQuote quote;
  CHECK(quoteSwapFees(1000500, 7, 100, 10000, quote));
  CHECK(quote.feeEach == 10005);
  CHECK(quote.prepaidByFunder == 20010);
  CHECK(quote.counterRepayment == 1);
  CHECK(quote.counterToLock == 8);

  CHECK(quoteSwapFees(100 * COIN, 5000000, 100, 10000, quote));
  CHECK(quote.feeEach == COIN);
  CHECK(quote.counterRepayment == 50000);
  CHECK(quote.counterToLock == 5050000);

  CHECK(quoteSwapFees(1000001, 100, 100, 10000, quote));
  CHECK(quote.feeEach == 10001);

  CHECK(!quoteSwapFees(0, 100, 100, 10000, quote));
  CHECK(!quoteSwapFees(1000, 0, 100, 10000, quote));
  CHECK(!quoteSwapFees(1000, 100, 0, 10000, quote));
  CHECK(!quoteSwapFees(1000, 100, 100, 0, quote));
  CHECK(!quoteSwapFees(1000000, UINT64_MAX, 100, 10000, quote));
  CHECK(quoteSwapFees(UINT64_MAX / 2, 1000, 100, 10000, quote));
  CHECK(!quoteSwapFees(UINT64_MAX, 1000, 10000, 10000, quote));
}

void testFeeBindingSeparatesRolesSwapsAndNonces() {
  Crypto::Hash swap{};
  Crypto::Hash nonce{};
  swap.data[0] = 1;
  const Crypto::Hash base = swapFeeBinding(swap, 0, nonce);
  Crypto::Hash otherSwap = swap;
  otherSwap.data[0] = 2;
  Crypto::Hash otherNonce = nonce;
  otherNonce.data[31] = 1;
  CHECK(same(base, swapFeeBinding(swap, 0, nonce)));
  CHECK(!same(base, swapFeeBinding(swap, 1, nonce)));
  CHECK(!same(base, swapFeeBinding(otherSwap, 0, nonce)));
  CHECK(!same(base, swapFeeBinding(swap, 0, otherNonce)));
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
    std::function<void(OfferFixture&)> corrupt;
  };
  const std::vector<Case> cases = {
      {"refund height one block too early", [](OfferFixture& f) { f.offer.keys.refundHeight = f.agreement.earliestRefundHeight - 1; }},
      {"refund height in the past", [](OfferFixture& f) { f.agreement.currentHeight = f.offer.keys.refundHeight; }},
      {"binding of another swap", [](OfferFixture& f) { f.offer.keys.binding.data[0] ^= 1; }},
      {"party A key replaced", [](OfferFixture& f) { f.offer.keys.partyAKey = f.offer.keys.refundKey; }},
      {"party B key replaced", [](OfferFixture& f) { f.offer.keys.partyBKey = f.offer.keys.refundKey; }},
      {"refund key equal to party B", [](OfferFixture& f) { f.offer.keys.refundKey = f.offer.keys.partyBKey; }},
      {"refund key equal to party A", [](OfferFixture& f) { f.offer.keys.refundKey = f.offer.keys.partyAKey; }},
      {"refund key not in the subgroup",
       [](OfferFixture& f) {
         const unsigned char ORDER_TWO[32] = {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
         std::memcpy(&f.offer.keys.refundKey, ORDER_TWO, 32);
       }},
      {"no notes", [](OfferFixture& f) { f.offer.amounts.clear(); f.offer.noteKeys.clear(); }},
      {"note keys missing", [](OfferFixture& f) { f.offer.noteKeys.pop_back(); }},
      {"amount not canonical", [](OfferFixture& f) { f.offer.amounts[0] += 1; }},
      {"amounts sum differs", [](OfferFixture& f) { f.agreement.xfgAmount += 1000; }},
      {"amounts not the agreed split", [](OfferFixture& f) { std::swap(f.offer.amounts[0], f.offer.amounts[1]); }},
      {"note key of another note", [](OfferFixture& f) { std::swap(f.offer.noteKeys[0], f.offer.noteKeys[1]); }},
      {"note key flipped", [](OfferFixture& f) { f.offer.noteKeys[1].data[2] ^= 1; }},
      {"more than thirty-two notes",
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
    if (refusal.empty()) {
      ++checksFailed;
      std::printf("FAIL: accepted [%s]\n", item.label);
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
  CHECK(!alice.revealNonce(scratch));
  CHECK(alice.prepare());
  CHECK(!alice.prepare());
  CHECK(bob.prepare());
  CHECK(!alice.revealNonce(scratch));

  Crypto::SwapNoteNonce bobNonceEarly = bob.ourPublicNonce();
  CHECK(!alice.acceptPeerNonce(bobNonceEarly.point, bobNonceEarly.hashedPoint));

  CHECK(alice.acceptPeerCommitment(bob.commitment()));
  CHECK(bob.acceptPeerCommitment(alice.commitment()));
  CHECK(alice.acceptPeerCommitment(bob.commitment()));
  Crypto::Hash other = bob.commitment();
  other.data[0] ^= 1;
  CHECK(!alice.acceptPeerCommitment(other));

  Crypto::SwapNoteNonce unrelated;
  CHECK(Crypto::generateSwapNoteNonce(noteKey, unrelated));
  CHECK(!alice.acceptPeerNonce(unrelated.point, unrelated.hashedPoint));
  CHECK(!alice.acceptPeerNonce(bobNonceEarly.point, unrelated.hashedPoint));
  CHECK(!alice.acceptPeerNonce(unrelated.point, bobNonceEarly.hashedPoint));

  Crypto::EllipticCurveScalar challenge{};
  challenge.data[0] = 5;
  Crypto::SecretKey partial;
  Crypto::PublicKey partialPublic;
  Crypto::generate_keys(partialPublic, partial);
  Crypto::EllipticCurveScalar response;
  CHECK(!alice.partialResponse(challenge, partial, response));

  CHECK(alice.revealNonce(scratch));
  CHECK(!alice.partialResponse(challenge, partial, response));
  CHECK(alice.acceptPeerNonce(bobNonceEarly.point, bobNonceEarly.hashedPoint));
  CHECK(!alice.acceptPeerNonce(bobNonceEarly.point, bobNonceEarly.hashedPoint));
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

}  // namespace

int main() {
  testNotePlanning();
  testFeeQuoteRoundsInTheProtocolsFavour();
  testFeeBindingSeparatesRolesSwapsAndNonces();
  testAliceRefusesBadNoteTerms();
  testSignerEnforcesCommitThenRevealThenSingleUse();
  std::printf("Passed: %d / %d\n", checksRun - checksFailed, checksRun);
  return checksFailed == 0 ? 0 : 1;
}
