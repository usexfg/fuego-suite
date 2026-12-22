#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "crypto/SwapNote.h"
#include "crypto/SwapNoteRing.h"
#include "crypto/crypto.h"
#include "crypto/hash.h"

extern "C" {
#include "crypto/crypto-ops.h"
}

using namespace Crypto;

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

bool same(const Hash& a, const Hash& b) { return std::memcmp(&a, &b, sizeof(Hash)) == 0; }

constexpr size_t RING_SIZE = 9;

SecretKey addSecrets(const SecretKey& first, const EllipticCurveScalar& second) {
  SecretKey sum;
  sc_add(reinterpret_cast<unsigned char*>(&sum), reinterpret_cast<const unsigned char*>(&first),
         reinterpret_cast<const unsigned char*>(&second));
  return sum;
}

struct Parties {
  SecretKey partyA;
  SecretKey partyB;
  SecretKey adaptor;
  PublicKey partyAPublic;
  PublicKey partyBPublic;
  PublicKey refundPublic;
  PublicKey adaptorPoint;
  Hash binding;
};

Parties makeParties() {
  Parties p;
  generate_keys(p.partyAPublic, p.partyA);
  generate_keys(p.partyBPublic, p.partyB);
  SecretKey refundSecret;
  generate_keys(p.refundPublic, refundSecret);
  generate_keys(p.adaptorPoint, p.adaptor);
  std::vector<uint8_t> entropy(32);
  generate_random_bytes(32, entropy.data());
  p.binding = cn_fast_hash(entropy.data(), entropy.size());
  return p;
}

struct NoteSession {
  SwapNoteTerms terms;
  PublicKey noteKey;
  SecretKey aliceSecret;
  PublicKey alicePublic;
  KeyImage aliceImage;
  KeyImage bobImage;
  KeyImage image;
  DLEQProof aliceProof;
  DLEQProof bobProof;
  PublicKey hashedAdaptor;
  DLEQProof adaptorProof;
  std::vector<PublicKey> ring;
  size_t realIndex = 0;
  Hash prefix;
};

NoteSession makeSession(const Parties& p, uint32_t index, uint64_t amount) {
  NoteSession s;
  s.terms.partyAKey = p.partyAPublic;
  s.terms.partyBKey = p.partyBPublic;
  s.terms.refundKey = p.refundPublic;
  s.terms.refundHeight = 5000;
  s.terms.binding = p.binding;
  s.terms.noteIndex = index;
  s.terms.amount = amount;
  EllipticCurveScalar tweak;
  swapNoteTweak(s.terms, tweak);
  s.aliceSecret = addSecrets(p.partyA, tweak);
  swapNotePartyAPublic(s.terms, s.alicePublic);
  swapNoteKey(s.terms, s.noteKey);
  generateSwapNotePartialKeyImage(s.aliceSecret, s.alicePublic, s.noteKey,
                                  swapNoteKeyImageContext(p.binding, index, SwapNoteRole::PartyA), s.aliceImage,
                                  s.aliceProof);
  generateSwapNotePartialKeyImage(p.partyB, p.partyBPublic, s.noteKey,
                                  swapNoteKeyImageContext(p.binding, index, SwapNoteRole::PartyB), s.bobImage,
                                  s.bobProof);
  EllipticCurvePoint sum;
  addPoints(*reinterpret_cast<const EllipticCurvePoint*>(&s.aliceImage),
            *reinterpret_cast<const EllipticCurvePoint*>(&s.bobImage), sum);
  std::memcpy(&s.image, &sum, sizeof(s.image));
  generateSwapNoteAdaptor(p.adaptor, p.adaptorPoint, s.noteKey, swapNoteAdaptorContext(p.binding, index),
                          s.hashedAdaptor, s.adaptorProof);
  s.realIndex = index % RING_SIZE;
  for (size_t i = 0; i < RING_SIZE; ++i) {
    if (i == s.realIndex) {
      s.ring.push_back(s.noteKey);
    } else {
      PublicKey key;
      SecretKey secret;
      generate_keys(key, secret);
      s.ring.push_back(key);
    }
  }
  std::vector<uint8_t> entropy(32);
  generate_random_bytes(32, entropy.data());
  s.prefix = cn_fast_hash(entropy.data(), entropy.size());
  return s;
}

struct SignedNote {
  std::vector<Signature> presigned;
  std::vector<Signature> complete;
  SwapNoteRingChallenge challenge;
  EllipticCurveScalar bobResponse;
  EllipticCurveScalar aliceResponse;
  SwapNoteNonce aliceNonce;
  SwapNoteNonce bobNonce;
  bool partialOk = false;
};

