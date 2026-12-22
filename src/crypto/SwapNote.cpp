// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "SwapNote.h"

#include <cstring>
#include <vector>

#include "crypto.h"
#include "hash.h"

extern "C" {
#include "crypto-ops.h"
}

namespace Crypto {

namespace {

const char NOTE_TWEAK_DOMAIN[] = "fuego-swap-note-v1";
const char KEY_IMAGE_DOMAIN[] = "fuego-swap-note-ki-v1";

const unsigned char GROUP_ORDER[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                       0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};

const unsigned char IDENTITY[32] = {0x01};

void appendBytes(std::vector<uint8_t>& out, const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  out.insert(out.end(), bytes, bytes + size);
}

void appendLittleEndian(std::vector<uint8_t>& out, uint64_t value, size_t width) {
  for (size_t i = 0; i < width; ++i) {
    out.push_back(static_cast<uint8_t>(value >> (8 * i)));
  }
}

bool decode(const EllipticCurvePoint& point, ge_p3& decoded) {
  return ge_frombytes_vartime(&decoded, reinterpret_cast<const unsigned char*>(&point)) == 0;
}

void encode(const ge_p3& point, EllipticCurvePoint& out) {
  ge_p3_tobytes(reinterpret_cast<unsigned char*>(&out), &point);
}

}  // namespace

bool isPrimeOrderPoint(const EllipticCurvePoint& point) {
  if (std::memcmp(&point, IDENTITY, sizeof(IDENTITY)) == 0) {
    return false;
  }
  ge_p3 decoded;
  if (!decode(point, decoded)) {
    return false;
  }
  ge_p2 multiplied;
  ge_scalarmult(&multiplied, GROUP_ORDER, &decoded);
  unsigned char encoded[32];
  ge_tobytes(encoded, &multiplied);
  return std::memcmp(encoded, IDENTITY, sizeof(IDENTITY)) == 0;
}

bool addPoints(const EllipticCurvePoint& first, const EllipticCurvePoint& second, EllipticCurvePoint& sum) {
  ge_p3 a;
  ge_p3 b;
  if (!decode(first, a) || !decode(second, b)) {
    return false;
  }
  ge_cached cachedB;
  ge_p3_to_cached(&cachedB, &b);
  ge_p1p1 added;
  ge_add(&added, &a, &cachedB);
  ge_p3 result;
  ge_p1p1_to_p3(&result, &added);
  encode(result, sum);
  return true;
}

void hashToPoint(const PublicKey& key, PublicKey& point) {
  hash_data_to_ec(reinterpret_cast<const uint8_t*>(&key), sizeof(PublicKey), point);
}

bool swapNoteTweak(const SwapNoteTerms& terms, EllipticCurveScalar& tweak) {
  PublicKey jointKey;
  if (!addPoints(terms.partyAKey, terms.partyBKey, jointKey)) {
    return false;
  }
  std::vector<uint8_t> preimage;
  appendBytes(preimage, NOTE_TWEAK_DOMAIN, sizeof(NOTE_TWEAK_DOMAIN) - 1);
  appendBytes(preimage, &jointKey, sizeof(jointKey));
  preimage.push_back(terms.refundScheme);
  appendBytes(preimage, &terms.refundKey, sizeof(terms.refundKey));
  appendLittleEndian(preimage, terms.refundHeight, 8);
  appendBytes(preimage, &terms.binding, sizeof(terms.binding));
  appendLittleEndian(preimage, terms.noteIndex, 4);
  appendLittleEndian(preimage, terms.amount, 8);
  hash_to_scalar(preimage.data(), preimage.size(), tweak);
  return true;
}

bool swapNotePartyAPublic(const SwapNoteTerms& terms, PublicKey& partyAPublic) {
  EllipticCurveScalar tweak;
  if (!swapNoteTweak(terms, tweak)) {
    return false;
  }
  ge_p3 tweakPoint;
  ge_scalarmult_base(&tweakPoint, reinterpret_cast<const unsigned char*>(&tweak));
  EllipticCurvePoint tweakEncoded;
  encode(tweakPoint, tweakEncoded);
  return addPoints(terms.partyAKey, tweakEncoded, partyAPublic);
}

bool swapNoteKey(const SwapNoteTerms& terms, PublicKey& noteKey) {
  PublicKey partyAPublic;
  if (!swapNotePartyAPublic(terms, partyAPublic)) {
    return false;
  }
  return addPoints(partyAPublic, terms.partyBKey, noteKey);
}

Hash swapNoteKeyImageContext(const Hash& binding, uint32_t noteIndex, SwapNoteRole role) {
  std::vector<uint8_t> preimage;
  appendBytes(preimage, KEY_IMAGE_DOMAIN, sizeof(KEY_IMAGE_DOMAIN) - 1);
  appendBytes(preimage, &binding, sizeof(binding));
  appendLittleEndian(preimage, noteIndex, 4);
  preimage.push_back(static_cast<uint8_t>(role));
  return cn_fast_hash(preimage.data(), preimage.size());
}

bool generateSwapNotePartialKeyImage(const SecretKey& partialSecret, const PublicKey& partialPublic,
                                     const PublicKey& noteKey, const Hash& context, KeyImage& image,
                                     DLEQProof& proof) {
  PublicKey base;
  hashToPoint(noteKey, base);
  ge_p3 basePoint;
  if (!decode(base, basePoint)) {
    return false;
  }
  ge_p2 multiplied;
  ge_scalarmult(&multiplied, reinterpret_cast<const unsigned char*>(&partialSecret), &basePoint);
  PublicKey imagePoint;
  ge_tobytes(reinterpret_cast<unsigned char*>(&imagePoint), &multiplied);
  if (!generate_dleq_proof(base, partialPublic, imagePoint, partialSecret, context, proof)) {
    return false;
  }
  std::memcpy(&image, &imagePoint, sizeof(image));
  return true;
}

bool checkSwapNotePartialKeyImage(const PublicKey& partialPublic, const PublicKey& noteKey,
                                  const KeyImage& image, const Hash& context, const DLEQProof& proof) {
  PublicKey base;
  hashToPoint(noteKey, base);
  PublicKey imagePoint;
  std::memcpy(&imagePoint, &image, sizeof(imagePoint));
  return isPrimeOrderPoint(partialPublic) && isPrimeOrderPoint(imagePoint) &&
         check_dleq_proof(base, partialPublic, imagePoint, context, proof);
}

}  // namespace Crypto
