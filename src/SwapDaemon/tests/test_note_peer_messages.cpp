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

#include "SwapDaemon/SwapPeerProtocol.h"
#include "crypto/crypto.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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

static Crypto::PublicKey randomKey() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  return pub;
}

static Crypto::Hash randomHash() { return Crypto::rand<Crypto::Hash>(); }

static PeerMessage noteMessage(PeerMessageType type, size_t count) {
  PeerMessage msg;
  msg.type = type;
  msg.swapId = "note-swap";
  for (size_t i = 0; i < count; ++i) {
    switch (type) {
      case PeerMessageType::NOTE_TERMS:
        msg.noteTerms.refundKey = randomKey();
        msg.noteTerms.refundHeight = 123456;
        msg.noteTerms.amounts.push_back(1000 + i);
        msg.noteTerms.noteKeys.push_back(randomKey());
        break;
      case PeerMessageType::NOTE_KEY_IMAGES: {
        Crypto::KeyImage image;
        Crypto::DLEQProof proof;
        std::memset(&image, static_cast<int>(i + 1), sizeof(image));
        std::memset(&proof, static_cast<int>(i + 9), sizeof(proof));
        msg.noteKeyImages.images.push_back(image);
        msg.noteKeyImages.proofs.push_back(proof);
        msg.noteKeyImages.adaptorHashed.push_back(randomKey());
        msg.noteKeyImages.adaptorProofs.push_back(proof);
        break;
      }
      case PeerMessageType::NOTE_RINGS: {
        std::vector<uint32_t> indices;
        std::vector<Crypto::PublicKey> keys;
        for (uint32_t m = 0; m < 3 + i; ++m) {
          indices.push_back(10 * m + 1);
          keys.push_back(randomKey());
        }
        msg.noteRings.globalIndices.push_back(indices);
        msg.noteRings.ringKeys.push_back(keys);
        msg.noteRings.realIndices.push_back(static_cast<uint32_t>(i % 3));
        msg.noteRings.payoutAddress = "fire1payoutaddress";
        break;
      }
      case PeerMessageType::NOTE_NONCE_COMMIT:
        msg.noteNonceCommit.commitments.push_back(randomHash());
        break;
      case PeerMessageType::NOTE_NONCE_REVEAL:
        msg.noteNonceReveal.points.push_back(randomKey());
        msg.noteNonceReveal.hashedPoints.push_back(randomKey());
        {
          Crypto::DLEQProof proof;
          std::memset(&proof, static_cast<int>(i + 5), sizeof(proof));
          msg.noteNonceReveal.proofs.push_back(proof);
        }
        break;
      case PeerMessageType::NOTE_PRESIG: {
        Crypto::EllipticCurveScalar response;
        std::memset(&response, static_cast<int>(i + 3), sizeof(response));
        msg.notePresig.responses.push_back(response);
        break;
      }
      default:
        break;
    }
  }
  return msg;
}

static const PeerMessageType kNoteTypes[] = {
    PeerMessageType::NOTE_TERMS,        PeerMessageType::NOTE_KEY_IMAGES,  PeerMessageType::NOTE_RINGS,
    PeerMessageType::NOTE_NONCE_COMMIT, PeerMessageType::NOTE_NONCE_REVEAL, PeerMessageType::NOTE_PRESIG};

static void testRoundTripAndSignature() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  for (PeerMessageType type : kNoteTypes) {
    for (size_t count : {size_t(1), size_t(2), size_t(7), size_t(32)}) {
      PeerMessage msg = noteMessage(type, count);
      signPeerMessage(msg, pub, sec);
      PeerMessage received;
      const std::string wire = serializePeerMessage(msg);
      check(deserializePeerMessage(wire, received), "note message parses");
      check(received.type == type && received.swapId == msg.swapId, "note message keeps type and id");
      check(verifyPeerMessage(received, pub), "note message signature verifies after the round trip");
      const Crypto::Hash receivedDigest = peerMessageDigest(received);
      const Crypto::Hash sentDigest = peerMessageDigest(msg);
      check(std::memcmp(&receivedDigest, &sentDigest, sizeof(Crypto::Hash)) == 0, "digest is identical after the round trip");
      check(serializePeerMessage(received) == wire, "reserialising reproduces the wire form");
    }
  }
}

