// Copyright (c) 2017-2026 Fuego Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "PositionSignature.h"

#include <cstring>
#include <string>

#include "crypto.h"
#include "hash.h"
#include "slh_dsa.h"

namespace Crypto {

namespace {

const size_t SEED_SIZE = 16;
using Seed = std::array<uint8_t, SEED_SIZE>;

void wipe(void* data, size_t size) {
  volatile uint8_t* bytes = static_cast<volatile uint8_t*>(data);
  while (size--) {
    *bytes++ = 0;
  }
}

template <size_t DomainSize>
Seed deriveSeed(const char (&domain)[DomainSize], const Hash& positionSecret) {
  uint8_t preimage[DomainSize - 1 + sizeof(positionSecret.data)];
  std::memcpy(preimage, domain, DomainSize - 1);
  std::memcpy(preimage + DomainSize - 1, positionSecret.data, sizeof(positionSecret.data));
  Hash digest = cn_fast_hash(preimage, sizeof(preimage));
  Seed seed;
  std::memcpy(seed.data(), digest.data, seed.size());
  wipe(preimage, sizeof(preimage));
  wipe(&digest, sizeof(digest));
  return seed;
}

const std::string& contextOf(PositionAction action) {
  static const std::string claim = "fuego-position-claim-v1";
  static const std::string stopOrder = "fuego-order-stop-v1";
  return action == PositionAction::Claim ? claim : stopOrder;
}

const uint8_t* bytesOf(const std::string& text) {
  return reinterpret_cast<const uint8_t*>(text.data());
}

}

PositionKeyPair::PositionKeyPair(const Hash& positionSecret) {
  Seed secretSeed = deriveSeed("fuego-position-slhdsa-sk-seed-v1", positionSecret);
  Seed secretPrf = deriveSeed("fuego-position-slhdsa-sk-prf-v1", positionSecret);
  const Seed publicSeed = deriveSeed("fuego-position-slhdsa-pk-seed-v1", positionSecret);
  slh_keygen_internal(m_secretKey.data(), m_publicKey.data(), secretSeed.data(), secretPrf.data(),
                      publicSeed.data(), &slh_dsa_shake_128s);
  wipe(secretSeed.data(), secretSeed.size());
  wipe(secretPrf.data(), secretPrf.size());
}

PositionKeyPair::~PositionKeyPair() {
  wipe(m_secretKey.data(), m_secretKey.size());
}

bool PositionKeyPair::sign(PositionAction action, const Hash& message, PositionSignature& signature) const {
  Seed hedge = rand<Seed>();
  const std::string& context = contextOf(action);
  const size_t written = slh_sign(signature.data(), message.data, sizeof(message.data), bytesOf(context),
                                  context.size(), m_secretKey.data(), hedge.data(), &slh_dsa_shake_128s);
  wipe(hedge.data(), hedge.size());
  if (written == signature.size() &&
      verifyPositionSignature(action, message, m_publicKey, signature.data(), signature.size())) {
    return true;
  }
  wipe(signature.data(), signature.size());
  return false;
}

bool verifyPositionSignature(PositionAction action, const Hash& message, const PositionPublicKey& publicKey,
                             const uint8_t* signature, size_t signatureSize) {
  if (signature == nullptr || signatureSize != POSITION_SIGNATURE_SIZE) {
    return false;
  }
  const std::string& context = contextOf(action);
  return slh_verify(message.data, sizeof(message.data), signature, signatureSize, bytesOf(context),
                    context.size(), publicKey.data(), &slh_dsa_shake_128s) == 1;
}

}
