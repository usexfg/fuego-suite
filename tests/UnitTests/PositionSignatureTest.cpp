// Copyright (c) 2017-2026 Fuego Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "Common/StringTools.h"
#include "crypto/PositionSignature.h"
#include "crypto/crypto.h"
#include "slh_dsa.h"

namespace Crypto {

struct PositionKeyPairInspector {
  static std::string secretKeyHex(const PositionKeyPair& keys) {
    return Common::toHex(keys.m_secretKey.data(), keys.m_secretKey.size());
  }
};

}

namespace {

using Bytes = std::vector<uint8_t>;

int passed = 0;
int failed = 0;

void check(bool condition, const std::string& name) {
  if (condition) {
    ++passed;
  } else {
    ++failed;
    std::cout << "FAIL: " << name << std::endl;
  }
}

Bytes decode(const std::string& field) {
  return field == "-" ? Bytes() : Common::fromHex(field);
}

const slh_param_t* const PARAMETERS = &slh_dsa_shake_128s;

void checkKeyGeneration(std::istringstream& fields) {
  std::string secretSeed, secretPrf, publicSeed, secretKey, publicKey;
  fields >> secretSeed >> secretPrf >> publicSeed >> secretKey >> publicKey;
  Bytes sk(64), pk(32);
  slh_keygen_internal(sk.data(), pk.data(), decode(secretSeed).data(), decode(secretPrf).data(),
                      decode(publicSeed).data(), PARAMETERS);
  check(sk == decode(secretKey) && pk == decode(publicKey), "NIST key generation");
}

void checkSigning(std::istringstream& fields) {
  std::string interface, secretKey, randomness, context, message, expected;
  fields >> interface >> secretKey >> randomness >> context >> message >> expected;
  const Bytes sk = decode(secretKey), random = decode(randomness), ctx = decode(context), m = decode(message);
  const uint8_t* hedge = random.empty() ? nullptr : random.data();
  Bytes signature(Crypto::POSITION_SIGNATURE_SIZE);
  const size_t size = interface == "external"
      ? slh_sign(signature.data(), m.data(), m.size(), ctx.data(), ctx.size(), sk.data(), hedge, PARAMETERS)
      : slh_sign_internal(signature.data(), m.data(), m.size(), sk.data(), hedge, PARAMETERS);
  check(size == signature.size() && signature == decode(expected), "NIST signing, " + interface);
}

void checkVerification(std::istringstream& fields) {
  std::string interface, publicKey, context, message, signature, verdict;
  fields >> interface >> publicKey >> context >> message >> signature >> verdict;
  const Bytes pk = decode(publicKey), ctx = decode(context), m = decode(message), s = decode(signature);
  const int accepted = interface == "external"
      ? slh_verify(m.data(), m.size(), s.data(), s.size(), ctx.data(), ctx.size(), pk.data(), PARAMETERS)
      : slh_verify_internal(m.data(), m.size(), s.data(), s.size(), pk.data(), PARAMETERS);
  check(accepted == (verdict == "accept" ? 1 : 0), "NIST verification, " + interface + ", " + verdict);
}

void testNistVectors() {
  std::ifstream file(SLHDSA_VECTORS);
  std::map<std::string, int> cases;
  std::string line;
  while (std::getline(file, line)) {
    std::istringstream fields(line);
    std::string kind;
    fields >> kind;
    ++cases[kind];
    if (kind == "keygen") checkKeyGeneration(fields);
    if (kind == "sign") checkSigning(fields);
    if (kind == "verify") checkVerification(fields);
  }
  check(cases["keygen"] == 10 && cases["sign"] == 28 && cases["verify"] == 28, "every NIST vector was read");
}

void testPositionSignature() {
  using namespace Crypto;
  const Hash secret = rand<Hash>();
  const Hash message = rand<Hash>();
  const PositionKeyPair keys(secret);
  const PositionKeyPair sameKeys(secret);
  const PositionKeyPair otherKeys(rand<Hash>());
  check(keys.publicKey() == sameKeys.publicKey(), "one secret gives one key");
  check(keys.publicKey() != otherKeys.publicKey(), "another secret gives another key");

  PositionSignature first, second;
  check(keys.sign(PositionAction::Claim, message, first), "signing succeeds");
  check(sameKeys.sign(PositionAction::Claim, message, second), "signing again succeeds");
  check(first != second, "signing is randomized");

  const auto accepts = [&](PositionAction action, const Hash& signedMessage, const PositionPublicKey& key,
                           const PositionSignature& signature) {
    return verifyPositionSignature(action, signedMessage, key, signature.data(), signature.size());
  };
  check(accepts(PositionAction::Claim, message, keys.publicKey(), first), "first signature verifies");
  check(accepts(PositionAction::Claim, message, keys.publicKey(), second), "second signature verifies");
  check(!accepts(PositionAction::StopOrder, message, keys.publicKey(), first), "a claim is no order stop");
  check(!accepts(PositionAction::Claim, message, otherKeys.publicKey(), first), "another key is refused");
  Hash changed = message;
  changed.data[31] ^= 1;
  check(!accepts(PositionAction::Claim, changed, keys.publicKey(), first), "a changed message is refused");

  const std::vector<uint8_t> longer(POSITION_SIGNATURE_SIZE + 1);
  check(!verifyPositionSignature(PositionAction::Claim, message, keys.publicKey(), first.data(), first.size() - 1),
        "a short signature is refused");
  check(!verifyPositionSignature(PositionAction::Claim, message, keys.publicKey(), longer.data(), longer.size()),
        "a long signature is refused");
  check(!verifyPositionSignature(PositionAction::Claim, message, keys.publicKey(), nullptr, 0),
        "an empty signature is refused");

  int damagedAccepted = 0;
  for (size_t byte = 0; byte < first.size(); byte += 13) {
    PositionSignature damaged = first;
    damaged[byte] ^= static_cast<uint8_t>(1 << (byte % 8));
    damagedAccepted += accepts(PositionAction::Claim, message, keys.publicKey(), damaged) ? 1 : 0;
  }
  check(damagedAccepted == 0, "damage anywhere in the signature is refused");
}

void testPinnedKeyDerivation() {
  Crypto::Hash secret;
  for (size_t i = 0; i < sizeof(secret.data); ++i) secret.data[i] = static_cast<uint8_t>(i);
  const Crypto::PositionKeyPair keys(secret);
  const std::string publicKey = Common::toHex(keys.publicKey().data(), keys.publicKey().size());
  check(publicKey == "d1737387f2520da9b502f81d6432d5d866d8a5bd8f2d3185eae61931e67e65f8", "the key derivation is unchanged, got " + publicKey);
  check(Crypto::PositionKeyPairInspector::secretKeyHex(keys) ==
            "ae6425ec17c43bdb706ef370f6ff8f608e42dd83ba7e4c641f4a564e516ca09b"
            "d1737387f2520da9b502f81d6432d5d866d8a5bd8f2d3185eae61931e67e65f8",
        "each secret seed keeps its own domain");
}

}

int main() {
  testNistVectors();
  testPositionSignature();
  testPinnedKeyDerivation();
  std::cout << "position_signature_tests: " << passed << " passed, " << failed << " failed" << std::endl;
  return failed == 0 ? 0 : 1;
}
