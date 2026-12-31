// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "CurveRoot.h"

#include <cstring>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/evp.h>

extern "C" {
#include "crypto-ops.h"
}

namespace Crypto {

namespace {

const char SPEND_TAG[] = "fuego-seed26-spend-v1";
const char VIEW_TAG[] = "fuego-seed26-view-v1";
const size_t SHA512_SIZE = 64;

template <size_t TagSize>
bool scalarFromRoot(const char (&tag)[TagSize], const CurveRoot& root, SecretKey& scalar) {
  std::array<uint8_t, TagSize - 1 + CURVE_ROOT_SIZE> preimage;
  std::memcpy(preimage.data(), tag, TagSize - 1);
  std::memcpy(preimage.data() + TagSize - 1, root.data(), CURVE_ROOT_SIZE);

  std::array<uint8_t, SHA512_SIZE> digest;
  unsigned int digestSize = 0;
  const int hashed = EVP_Digest(preimage.data(), preimage.size(), digest.data(), &digestSize, EVP_sha512(), nullptr);
  OPENSSL_cleanse(preimage.data(), preimage.size());
  if (hashed != 1 || digestSize != digest.size()) {
    throw std::runtime_error("Curve root digest failed");
  }

  sc_reduce(digest.data());
  std::memcpy(scalar.data, digest.data(), sizeof(scalar.data));
  OPENSSL_cleanse(digest.data(), digest.size());
  static const uint8_t zero[sizeof(scalar.data)] = {};
  return CRYPTO_memcmp(scalar.data, zero, sizeof(zero)) != 0;
}

} // namespace

CurveRoot::CurveRoot() {
  m_bytes.fill(0);
}

CurveRoot::CurveRoot(const std::array<uint8_t, CURVE_ROOT_SIZE>& bytes) : m_bytes(bytes) {}

CurveRoot::~CurveRoot() {
  OPENSSL_cleanse(m_bytes.data(), m_bytes.size());
}

CurveKeys::CurveKeys() : spendSecretKey(), viewSecretKey() {}

CurveKeys::~CurveKeys() {
  OPENSSL_cleanse(&spendSecretKey, sizeof(spendSecretKey));
  OPENSSL_cleanse(&viewSecretKey, sizeof(viewSecretKey));
}

bool deriveCurveKeys(const CurveRoot& root, CurveKeys& keys) {
  return scalarFromRoot(SPEND_TAG, root, keys.spendSecretKey) && scalarFromRoot(VIEW_TAG, root, keys.viewSecretKey);
}

} // namespace Crypto
