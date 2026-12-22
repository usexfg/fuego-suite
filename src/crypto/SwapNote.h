// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>

#include "../../include/CryptoTypes.h"
#include "dleq.h"

namespace Crypto {

enum class SwapNoteRole : uint8_t { PartyA = 0, PartyB = 1 };

struct SwapNoteTerms {
  PublicKey partyAKey;
  PublicKey partyBKey;
  uint8_t refundScheme = SIGNATURE_SCHEME_ED25519;
  PublicKey refundKey;
  uint64_t refundHeight;
  Hash binding;
  uint32_t noteIndex;
  uint64_t amount;
};

bool isPrimeOrderPoint(const EllipticCurvePoint& point);
bool addPoints(const EllipticCurvePoint& first, const EllipticCurvePoint& second, EllipticCurvePoint& sum);
void hashToPoint(const PublicKey& key, PublicKey& point);

bool swapNoteTweak(const SwapNoteTerms& terms, EllipticCurveScalar& tweak);
bool swapNoteKey(const SwapNoteTerms& terms, PublicKey& noteKey);
bool swapNotePartyAPublic(const SwapNoteTerms& terms, PublicKey& partyAPublic);
Hash swapNoteKeyImageContext(const Hash& binding, uint32_t noteIndex, SwapNoteRole role);

bool generateSwapNotePartialKeyImage(const SecretKey& partialSecret, const PublicKey& partialPublic,
                                     const PublicKey& noteKey, const Hash& context, KeyImage& image,
                                     DLEQProof& proof);
bool checkSwapNotePartialKeyImage(const PublicKey& partialPublic, const PublicKey& noteKey,
                                  const KeyImage& image, const Hash& context, const DLEQProof& proof);

}  // namespace Crypto
