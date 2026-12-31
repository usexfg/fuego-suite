// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "crypto.h"

namespace Crypto {

const size_t CURVE_ROOT_SIZE = 32;

// The one secret every curve key of a 26-word wallet is hashed from. A rescue
// publishes it, so no other secret may ever be derived from it.
// See docs/wallets/seed-26.md.
class CurveRoot {
public:
  CurveRoot();
  explicit CurveRoot(const std::array<uint8_t, CURVE_ROOT_SIZE>& bytes);
  CurveRoot(const CurveRoot& other) = default;
  CurveRoot& operator=(const CurveRoot& other) = default;
  ~CurveRoot();

  uint8_t* data() { return m_bytes.data(); }
  const uint8_t* data() const { return m_bytes.data(); }

private:
  std::array<uint8_t, CURVE_ROOT_SIZE> m_bytes;
};

struct CurveKeys {
  SecretKey spendSecretKey;
  SecretKey viewSecretKey;
  CurveKeys();
  CurveKeys(const CurveKeys&) = delete;
  CurveKeys& operator=(const CurveKeys&) = delete;
  ~CurveKeys();
};

// False when either scalar is zero; the keys must not be used then.
bool deriveCurveKeys(const CurveRoot& root, CurveKeys& keys);

} // namespace Crypto
