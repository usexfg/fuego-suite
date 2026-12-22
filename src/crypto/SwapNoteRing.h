// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <vector>

#include "../../include/CryptoTypes.h"
#include "SwapNote.h"

namespace Crypto {

struct SwapNoteNonce {
  SecretKey secret;
  PublicKey point;
  PublicKey hashedPoint;
};

struct SwapNoteRingTerms {
  Hash prefixHash;
  std::vector<PublicKey> ringKeys;
  size_t realIndex = 0;
  KeyImage keyImage;
  Hash decoySeed;
};

struct SwapNoteRingChallenge {
  EllipticCurveScalar realChallenge;
  std::vector<Signature> decoys;
};

bool swapNoteSharedPoint(const SecretKey& ours, const PublicKey& peer, EllipticCurvePoint& shared);
Hash swapNoteDecoySeed(const EllipticCurvePoint& shared, const Hash& binding, uint32_t noteIndex,
                       const Hash& claimPrefixHash, const std::vector<PublicKey>& ringKeys,
                       const PublicKey& aggregateNonce, const PublicKey& aggregateHashedNonce);

Hash swapNoteNonceCommitment(const Hash& binding, uint32_t noteIndex, const PublicKey& noncePoint,
                             const PublicKey& nonceHashedPoint);
bool generateSwapNoteNonce(const PublicKey& noteKey, SwapNoteNonce& nonce);
void wipeSwapNoteNonce(SwapNoteNonce& nonce);

Hash swapNoteNonceProofContext(const Hash& binding, uint32_t noteIndex, SwapNoteRole role, const Hash& commitment);
bool generateSwapNoteNonceProof(const SwapNoteNonce& nonce, const PublicKey& noteKey, const Hash& context, DLEQProof& proof);
bool checkSwapNoteNonceProof(const PublicKey& point, const PublicKey& hashedPoint, const PublicKey& noteKey,
                             const Hash& context, const DLEQProof& proof);

Hash swapNoteAdaptorContext(const Hash& binding, uint32_t noteIndex);
bool generateSwapNoteAdaptor(const SecretKey& adaptorSecret, const PublicKey& adaptorPoint, const PublicKey& noteKey,
                             const Hash& context, PublicKey& hashedAdaptor, DLEQProof& proof);
bool checkSwapNoteAdaptor(const PublicKey& adaptorPoint, const PublicKey& noteKey, const PublicKey& hashedAdaptor,
                          const Hash& context, const DLEQProof& proof);

bool swapNoteRingChallenge(const SwapNoteRingTerms& terms, const PublicKey& aggregateNonce,
                           const PublicKey& aggregateHashedNonce, SwapNoteRingChallenge& challenge);

bool swapNotePartialResponse(const SecretKey& nonceSecret, const EllipticCurveScalar& challenge,
                             const SecretKey& partialSecret, EllipticCurveScalar& response);
bool checkSwapNotePartialResponse(const PublicKey& partialPublic, const KeyImage& partialImage, const PublicKey& noteKey,
                                  const SwapNoteNonce& peerNonce, const EllipticCurveScalar& challenge,
                                  const EllipticCurveScalar& response);

bool completeSwapNoteRingSignature(const SwapNoteRingChallenge& challenge, size_t realIndex,
                                   const EllipticCurveScalar& responseA, const EllipticCurveScalar& responseB,
                                   const SecretKey* adaptorSecret, std::vector<Signature>& signature);

}  // namespace Crypto