bool ringVerifies(const NoteSession& s, const std::vector<Signature>& signature) {
  std::vector<const PublicKey*> keys;
  for (const PublicKey& key : s.ring) keys.push_back(&key);
  return check_ring_signature(s.prefix, s.image, keys.data(), keys.size(), signature.data());
}

SignedNote signNote(const Parties& p, const NoteSession& s) {
  SignedNote out;
  generateSwapNoteNonce(s.noteKey, out.aliceNonce);
  generateSwapNoteNonce(s.noteKey, out.bobNonce);

  EllipticCurvePoint sharedAlice;
  EllipticCurvePoint sharedBob;
  swapNoteSharedPoint(p.partyA, p.partyBPublic, sharedAlice);
  swapNoteSharedPoint(p.partyB, p.partyAPublic, sharedBob);

  SwapNoteRingTerms terms;
  terms.prefixHash = s.prefix;
  terms.ringKeys = s.ring;
  terms.realIndex = s.realIndex;
  terms.keyImage = s.image;

  EllipticCurvePoint nonceSum;
  EllipticCurvePoint hashedSum;
  addPoints(*reinterpret_cast<const EllipticCurvePoint*>(&out.aliceNonce.point),
            *reinterpret_cast<const EllipticCurvePoint*>(&out.bobNonce.point), nonceSum);
  addPoints(nonceSum, *reinterpret_cast<const EllipticCurvePoint*>(&p.adaptorPoint), nonceSum);
  addPoints(*reinterpret_cast<const EllipticCurvePoint*>(&out.aliceNonce.hashedPoint),
            *reinterpret_cast<const EllipticCurvePoint*>(&out.bobNonce.hashedPoint), hashedSum);
  addPoints(hashedSum, *reinterpret_cast<const EllipticCurvePoint*>(&s.hashedAdaptor), hashedSum);
  PublicKey aggregate;
  PublicKey aggregateHashed;
  std::memcpy(&aggregate, &nonceSum, 32);
  std::memcpy(&aggregateHashed, &hashedSum, 32);
  terms.decoySeed = swapNoteDecoySeed(sharedAlice, p.binding, s.terms.noteIndex, s.prefix, s.ring, aggregate, aggregateHashed);
  swapNoteRingChallenge(terms, aggregate, aggregateHashed, out.challenge);

  swapNotePartialResponse(out.bobNonce.secret, out.challenge.realChallenge, p.partyB, out.bobResponse);
  swapNotePartialResponse(out.aliceNonce.secret, out.challenge.realChallenge, s.aliceSecret, out.aliceResponse);
  out.partialOk = checkSwapNotePartialResponse(p.partyBPublic, s.bobImage, s.noteKey, out.bobNonce,
                                               out.challenge.realChallenge, out.bobResponse);
  completeSwapNoteRingSignature(out.challenge, s.realIndex, out.aliceResponse, out.bobResponse, nullptr, out.presigned);
  completeSwapNoteRingSignature(out.challenge, s.realIndex, out.aliceResponse, out.bobResponse, &p.adaptor,
                                out.complete);
  return out;
}

void testRoundTripForNotes(size_t noteCount) {
  const Parties p = makeParties();
  for (uint32_t i = 0; i < noteCount; ++i) {
    const NoteSession s = makeSession(p, i, 1000000ULL << i);
    const SignedNote signedNote = signNote(p, s);
    CHECK(signedNote.partialOk);
    CHECK(ringVerifies(s, signedNote.complete));
    CHECK(!ringVerifies(s, signedNote.presigned));
    CHECK(checkSwapNoteAdaptor(p.adaptorPoint, s.noteKey, s.hashedAdaptor, swapNoteAdaptorContext(p.binding, i),
                               s.adaptorProof));
  }
}

void testAdaptorProofIsBoundToItsNote() {
  const Parties p = makeParties();
  const NoteSession first = makeSession(p, 0, 1000000);
  const NoteSession second = makeSession(p, 1, 3000000);
  CHECK(!checkSwapNoteAdaptor(p.adaptorPoint, first.noteKey, second.hashedAdaptor,
                              swapNoteAdaptorContext(p.binding, 0), second.adaptorProof));
  CHECK(!checkSwapNoteAdaptor(p.adaptorPoint, first.noteKey, first.hashedAdaptor,
                              swapNoteAdaptorContext(p.binding, 1), first.adaptorProof));
  PublicKey otherPoint;
  SecretKey otherSecret;
  generate_keys(otherPoint, otherSecret);
  CHECK(!checkSwapNoteAdaptor(otherPoint, first.noteKey, first.hashedAdaptor, swapNoteAdaptorContext(p.binding, 0),
                              first.adaptorProof));
}

