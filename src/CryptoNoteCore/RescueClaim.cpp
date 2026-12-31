// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "RescueClaim.h"

#include <algorithm>
#include <cstring>
#include <tuple>

#include "Account.h"
#include "TransactionExtra.h"
#include "crypto/CurveRoot.h"
#include "crypto/SwapNote.h"
#include "crypto/hash.h"
#include "crypto/subaddress.h"

extern "C" {
#include "crypto/crypto-ops.h"
}

namespace CryptoNote {

namespace {

const char TICKET_DOMAIN[] = "fuego-rescue-ticket-v1";
const size_t TICKET_DOMAIN_SIZE = sizeof(TICKET_DOMAIN) - 1;

void wipe(void* data, size_t size) {
  volatile uint8_t* bytes = static_cast<volatile uint8_t*>(data);
  while (size--) {
    *bytes++ = 0;
  }
}

template <typename Secret>
class WipedOnExit {
public:
  explicit WipedOnExit(Secret& secret) : m_secret(secret) {}
  ~WipedOnExit() { wipe(&m_secret, sizeof(m_secret)); }
  WipedOnExit(const WipedOnExit&) = delete;
  WipedOnExit& operator=(const WipedOnExit&) = delete;

private:
  Secret& m_secret;
};

bool isUsableScalar(const std::array<uint8_t, 32>& scalar) {
  return sc_check(scalar.data()) == 0 && sc_isnonzero(scalar.data()) != 0;
}

// A 25-word claim cannot bring its own view key: with a free view key, whoever
// knows one note's key can solve for a spend key that fits it.
bool curveKeysOf25WordWallet(const std::array<uint8_t, 32>& spendSecret, Crypto::CurveKeys& keys) {
  if (!isUsableScalar(spendSecret)) {
    return false;
  }
  std::memcpy(&keys.spendSecretKey, spendSecret.data(), spendSecret.size());
  Crypto::PublicKey viewPublicKey;
  AccountBase::generateViewFromSpend(keys.spendSecretKey, keys.viewSecretKey, viewPublicKey);
  return true;
}

RescueRefusal curveKeysOf(const RescueSecret& secret, Crypto::CurveKeys& keys) {
  switch (secret.kind) {
    case RescueSecretKind::SpendKey25:
      return curveKeysOf25WordWallet(secret.bytes, keys) ? RescueRefusal::None : RescueRefusal::SecretNotUsable;
    case RescueSecretKind::CurveRoot26:
      return Crypto::deriveCurveKeys(Crypto::CurveRoot(secret.bytes), keys) ? RescueRefusal::None
                                                                            : RescueRefusal::SecretNotUsable;
  }
  return RescueRefusal::UnknownSecretKind;
}

bool addressSpendSecret(const Crypto::CurveKeys& keys, const RescueAddress& address, Crypto::SecretKey& spendSecret) {
  const bool hasIndex = address.major != 0 || address.minor != 0;
  if (address.form == RescueAddressForm::Main) {
    spendSecret = keys.spendSecretKey;
    return !hasIndex;
  }
  const bool isV1 = address.form == RescueAddressForm::SubaddressV1;
  if (!hasIndex || (!isV1 && address.form != RescueAddressForm::SubaddressV2)) {
    return false;
  }
  Crypto::PublicKey masterSpendPublicKey;
  if (!Crypto::secret_key_to_public_key(keys.spendSecretKey, masterSpendPublicKey)) {
    return false;
  }
  const auto derive = isV1 ? Crypto::deriveSubAddressKeys : Crypto::deriveSubAddressKeysV2;
  Crypto::SubAddressKeys derived =
      derive(keys.viewSecretKey, masterSpendPublicKey, &keys.spendSecretKey, address.major, address.minor);
  WipedOnExit<Crypto::SecretKey> wipeDerived(derived.spendSecretKey);
  spendSecret = derived.spendSecretKey;
  return true;
}

std::tuple<uint32_t, uint32_t, uint32_t> chainOrder(const FiledTicket& ticket) {
  return std::make_tuple(ticket.position.height, ticket.position.transactionIndex, ticket.position.extraIndex);
}

RescueCheck refused(RescueRefusal refusal) {
  RescueCheck check;
  check.refusal = refusal;
  return check;
}

} // namespace

RescueSecret::~RescueSecret() {
  wipe(bytes.data(), bytes.size());
}

Crypto::Hash rescueTicket(uint64_t networkId, const RescueSecret& secret, const VaultPublicKey& vaultKey) {
  std::array<uint8_t, TICKET_DOMAIN_SIZE + sizeof(networkId) + 1 + 32 + 32> preimage;
  WipedOnExit<decltype(preimage)> wipePreimage(preimage);
  auto next = std::copy(TICKET_DOMAIN, TICKET_DOMAIN + TICKET_DOMAIN_SIZE, preimage.begin());
  for (size_t i = 0; i < sizeof(networkId); ++i) {
    *next++ = static_cast<uint8_t>(networkId >> (8 * i));
  }
  *next++ = static_cast<uint8_t>(secret.kind);
  next = std::copy(secret.bytes.begin(), secret.bytes.end(), next);
  std::copy(vaultKey.begin(), vaultKey.end(), next);
  return Crypto::cn_fast_hash(preimage.data(), preimage.size());
}

RescueCheck checkRescueClaim(const RescueSecret& secret, const RescuedNote& note, const RescueAddress& address) {
  if (!Crypto::isPrimeOrderPoint(note.outputKey)) {
    return refused(RescueRefusal::OutputKeyOutsideGroup);
  }

  Crypto::CurveKeys keys;
  const RescueRefusal keyRefusal = curveKeysOf(secret, keys);
  if (keyRefusal != RescueRefusal::None) {
    return refused(keyRefusal);
  }

  Crypto::SecretKey spendSecret{};
  WipedOnExit<Crypto::SecretKey> wipeSpendSecret(spendSecret);
  if (!addressSpendSecret(keys, address, spendSecret)) {
    return refused(RescueRefusal::AddressNotUsable);
  }

  Crypto::KeyDerivation derivation;
  WipedOnExit<Crypto::KeyDerivation> wipeDerivation(derivation);
  if (!Crypto::generate_key_derivation(note.transactionKey, keys.viewSecretKey, derivation)) {
    return refused(RescueRefusal::TransactionKeyInvalid);
  }

  Crypto::SecretKey noteSecret{};
  WipedOnExit<Crypto::SecretKey> wipeNoteSecret(noteSecret);
  RescueCheck check;
  if (!deriveOwnerBoundKeyImage(derivation, note.outputIndex, note.outputKey, spendSecret, noteSecret, check.keyImage)) {
    return refused(RescueRefusal::NoteNotOwned);
  }
  check.refusal = RescueRefusal::None;
  return check;
}

std::optional<FiledTicket> earliestTicket(const std::vector<FiledTicket>& tickets) {
  const auto earliest = std::min_element(tickets.begin(), tickets.end(), [](const FiledTicket& a, const FiledTicket& b) {
    return chainOrder(a) < chainOrder(b);
  });
  return earliest == tickets.end() ? std::nullopt : std::make_optional(*earliest);
}

} // namespace CryptoNote
