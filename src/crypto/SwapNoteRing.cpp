// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "SwapNoteRing.h"

#include <cstring>

#include "crypto.h"
#include "hash.h"

extern "C" {
#include "crypto-ops.h"
}

namespace Crypto {

namespace {

const char DECOY_SEED_DOMAIN[] = "fuego-swap-decoy-seed-v1";
const char DECOY_SCALAR_DOMAIN[] = "fuego-swap-decoy-scalar-v1";
const char NONCE_COMMIT_DOMAIN[] = "fuego-swap-nonce-commit-v1";
const char NONCE_PROOF_DOMAIN[] = "fuego-swap-nonce-proof-v1";
const char ADAPTOR_DOMAIN[] = "fuego-swap-note-adaptor-v1";

void append(std::vector<uint8_t>& out, const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  out.insert(out.end(), bytes, bytes + size);
}

void appendLittleEndian32(std::vector<uint8_t>& out, uint32_t value) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

const unsigned char* bytesOf(const void* value) { return reinterpret_cast<const unsigned char*>(value); }

bool decode(const void* encoded, ge_p3& point) { return ge_frombytes_vartime(&point, bytesOf(encoded)) == 0; }

bool hashedPointOf(const PublicKey& key, ge_p3& point) {
  PublicKey hashed;
  hashToPoint(key, hashed);
  return decode(&hashed, point);
}

void decoyScalar(const Hash& seed, uint32_t position, uint8_t half, EllipticCurveScalar& scalar) {
  std::vector<uint8_t> preimage;
  append(preimage, DECOY_SCALAR_DOMAIN, sizeof(DECOY_SCALAR_DOMAIN) - 1);
  append(preimage, &seed, sizeof(seed));
  appendLittleEndian32(preimage, position);
  preimage.push_back(half);
  hash_to_scalar(preimage.data(), preimage.size(), scalar);
}

}  // namespace

bool swapNoteSharedPoint(const SecretKey& ours, const PublicKey& peer, EllipticCurvePoint& shared) {
  if (!isPrimeOrderPoint(peer)) {
    return false;
  }
  ge_p3 peerPoint;
  if (!decode(&peer, peerPoint)) {
    return false;
  }
  ge_p2 product;
  ge_scalarmult(&product, bytesOf(&ours), &peerPoint);
  ge_tobytes(reinterpret_cast<unsigned char*>(&shared), &product);
  return true;
}

Hash swapNoteDecoySeed(const EllipticCurvePoint& shared, const Hash& binding, uint32_t noteIndex,
                       const Hash& claimPrefixHash, const std::vector<PublicKey>& ringKeys,
                       const PublicKey& aggregateNonce, const PublicKey& aggregateHashedNonce) {
  std::vector<uint8_t> preimage;
  append(preimage, DECOY_SEED_DOMAIN, sizeof(DECOY_SEED_DOMAIN) - 1);
  append(preimage, &shared, sizeof(shared));
  append(preimage, &binding, sizeof(binding));
  appendLittleEndian32(preimage, noteIndex);
  append(preimage, &claimPrefixHash, sizeof(claimPrefixHash));
  appendLittleEndian32(preimage, static_cast<uint32_t>(ringKeys.size()));
  for (const PublicKey& key : ringKeys) append(preimage, &key, sizeof(key));
  append(preimage, &aggregateNonce, sizeof(aggregateNonce));
  append(preimage, &aggregateHashedNonce, sizeof(aggregateHashedNonce));
  return cn_fast_hash(preimage.data(), preimage.size());
}

Hash swapNoteNonceCommitment(const Hash& binding, uint32_t noteIndex, const PublicKey& noncePoint,
                             const PublicKey& nonceHashedPoint) {
  std::vector<uint8_t> preimage;
  append(preimage, NONCE_COMMIT_DOMAIN, sizeof(NONCE_COMMIT_DOMAIN) - 1);
  append(preimage, &binding, sizeof(binding));
  appendLittleEndian32(preimage, noteIndex);
  append(preimage, &noncePoint, sizeof(noncePoint));
  append(preimage, &nonceHashedPoint, sizeof(nonceHashedPoint));
  return cn_fast_hash(preimage.data(), preimage.size());
}

bool generateSwapNoteNonce(const PublicKey& noteKey, SwapNoteNonce& nonce) {
  ge_p3 base;
  if (!hashedPointOf(noteKey, base)) {
    return false;
  }
  generate_keys(nonce.point, nonce.secret);
  ge_p2 product;
  ge_scalarmult(&product, bytesOf(&nonce.secret), &base);
  ge_tobytes(reinterpret_cast<unsigned char*>(&nonce.hashedPoint), &product);
  return true;
}

void wipeSwapNoteNonce(SwapNoteNonce& nonce) {
  volatile unsigned char* secret = reinterpret_cast<volatile unsigned char*>(&nonce.secret);
  for (size_t i = 0; i < sizeof(nonce.secret); ++i) secret[i] = 0;
}

Hash swapNoteNonceProofContext(const Hash& binding, uint32_t noteIndex, SwapNoteRole role, const Hash& commitment) {
  std::vector<uint8_t> preimage;
  append(preimage, NONCE_PROOF_DOMAIN, sizeof(NONCE_PROOF_DOMAIN) - 1);
  append(preimage, &binding, sizeof(binding));
  appendLittleEndian32(preimage, noteIndex);
  preimage.push_back(static_cast<uint8_t>(role));
  append(preimage, &commitment, sizeof(commitment));
  return cn_fast_hash(preimage.data(), preimage.size());
}

bool generateSwapNoteNonceProof(const SwapNoteNonce& nonce, const PublicKey& noteKey, const Hash& context, DLEQProof& proof) {
  PublicKey base;
  hashToPoint(noteKey, base);
  return generate_dleq_proof(base, nonce.point, nonce.hashedPoint, nonce.secret, context, proof);
}

bool checkSwapNoteNonceProof(const PublicKey& point, const PublicKey& hashedPoint, const PublicKey& noteKey,
                             const Hash& context, const DLEQProof& proof) {
  PublicKey base;
  hashToPoint(noteKey, base);
  return isPrimeOrderPoint(point) && isPrimeOrderPoint(hashedPoint) &&
         check_dleq_proof(base, point, hashedPoint, context, proof);
}

Hash swapNoteAdaptorContext(const Hash& binding, uint32_t noteIndex) {
  std::vector<uint8_t> preimage;
  append(preimage, ADAPTOR_DOMAIN, sizeof(ADAPTOR_DOMAIN) - 1);
  append(preimage, &binding, sizeof(binding));
  appendLittleEndian32(preimage, noteIndex);
  return cn_fast_hash(preimage.data(), preimage.size());
}

bool generateSwapNoteAdaptor(const SecretKey& adaptorSecret, const PublicKey& adaptorPoint, const PublicKey& noteKey,
                             const Hash& context, PublicKey& hashedAdaptor, DLEQProof& proof) {
  PublicKey base;
  hashToPoint(noteKey, base);
  ge_p3 basePoint;
  if (!decode(&base, basePoint)) {
    return false;
  }
  ge_p2 product;
  ge_scalarmult(&product, bytesOf(&adaptorSecret), &basePoint);
  ge_tobytes(reinterpret_cast<unsigned char*>(&hashedAdaptor), &product);
  return generate_dleq_proof(base, adaptorPoint, hashedAdaptor, adaptorSecret, context, proof);
}

bool checkSwapNoteAdaptor(const PublicKey& adaptorPoint, const PublicKey& noteKey, const PublicKey& hashedAdaptor,
                          const Hash& context, const DLEQProof& proof) {
  PublicKey base;
  hashToPoint(noteKey, base);
  return isPrimeOrderPoint(adaptorPoint) && isPrimeOrderPoint(hashedAdaptor) &&
         check_dleq_proof(base, adaptorPoint, hashedAdaptor, context, proof);
}

bool swapNoteRingChallenge(const SwapNoteRingTerms& terms, const PublicKey& aggregateNonce,
                           const PublicKey& aggregateHashedNonce, SwapNoteRingChallenge& challenge) {
  const size_t ringSize = terms.ringKeys.size();
  if (ringSize == 0 || terms.realIndex >= ringSize) {
    return false;
  }
  ge_p3 imagePoint;
  if (!decode(&terms.keyImage, imagePoint)) {
    return false;
  }
  ge_dsmp imagePrecomputed;
  ge_dsm_precomp(imagePrecomputed, &imagePoint);

  std::vector<uint8_t> buffer(sizeof(Hash) + ringSize * 2 * sizeof(EllipticCurvePoint));
  std::memcpy(buffer.data(), &terms.prefixHash, sizeof(Hash));
  EllipticCurveScalar challengeSum;
  sc_0(reinterpret_cast<unsigned char*>(&challengeSum));
  challenge.decoys.assign(ringSize, Signature{});

  for (size_t i = 0; i < ringSize; ++i) {
    uint8_t* commitA = buffer.data() + sizeof(Hash) + i * 2 * sizeof(EllipticCurvePoint);
    uint8_t* commitB = commitA + sizeof(EllipticCurvePoint);
    if (i == terms.realIndex) {
      std::memcpy(commitA, &aggregateNonce, 32);
      std::memcpy(commitB, &aggregateHashedNonce, 32);
      continue;
    }
    EllipticCurveScalar c;
    EllipticCurveScalar r;
    decoyScalar(terms.decoySeed, static_cast<uint32_t>(i), 0, c);
    decoyScalar(terms.decoySeed, static_cast<uint32_t>(i), 1, r);
    std::memcpy(&challenge.decoys[i], &c, 32);
    std::memcpy(reinterpret_cast<uint8_t*>(&challenge.decoys[i]) + 32, &r, 32);

    ge_p3 member;
    if (!decode(&terms.ringKeys[i], member)) {
      return false;
    }
    ge_p2 product;
    ge_double_scalarmult_base_vartime(&product, bytesOf(&c), &member, bytesOf(&r));
    ge_tobytes(commitA, &product);

    ge_p3 hashedMember;
    if (!hashedPointOf(terms.ringKeys[i], hashedMember)) {
      return false;
    }
    ge_double_scalarmult_precomp_vartime(&product, bytesOf(&r), &hashedMember, bytesOf(&c), imagePrecomputed);
    ge_tobytes(commitB, &product);
    sc_add(reinterpret_cast<unsigned char*>(&challengeSum), reinterpret_cast<unsigned char*>(&challengeSum),
           bytesOf(&c));
  }

  EllipticCurveScalar total;
  hash_to_scalar(buffer.data(), buffer.size(), total);
  sc_sub(reinterpret_cast<unsigned char*>(&challenge.realChallenge), reinterpret_cast<unsigned char*>(&total),
         reinterpret_cast<unsigned char*>(&challengeSum));
  return true;
}

bool swapNotePartialResponse(const SecretKey& nonceSecret, const EllipticCurveScalar& challenge,
                             const SecretKey& partialSecret, EllipticCurveScalar& response) {
  sc_mulsub(reinterpret_cast<unsigned char*>(&response), bytesOf(&challenge), bytesOf(&partialSecret),
            bytesOf(&nonceSecret));
  return true;
}

bool checkSwapNotePartialResponse(const PublicKey& partialPublic, const KeyImage& partialImage, const PublicKey& noteKey,
                                  const SwapNoteNonce& peerNonce, const EllipticCurveScalar& challenge,
                                  const EllipticCurveScalar& response) {
  if (sc_check(bytesOf(&challenge)) != 0 || sc_check(bytesOf(&response)) != 0) {
    return false;
  }
  ge_p3 partial;
  ge_p3 image;
  ge_p3 hashedNote;
  if (!decode(&partialPublic, partial) || !decode(&partialImage, image) || !hashedPointOf(noteKey, hashedNote)) {
    return false;
  }
  ge_p2 onBase;
  ge_double_scalarmult_base_vartime(&onBase, bytesOf(&challenge), &partial, bytesOf(&response));
  unsigned char encoded[32];
  ge_tobytes(encoded, &onBase);
  if (std::memcmp(encoded, &peerNonce.point, 32) != 0) {
    return false;
  }
  ge_dsmp imagePrecomputed;
  ge_dsm_precomp(imagePrecomputed, &image);
  ge_p2 onHash;
  ge_double_scalarmult_precomp_vartime(&onHash, bytesOf(&response), &hashedNote, bytesOf(&challenge), imagePrecomputed);
  ge_tobytes(encoded, &onHash);
  return std::memcmp(encoded, &peerNonce.hashedPoint, 32) == 0;
}

bool completeSwapNoteRingSignature(const SwapNoteRingChallenge& challenge, size_t realIndex,
                                   const EllipticCurveScalar& responseA, const EllipticCurveScalar& responseB,
                                   const SecretKey* adaptorSecret, std::vector<Signature>& signature) {
  if (realIndex >= challenge.decoys.size()) {
    return false;
  }
  EllipticCurveScalar response;
  sc_add(reinterpret_cast<unsigned char*>(&response), bytesOf(&responseA), bytesOf(&responseB));
  if (adaptorSecret) {
    sc_add(reinterpret_cast<unsigned char*>(&response), reinterpret_cast<unsigned char*>(&response),
           bytesOf(adaptorSecret));
  }
  signature = challenge.decoys;
  std::memcpy(&signature[realIndex], &challenge.realChallenge, 32);
  std::memcpy(reinterpret_cast<uint8_t*>(&signature[realIndex]) + 32, &response, 32);
  return true;
}

}  // namespace Crypto