void testForgedPartialResponseIsRejected() {
  const Parties p = makeParties();
  const NoteSession s = makeSession(p, 0, 1000000);
  SignedNote signedNote = signNote(p, s);
  CHECK(signedNote.partialOk);
  EllipticCurveScalar forged = signedNote.bobResponse;
  forged.data[0] ^= 1;
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, s.bobImage, s.noteKey, signedNote.bobNonce,
                                      signedNote.challenge.realChallenge, forged));
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, s.aliceImage, s.noteKey, signedNote.bobNonce,
                                      signedNote.challenge.realChallenge, signedNote.bobResponse));
  EllipticCurveScalar otherChallenge = signedNote.challenge.realChallenge;
  otherChallenge.data[1] ^= 1;
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, s.bobImage, s.noteKey, signedNote.bobNonce, otherChallenge,
                                      signedNote.bobResponse));
  SwapNoteNonce splitNonce = signedNote.bobNonce;
  SwapNoteNonce unrelated;
  CHECK(generateSwapNoteNonce(s.noteKey, unrelated));
  splitNonce.point = unrelated.point;
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, s.bobImage, s.noteKey, splitNonce,
                                      signedNote.challenge.realChallenge, signedNote.bobResponse));
  SwapNoteNonce splitHashed = signedNote.bobNonce;
  splitHashed.hashedPoint = unrelated.hashedPoint;
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, s.bobImage, s.noteKey, splitHashed,
                                      signedNote.challenge.realChallenge, signedNote.bobResponse));
  const NoteSession other = makeSession(p, 1, 3000000);
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, other.bobImage, other.noteKey, signedNote.bobNonce,
                                      signedNote.challenge.realChallenge, signedNote.bobResponse));
}

void testPartialUsesTheNoteHashedBaseNotTheJointKey() {
  const Parties p = makeParties();
  const NoteSession s = makeSession(p, 0, 1000000);
  SignedNote signedNote = signNote(p, s);
  PublicKey jointKey;
  addPoints(*reinterpret_cast<const EllipticCurvePoint*>(&p.partyAPublic),
            *reinterpret_cast<const EllipticCurvePoint*>(&p.partyBPublic),
            *reinterpret_cast<EllipticCurvePoint*>(&jointKey));
  CHECK(!checkSwapNotePartialResponse(p.partyBPublic, s.bobImage, jointKey, signedNote.bobNonce,
                                      signedNote.challenge.realChallenge, signedNote.bobResponse));
}

