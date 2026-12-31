// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "crypto/CurveRoot.h"
#include "crypto/crypto.h"

namespace CryptoNote {
namespace Seed26 {

const size_t SEED_BYTES = 32;
const size_t ENTROPY_WORDS = 24;
const size_t PHRASE_WORDS = 26;
const size_t WORD_LIST_SIZE = 1626;
const uint8_t VERSION_V1 = 1;

class SecretSeed {
public:
  SecretSeed();
  SecretSeed(const SecretSeed& other);
  SecretSeed& operator=(const SecretSeed& other);
  ~SecretSeed();

  uint8_t* data() { return m_bytes.data(); }
  const uint8_t* data() const { return m_bytes.data(); }
  bool operator==(const SecretSeed& other) const;

private:
  std::array<uint8_t, SEED_BYTES> m_bytes;
};

struct SeedSlot {
  bool present = false;
  SecretSeed seed;
};

struct DerivedKeys {
  Crypto::SecretKey spendSecretKey;
  Crypto::PublicKey spendPublicKey;
  Crypto::SecretKey viewSecretKey;
  Crypto::PublicKey viewPublicKey;
  ~DerivedKeys();
};

enum class DecodeError {
  None,
  WrongWordCount,
  UnknownWord,
  UnknownVersionWord,
  BadChecksum,
  EntropyOutOfRange,
};

struct DecodeResult {
  DecodeError error = DecodeError::None;
  SecretSeed seed;
};

SecretSeed generateSeed();
std::string encodePhrase(const SecretSeed& seed);
DecodeResult decodePhrase(const std::string& phrase);
const char* describe(DecodeError error);
Crypto::CurveRoot deriveCurveRoot(const SecretSeed& seed);
bool deriveKeys(const SecretSeed& seed, DerivedKeys& keys);
bool isSeed26Phrase(const std::string& phrase);

} // namespace Seed26
} // namespace CryptoNote
