// Copyright (c) 2017-2026 Fuego Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "CryptoTypes.h"

namespace Crypto {

const size_t POSITION_SIGNATURE_SIZE = 7856;

using PositionPublicKey = std::array<uint8_t, 32>;
using PositionSignature = std::array<uint8_t, POSITION_SIGNATURE_SIZE>;

enum class PositionAction : uint8_t { Claim, StopOrder };

class PositionKeyPair {
public:
  explicit PositionKeyPair(const Hash& positionSecret);
  ~PositionKeyPair();
  PositionKeyPair(const PositionKeyPair&) = delete;
  PositionKeyPair& operator=(const PositionKeyPair&) = delete;

  const PositionPublicKey& publicKey() const { return m_publicKey; }
  bool sign(PositionAction action, const Hash& message, PositionSignature& signature) const;

private:
  friend struct PositionKeyPairInspector;
  std::array<uint8_t, 64> m_secretKey;
  PositionPublicKey m_publicKey;
};

bool verifyPositionSignature(PositionAction action, const Hash& message, const PositionPublicKey& publicKey,
                             const uint8_t* signature, size_t signatureSize);

}
