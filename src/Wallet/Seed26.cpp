// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "Seed26.h"

#include <cctype>
#include <cstring>
#include <stdexcept>
#include <unordered_map>
#include <stdexcept>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include "Mnemonics/english.h"
#include "Mnemonics/singleton.h"
extern "C" {
#include "crypto/crypto-ops.h"
}

namespace CryptoNote {
namespace Seed26 {

namespace {

const char CHECKSUM_TAG[] = "fuego-seed26-checksum";
const char SPEND_TAG[] = "fuego-seed26-spend-v1";
const char VIEW_TAG[] = "fuego-seed26-view-v1";
const size_t LIMB_COUNT = SEED_BYTES / sizeof(uint32_t);
const size_t MAX_WORD_BYTES = 32;

const Language::Base& wordList() {
  return *Language::Singleton<Language::English>::instance();
}

void wipe(std::string& text) {
  if (!text.empty()) {
    OPENSSL_cleanse(&text[0], text.size());
  }
}

void wipe(std::vector<uint8_t>& bytes) {
  if (!bytes.empty()) {
    OPENSSL_cleanse(bytes.data(), bytes.size());
  }
}

void wipe(std::vector<uint16_t>& indices) {
  if (!indices.empty()) {
    OPENSSL_cleanse(indices.data(), indices.size() * sizeof(uint16_t));
  }
}

void wipe(std::vector<std::string>& words) {
  for (std::string& word : words) {
    wipe(word);
  }
}

template <typename T>
class Wiped {
public:
  explicit Wiped(T& value) : m_value(value) {}
  ~Wiped() { wipe(m_value); }
  Wiped(const Wiped&) = delete;
  Wiped& operator=(const Wiped&) = delete;

private:
  T& m_value;
};

std::vector<uint8_t> digest(const EVP_MD* algorithm, const char* tag, size_t tagSize, const uint8_t* payload,
                            size_t payloadSize) {
  std::vector<uint8_t> input(tagSize + payloadSize);
  std::memcpy(input.data(), tag, tagSize);
  if (payloadSize != 0) {
    std::memcpy(input.data() + tagSize, payload, payloadSize);
  }
  std::vector<uint8_t> output(EVP_MD_size(algorithm));
  unsigned int length = 0;
  const int ok = EVP_Digest(input.data(), input.size(), output.data(), &length, algorithm, nullptr);
  OPENSSL_cleanse(input.data(), input.size());
  if (ok != 1 || length != output.size()) {
    throw std::runtime_error("Seed digest failed");
  }
  return output;
}

uint16_t checksumIndex(const std::vector<uint16_t>& indices) {
  std::vector<uint8_t> payload;
  payload.reserve(indices.size() * 2);
  Wiped<std::vector<uint8_t>> wipePayload(payload);
  for (uint16_t index : indices) {
    payload.push_back(static_cast<uint8_t>(index >> 8));
    payload.push_back(static_cast<uint8_t>(index & 0xFF));
  }
  std::vector<uint8_t> hash = digest(EVP_sha256(), CHECKSUM_TAG, sizeof(CHECKSUM_TAG) - 1, payload.data(), payload.size());
  Wiped<std::vector<uint8_t>> wipeHash(hash);
  const uint32_t head = (static_cast<uint32_t>(hash[0]) << 24) | (static_cast<uint32_t>(hash[1]) << 16) |
                        (static_cast<uint32_t>(hash[2]) << 8) | static_cast<uint32_t>(hash[3]);
  return static_cast<uint16_t>(head % WORD_LIST_SIZE);
}

struct Limbs {
  std::array<uint32_t, LIMB_COUNT> value;
  Limbs() { value.fill(0); }
  ~Limbs() { OPENSSL_cleanse(value.data(), sizeof(value)); }
};

void limbsFromBytes(const SecretSeed& seed, Limbs& limbs) {
  for (size_t i = 0; i < LIMB_COUNT; ++i) {
    const uint8_t* chunk = seed.data() + SEED_BYTES - sizeof(uint32_t) * (i + 1);
    limbs.value[i] = (static_cast<uint32_t>(chunk[0]) << 24) | (static_cast<uint32_t>(chunk[1]) << 16) |
                     (static_cast<uint32_t>(chunk[2]) << 8) | static_cast<uint32_t>(chunk[3]);
  }
}

void bytesFromLimbs(const Limbs& limbs, SecretSeed& seed) {
  for (size_t i = 0; i < LIMB_COUNT; ++i) {
    uint8_t* chunk = seed.data() + SEED_BYTES - sizeof(uint32_t) * (i + 1);
    chunk[0] = static_cast<uint8_t>(limbs.value[i] >> 24);
    chunk[1] = static_cast<uint8_t>(limbs.value[i] >> 16);
    chunk[2] = static_cast<uint8_t>(limbs.value[i] >> 8);
    chunk[3] = static_cast<uint8_t>(limbs.value[i]);
  }
}

uint32_t divideInPlace(Limbs& limbs, uint32_t divisor) {
  uint64_t remainder = 0;
  for (size_t i = LIMB_COUNT; i-- > 0;) {
    const uint64_t current = (remainder << 32) | limbs.value[i];
    limbs.value[i] = static_cast<uint32_t>(current / divisor);
    remainder = current % divisor;
  }
  return static_cast<uint32_t>(remainder);
}

bool multiplyAddInPlace(Limbs& limbs, uint32_t multiplier, uint32_t addend) {
  uint64_t carry = addend;
  for (size_t i = 0; i < LIMB_COUNT; ++i) {
    const uint64_t current = static_cast<uint64_t>(limbs.value[i]) * multiplier + carry;
    limbs.value[i] = static_cast<uint32_t>(current);
    carry = current >> 32;
  }
  return carry == 0;
}

std::vector<uint16_t> entropyIndices(const SecretSeed& seed) {
  Limbs limbs;
  limbsFromBytes(seed, limbs);
  std::vector<uint16_t> indices(ENTROPY_WORDS);
  indices.reserve(PHRASE_WORDS);
  for (size_t i = ENTROPY_WORDS; i-- > 0;) {
    indices[i] = static_cast<uint16_t>(divideInPlace(limbs, WORD_LIST_SIZE));
  }
  return indices;
}

bool entropyFromIndices(const std::vector<uint16_t>& indices, SecretSeed& seed) {
  Limbs limbs;
  for (size_t i = 0; i < ENTROPY_WORDS; ++i) {
    if (!multiplyAddInPlace(limbs, WORD_LIST_SIZE, indices[i])) {
      return false;
    }
  }
  bytesFromLimbs(limbs, seed);
  return true;
}

bool scalarFromTag(const char* tag, size_t tagSize, const SecretSeed& seed, Crypto::SecretKey& scalar) {
  std::vector<uint8_t> hash = digest(EVP_sha512(), tag, tagSize, seed.data(), SEED_BYTES);
  sc_reduce(hash.data());
  std::memcpy(scalar.data, hash.data(), sizeof(scalar.data));
  OPENSSL_cleanse(hash.data(), hash.size());
  static const uint8_t zero[sizeof(scalar.data)] = {};
  return CRYPTO_memcmp(scalar.data, zero, sizeof(zero)) != 0;
}

struct WordSpan {
  size_t begin;
  size_t length;
};

std::vector<WordSpan> splitWords(const std::string& phrase) {
  std::vector<WordSpan> spans;
  spans.reserve(PHRASE_WORDS + 1);
  size_t position = 0;
  while (position < phrase.size()) {
    if (std::isspace(static_cast<unsigned char>(phrase[position]))) {
      ++position;
      continue;
    }
    size_t end = position;
    while (end < phrase.size() && !std::isspace(static_cast<unsigned char>(phrase[end]))) {
      ++end;
    }
    spans.push_back({position, end - position});
    position = end;
  }
  return spans;
}

class WordBuffer {
public:
  WordBuffer() { m_text.reserve(MAX_WORD_BYTES); }
  ~WordBuffer() { wipe(); }
  WordBuffer(const WordBuffer&) = delete;
  WordBuffer& operator=(const WordBuffer&) = delete;