static void testTamperingBreaksTheSignature() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);

  PeerMessage terms = noteMessage(PeerMessageType::NOTE_TERMS, 3);
  signPeerMessage(terms, pub, sec);
  PeerMessage changed = terms;
  changed.noteTerms.amounts[1] += 1000;
  check(!verifyPeerMessage(changed, pub), "changed amount breaks the signature");
  changed = terms;
  changed.noteTerms.refundHeight += 1;
  check(!verifyPeerMessage(changed, pub), "changed refund height breaks the signature");
  changed = terms;
  changed.noteTerms.noteKeys[2] = randomKey();
  check(!verifyPeerMessage(changed, pub), "changed note key breaks the signature");
  changed = terms;
  changed.noteTerms.refundKey = randomKey();
  check(!verifyPeerMessage(changed, pub), "changed refund key breaks the signature");

  PeerMessage rings = noteMessage(PeerMessageType::NOTE_RINGS, 2);
  signPeerMessage(rings, pub, sec);
  changed = rings;
  changed.noteRings.realIndices[0] = (changed.noteRings.realIndices[0] + 1) % 3;
  check(!verifyPeerMessage(changed, pub), "changed real ring position breaks the signature");
  changed = rings;
  changed.noteRings.globalIndices[1][0] += 1;
  check(!verifyPeerMessage(changed, pub), "changed ring index breaks the signature");
  changed = rings;
  changed.noteRings.ringKeys[0][1] = randomKey();
  check(!verifyPeerMessage(changed, pub), "changed ring key breaks the signature");

  PeerMessage images = noteMessage(PeerMessageType::NOTE_KEY_IMAGES, 2);
  signPeerMessage(images, pub, sec);
  changed = images;
  changed.noteKeyImages.adaptorHashed[0] = randomKey();
  check(!verifyPeerMessage(changed, pub), "changed hashed adaptor breaks the signature");
  changed = images;
  changed.noteKeyImages.adaptorProofs[1].challenge.data[0] ^= 1;
  check(!verifyPeerMessage(changed, pub), "changed adaptor proof breaks the signature");
  changed = rings;
  changed.noteRings.payoutAddress[0] ^= 1;
  check(!verifyPeerMessage(changed, pub), "changed payout address breaks the signature");

  PeerMessage commits = noteMessage(PeerMessageType::NOTE_NONCE_COMMIT, 2);
  signPeerMessage(commits, pub, sec);
  PeerMessage reordered = commits;
  std::swap(reordered.noteNonceCommit.commitments[0], reordered.noteNonceCommit.commitments[1]);
  check(!verifyPeerMessage(reordered, pub), "reordered commitments break the signature");

  PeerMessage reveal = noteMessage(PeerMessageType::NOTE_NONCE_REVEAL, 2);
  signPeerMessage(reveal, pub, sec);
  changed = reveal;
  changed.noteNonceReveal.hashedPoints[1] = randomKey();
  check(!verifyPeerMessage(changed, pub), "changed hashed nonce breaks the signature");

  changed = reveal;
  changed.noteNonceReveal.proofs[0].response.data[0] ^= 1;
  check(!verifyPeerMessage(changed, pub), "changed nonce proof breaks the signature");

  PeerMessage presig = noteMessage(PeerMessageType::NOTE_PRESIG, 2);
  signPeerMessage(presig, pub, sec);
  changed = presig;
  changed.notePresig.responses.pop_back();
  check(!verifyPeerMessage(changed, pub), "dropped response breaks the signature");
}