void testDecoysAreSecretToTheTwoParties() {
  const Parties p = makeParties();
  EllipticCurvePoint sharedAlice;
  EllipticCurvePoint sharedBob;
  CHECK(swapNoteSharedPoint(p.partyA, p.partyBPublic, sharedAlice));
  CHECK(swapNoteSharedPoint(p.partyB, p.partyAPublic, sharedBob));
  CHECK(std::memcmp(&sharedAlice, &sharedBob, sizeof(sharedAlice)) == 0);

  PublicKey strangerPublic;
  SecretKey stranger;
  generate_keys(strangerPublic, stranger);
  EllipticCurvePoint sharedStranger;
  CHECK(swapNoteSharedPoint(stranger, p.partyBPublic, sharedStranger));
  Hash claimPrefix{};
  claimPrefix.data[0] = 3;
  Hash otherClaimPrefix{};
  otherClaimPrefix.data[0] = 4;
  SecretKey scratch;
  PublicKey nonceA;
  PublicKey nonceB;
  generate_keys(nonceA, scratch);
  generate_keys(nonceB, scratch);
  std::vector<PublicKey> ringKeys = {nonceA, nonceB, p.adaptorPoint};
  std::vector<PublicKey> otherKeys = ringKeys;
  otherKeys[1] = p.partyBPublic;
  const Hash partySeed = swapNoteDecoySeed(sharedAlice, p.binding, 0, claimPrefix, ringKeys, nonceA, nonceB);
  CHECK(same(partySeed, swapNoteDecoySeed(sharedBob, p.binding, 0, claimPrefix, ringKeys, nonceA, nonceB)));
  CHECK(!same(partySeed, swapNoteDecoySeed(sharedStranger, p.binding, 0, claimPrefix, ringKeys, nonceA, nonceB)));
  CHECK(!same(partySeed, swapNoteDecoySeed(sharedAlice, p.binding, 1, claimPrefix, ringKeys, nonceA, nonceB)));
  CHECK(!same(partySeed, swapNoteDecoySeed(sharedAlice, p.binding, 0, otherClaimPrefix, ringKeys, nonceA, nonceB)));
  CHECK(!same(partySeed, swapNoteDecoySeed(sharedAlice, p.binding, 0, claimPrefix, otherKeys, nonceA, nonceB)));
  CHECK(!same(partySeed, swapNoteDecoySeed(sharedAlice, p.binding, 0, claimPrefix, ringKeys, nonceB, nonceB)));
  CHECK(!same(partySeed, swapNoteDecoySeed(sharedAlice, p.binding, 0, claimPrefix, ringKeys, nonceA, nonceA)));

  PublicKey orderTwo;
  const unsigned char ORDER_TWO[32] = {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
  std::memcpy(&orderTwo, ORDER_TWO, sizeof(orderTwo));
  EllipticCurvePoint refused;
  CHECK(!swapNoteSharedPoint(p.partyA, orderTwo, refused));

  const NoteSession s = makeSession(p, 0, 1000000);
  SwapNoteRingTerms real;
  real.prefixHash = s.prefix;
  real.ringKeys = s.ring;
  real.realIndex = s.realIndex;
  real.keyImage = s.image;
  real.decoySeed = partySeed;
  SwapNoteRingTerms observer = real;
  observer.decoySeed = cn_fast_hash(&s.prefix, sizeof(s.prefix));
  SwapNoteRingChallenge actual;
  SwapNoteRingChallenge guessed;
  PublicKey point = s.noteKey;
  CHECK(swapNoteRingChallenge(real, point, point, actual));
  CHECK(swapNoteRingChallenge(observer, point, point, guessed));
  size_t reproduced = 0;
  for (size_t i = 0; i < RING_SIZE; ++i) {
    if (i != s.realIndex && std::memcmp(&actual.decoys[i], &guessed.decoys[i], sizeof(Signature)) == 0) ++reproduced;
  }
  CHECK(reproduced == 0);
}

void testNonceCommitmentBindsNoteAndNonce() {
  const Parties p = makeParties();
  const NoteSession s = makeSession(p, 0, 1000000);
  SwapNoteNonce first;
  SwapNoteNonce second;
  CHECK(generateSwapNoteNonce(s.noteKey, first));
  CHECK(generateSwapNoteNonce(s.noteKey, second));
  const Hash commitment = swapNoteNonceCommitment(p.binding, 0, first.point, first.hashedPoint);
  CHECK(same(commitment, swapNoteNonceCommitment(p.binding, 0, first.point, first.hashedPoint)));
  CHECK(!same(commitment, swapNoteNonceCommitment(p.binding, 0, second.point, second.hashedPoint)));
  CHECK(!same(commitment, swapNoteNonceCommitment(p.binding, 1, first.point, first.hashedPoint)));
  CHECK(!same(commitment, swapNoteNonceCommitment(p.binding, 0, first.point, second.hashedPoint)));
  Hash otherBinding = p.binding;
  otherBinding.data[0] ^= 1;
  CHECK(!same(commitment, swapNoteNonceCommitment(otherBinding, 0, first.point, first.hashedPoint)));
  std::set<std::string> secrets;
  for (int i = 0; i < 16; ++i) {
    SwapNoteNonce nonce;
    CHECK(generateSwapNoteNonce(s.noteKey, nonce));
    CHECK(secrets.insert(std::string(reinterpret_cast<const char*>(&nonce.secret), 32)).second);
  }
  wipeSwapNoteNonce(first);
  SecretKey zero{};
  CHECK(std::memcmp(&first.secret, &zero, sizeof(zero)) == 0);
}

void testWrongAdaptorSecretYieldsAnInvalidSignature() {
  const Parties p = makeParties();
  const NoteSession s = makeSession(p, 0, 1000000);
  const SignedNote signedNote = signNote(p, s);
  SecretKey wrong;
  PublicKey wrongPublic;
  generate_keys(wrongPublic, wrong);
  std::vector<Signature> forged;
  completeSwapNoteRingSignature(signedNote.challenge, s.realIndex, signedNote.aliceResponse, signedNote.bobResponse,
                                &wrong, forged);
  CHECK(!ringVerifies(s, forged));
  CHECK(ringVerifies(s, signedNote.complete));
}

void testSignatureForAnotherPrefixFails() {
  const Parties p = makeParties();
  NoteSession s = makeSession(p, 0, 1000000);
  const SignedNote signedNote = signNote(p, s);
  CHECK(ringVerifies(s, signedNote.complete));
  s.prefix.data[5] ^= 1;
  CHECK(!ringVerifies(s, signedNote.complete));
}

}  // namespace

int main() {
  testRoundTripForNotes(1);
  testRoundTripForNotes(2);
  testRoundTripForNotes(7);
  testAdaptorProofIsBoundToItsNote();
  testForgedPartialResponseIsRejected();
  testPartialUsesTheNoteHashedBaseNotTheJointKey();
  testDecoysAreSecretToTheTwoParties();
  testNonceCommitmentBindsNoteAndNonce();
  testWrongAdaptorSecretYieldsAnInvalidSignature();
  testSignatureForAnotherPrefixFails();
  std::printf("Passed: %d / %d\n", checksRun - checksFailed, checksRun);
  return checksFailed == 0 ? 0 : 1;
}