  const std::string& load(const std::string& phrase, const WordSpan& span) {
    wipe();
    m_text.assign(phrase, span.begin, span.length);
    return m_text;
  }

private:
  void wipe() {
    m_text.resize(m_text.capacity());
    OPENSSL_cleanse(&m_text[0], m_text.size());
    m_text.clear();
  }

  std::string m_text;
};

} // namespace

SecretSeed::SecretSeed() { m_bytes.fill(0); }

SecretSeed::SecretSeed(const SecretSeed& other) : m_bytes(other.m_bytes) {}

SecretSeed& SecretSeed::operator=(const SecretSeed& other) {
  m_bytes = other.m_bytes;
  return *this;
}

SecretSeed::~SecretSeed() { OPENSSL_cleanse(m_bytes.data(), m_bytes.size()); }

bool SecretSeed::operator==(const SecretSeed& other) const {
  return CRYPTO_memcmp(m_bytes.data(), other.m_bytes.data(), SEED_BYTES) == 0;
}

DerivedKeys::~DerivedKeys() {
  OPENSSL_cleanse(spendSecretKey.data, sizeof(spendSecretKey.data));
  OPENSSL_cleanse(viewSecretKey.data, sizeof(viewSecretKey.data));
}

SecretSeed generateSeed() {
  SecretSeed seed;
  std::array<uint8_t, SEED_BYTES> random = Crypto::rand<std::array<uint8_t, SEED_BYTES>>();
  std::memcpy(seed.data(), random.data(), SEED_BYTES);
  OPENSSL_cleanse(random.data(), random.size());
  return seed;
}

std::string encodePhrase(const SecretSeed& seed) {
  const std::vector<std::string>& words = wordList().get_word_list();
  std::vector<uint16_t> indices = entropyIndices(seed);
  Wiped<std::vector<uint16_t>> wipeIndices(indices);
  indices.push_back(VERSION_V1);
  indices.push_back(checksumIndex(indices));

  std::string phrase;
  phrase.reserve(PHRASE_WORDS * 12);
  for (size_t i = 0; i < indices.size(); ++i) {
    if (i != 0) {
      phrase += ' ';
    }
    phrase += words[indices[i]];
  }
  return phrase;
}

DecodeResult decodePhrase(const std::string& phrase) {
  DecodeResult result;
  const std::vector<WordSpan> spans = splitWords(phrase);
  if (spans.size() != PHRASE_WORDS) {
    result.error = DecodeError::WrongWordCount;
    return result;
  }

  const std::unordered_map<std::string, uint32_t>& map = wordList().get_word_map();
  std::vector<uint16_t> indices;
  indices.reserve(PHRASE_WORDS);
  Wiped<std::vector<uint16_t>> wipeIndices(indices);
  WordBuffer buffer;
  for (const WordSpan& span : spans) {
    const bool fitsBuffer = span.length <= MAX_WORD_BYTES;
    const auto found = fitsBuffer ? map.find(buffer.load(phrase, span)) : map.end();
    if (found == map.end()) {
      result.error = DecodeError::UnknownWord;
      return result;
    }
    indices.push_back(static_cast<uint16_t>(found->second));
  }

  const uint16_t claimed = indices.back();
  indices.pop_back();
  if (checksumIndex(indices) != claimed) {
    result.error = DecodeError::BadChecksum;
    return result;
  }

  if (indices[ENTROPY_WORDS] != VERSION_V1) {
    result.error = DecodeError::UnknownVersionWord;
    return result;
  }

  if (!entropyFromIndices(indices, result.seed)) {
    result.error = DecodeError::EntropyOutOfRange;
  }
  return result;
}

const char* describe(DecodeError error) {
  switch (error) {
    case DecodeError::None: return "ok";
    case DecodeError::WrongWordCount: return "A 26-word seed needs exactly 26 words";
    case DecodeError::UnknownWord: return "The phrase contains a word that is not in the seed word list";
    case DecodeError::UnknownVersionWord: return "Unknown seed version word: this phrase was made by a newer or different seed format";
    case DecodeError::BadChecksum: return "Seed checksum mismatch: a word is wrong, missing or out of order";
    case DecodeError::EntropyOutOfRange: return "The 24 entropy words encode a value above 2^256 and are not a valid seed";
  }
  return "unknown seed error";
}

bool deriveKeys(const SecretSeed& seed, DerivedKeys& keys) {
  if (!scalarFromTag(SPEND_TAG, sizeof(SPEND_TAG) - 1, seed, keys.spendSecretKey) ||
      !scalarFromTag(VIEW_TAG, sizeof(VIEW_TAG) - 1, seed, keys.viewSecretKey)) {
    return false;
  }
  return Crypto::secret_key_to_public_key(keys.spendSecretKey, keys.spendPublicKey) &&
         Crypto::secret_key_to_public_key(keys.viewSecretKey, keys.viewPublicKey);
}

bool isSeed26Phrase(const std::string& phrase) {
  return splitWords(phrase).size() == PHRASE_WORDS;
}

} // namespace Seed26
} // namespace CryptoNote