static void testMalformedMessagesAreRefused() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  PeerMessage received;

  for (PeerMessageType type : kNoteTypes) {
    PeerMessage tooMany = noteMessage(type, 33);
    signPeerMessage(tooMany, pub, sec);
    check(!deserializePeerMessage(serializePeerMessage(tooMany), received), "33 entries are refused");
    PeerMessage none = noteMessage(type, 0);
    signPeerMessage(none, pub, sec);
    check(!deserializePeerMessage(serializePeerMessage(none), received), "no entries are refused");
  }

  PeerMessage terms = noteMessage(PeerMessageType::NOTE_TERMS, 2);
  terms.noteTerms.noteKeys.pop_back();
  signPeerMessage(terms, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(terms), received), "terms with fewer keys than amounts are refused");

  PeerMessage images = noteMessage(PeerMessageType::NOTE_KEY_IMAGES, 2);
  images.noteKeyImages.proofs.pop_back();
  signPeerMessage(images, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(images), received), "images without a proof each are refused");

  PeerMessage unproven = noteMessage(PeerMessageType::NOTE_NONCE_REVEAL, 2);
  unproven.noteNonceReveal.proofs.pop_back();
  signPeerMessage(unproven, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(unproven), received), "a reveal without a proof for every nonce is refused");

  PeerMessage halfAdaptors = noteMessage(PeerMessageType::NOTE_KEY_IMAGES, 2);
  halfAdaptors.noteKeyImages.adaptorProofs.pop_back();
  signPeerMessage(halfAdaptors, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(halfAdaptors), received), "adaptor points without a proof each are refused");

  PeerMessage plainImages = noteMessage(PeerMessageType::NOTE_KEY_IMAGES, 2);
  plainImages.noteKeyImages.adaptorHashed.clear();
  plainImages.noteKeyImages.adaptorProofs.clear();
  signPeerMessage(plainImages, pub, sec);
  check(deserializePeerMessage(serializePeerMessage(plainImages), received), "images without adaptors are accepted");

  PeerMessage longAddress = noteMessage(PeerMessageType::NOTE_RINGS, 1);
  longAddress.noteRings.payoutAddress = std::string(MAX_NOTE_PAYOUT_ADDRESS + 1, 'a');
  signPeerMessage(longAddress, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(longAddress), received), "an oversized payout address is refused");

  PeerMessage reveal = noteMessage(PeerMessageType::NOTE_NONCE_REVEAL, 2);
  reveal.noteNonceReveal.hashedPoints.pop_back();
  signPeerMessage(reveal, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(reveal), received), "reveal with unpaired points is refused");

  PeerMessage rings = noteMessage(PeerMessageType::NOTE_RINGS, 1);
  rings.noteRings.realIndices[0] = 99;
  signPeerMessage(rings, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(rings), received), "ring with a real position outside it is refused");

  PeerMessage ragged = noteMessage(PeerMessageType::NOTE_RINGS, 1);
  ragged.noteRings.globalIndices[0].pop_back();
  signPeerMessage(ragged, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(ragged), received), "ring with fewer indices than keys is refused");

  PeerMessage hugeRing = noteMessage(PeerMessageType::NOTE_RINGS, 1);
  for (uint32_t m = 0; m < MAX_NOTE_RING_MEMBERS; ++m) {
    hugeRing.noteRings.globalIndices[0].push_back(1000 + m);
    hugeRing.noteRings.ringKeys[0].push_back(randomKey());
  }
  signPeerMessage(hugeRing, pub, sec);
  check(!deserializePeerMessage(serializePeerMessage(hugeRing), received), "ring above the member cap is refused");

  PeerMessage amounts = noteMessage(PeerMessageType::NOTE_TERMS, 2);
  signPeerMessage(amounts, pub, sec);
  std::string wire = serializePeerMessage(amounts);
  const size_t at = wire.find("\"amounts\":\"") + 11;
  std::string signedAmount = wire;
  signedAmount.insert(at, "-");
  check(!deserializePeerMessage(signedAmount, received), "negative amount is refused");
  std::string paddedAmount = wire;
  paddedAmount.insert(at, "0");
  check(!deserializePeerMessage(paddedAmount, received), "zero-padded amount is refused");
  std::string overflowAmount = wire;
  overflowAmount.replace(at, 4, "99999999999999999999999");
  check(!deserializePeerMessage(overflowAmount, received), "amount above 64 bits is refused");

  PeerMessage height = noteMessage(PeerMessageType::NOTE_TERMS, 1);
  signPeerMessage(height, pub, sec);
  wire = serializePeerMessage(height);
  std::string negativeHeight = wire;
  negativeHeight.replace(negativeHeight.find("\"refundHeight\":123456"), 21, "\"refundHeight\":-1");
  check(!deserializePeerMessage(negativeHeight, received), "negative refund height is refused");
}

static void testKeyExchangeCarriesProtocolFive() {
  check(SWAP_PEER_PROTOCOL_VERSION == 5, "peer protocol is version 5");
  PeerMessage a;
  a.type = PeerMessageType::KEY_EXCHANGE;
  a.swapId = "swap";
  a.keyExchange.swapPubKey = randomKey();
  a.keyExchange.amountProtocolVersion = 2;
  a.keyExchange.xfgAmount = 1000;
  a.keyExchange.ctrAmount = 101;
  a.keyExchange.ctrQuoted = 100;
  PeerMessage received;
  std::string wire = serializePeerMessage(a);
  check(deserializePeerMessage(wire, received) && received.keyExchange.ctrAmount == 101 &&
            received.keyExchange.ctrQuoted == 100,
        "the lock and the agreed price travel");
  Crypto::PublicKey publicKey;
  Crypto::SecretKey secretKey;
  Crypto::generate_keys(publicKey, secretKey);
  PeerMessage signedMessage = a;
  signPeerMessage(signedMessage, publicKey, secretKey);
  check(deserializePeerMessage(serializePeerMessage(signedMessage), received) && verifyPeerMessage(received, publicKey),
        "the signed message verifies");
  received.keyExchange.ctrQuoted = 99;
  check(!verifyPeerMessage(received, publicKey), "a changed price breaks the signature");
  check(wire.find("\"swapPeerProtocol\":5") != std::string::npos, "key exchange advertises protocol 5");
  for (const char* older : {"\"swapPeerProtocol\":2", "\"swapPeerProtocol\":3", "\"swapPeerProtocol\":4"}) {
    std::string outdated = wire;
    outdated.replace(outdated.find("\"swapPeerProtocol\":5"), 20, older);
    check(!deserializePeerMessage(outdated, received), "a key exchange of an older protocol is refused");
  }
}

static uint32_t& sessionNumberOf(PeerMessage& message) {
  if (message.type == PeerMessageType::NOTE_NONCE_COMMIT) return message.noteNonceCommit.sessionNumber;
  if (message.type == PeerMessageType::NOTE_NONCE_REVEAL) return message.noteNonceReveal.sessionNumber;
  return message.notePresig.sessionNumber;
}

static void testSessionNumberIsSignedAndBounded() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  for (PeerMessageType type :
       {PeerMessageType::NOTE_NONCE_COMMIT, PeerMessageType::NOTE_NONCE_REVEAL, PeerMessageType::NOTE_PRESIG}) {
    PeerMessage message = noteMessage(type, 2);
    sessionNumberOf(message) = 7;
    signPeerMessage(message, pub, sec);
    PeerMessage received;
    check(deserializePeerMessage(serializePeerMessage(message), received) && sessionNumberOf(received) == 7 &&
              verifyPeerMessage(received, pub),
          "the session number travels under the signature");
    sessionNumberOf(received) = 8;
    check(!verifyPeerMessage(received, pub), "a changed session number breaks the signature");
    const std::string wire = serializePeerMessage(message);
    for (const char* refused : {"\"sessionNumber\":0", "\"sessionNumber\":-1", "\"sessionNumber\":1000001", "\"another\":7"}) {
      std::string changed = wire;
      changed.replace(changed.find("\"sessionNumber\":7"), 17, refused);
      check(!deserializePeerMessage(changed, received), "a missing or out of range session number is refused");
    }
  }
}

int main() {
  testSessionNumberIsSignedAndBounded();
  testRoundTripAndSignature();
  testTamperingBreaksTheSignature();
  testMalformedMessagesAreRefused();
  testKeyExchangeCarriesProtocolFive();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
