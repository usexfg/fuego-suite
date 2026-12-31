// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "crypto/PositionSignature.h"
#include "crypto/crypto.h"

// Checks for taking a wallet's notes back after curve spends have been switched
// off: "Rescue" in docs/wallets/seed-26.md. No block or pool rule calls this yet.

namespace CryptoNote {

enum class RescueSecretKind : uint8_t {
  SpendKey25 = 1,
  CurveRoot26 = 2,
};

struct RescueSecret {
  RescueSecretKind kind = RescueSecretKind::CurveRoot26;
  std::array<uint8_t, 32> bytes{};
  ~RescueSecret();
};

using VaultPublicKey = Crypto::PositionPublicKey;

Crypto::Hash rescueTicket(uint64_t networkId, const RescueSecret& secret, const VaultPublicKey& vaultKey);

struct RescuedNote {
  Crypto::PublicKey outputKey;
  // The key the note's recipient scans with: the transaction's main key, or the
  // output's own key when the transaction carries one per output.
  Crypto::PublicKey transactionKey;
  uint32_t outputIndex = 0;
};

enum class RescueAddressForm : uint8_t {
  Main = 0,
  SubaddressV1 = 1,
  SubaddressV2 = 2,
};

struct RescueAddress {
  RescueAddressForm form = RescueAddressForm::Main;
  uint32_t major = 0;
  uint32_t minor = 0;
};

enum class RescueRefusal : uint8_t {
  None = 0,
  UnknownSecretKind,
  SecretNotUsable,
  AddressNotUsable,
  OutputKeyOutsideGroup,
  TransactionKeyInvalid,
  NoteNotOwned,
};

struct RescueCheck {
  RescueRefusal refusal = RescueRefusal::NoteNotOwned;
  // Zero unless refusal is None. The caller refuses an image that is already spent.
  Crypto::KeyImage keyImage{};
};

RescueCheck checkRescueClaim(const RescueSecret& secret, const RescuedNote& note, const RescueAddress& address);

struct TicketPosition {
  uint32_t height = 0;
  uint32_t transactionIndex = 0;
  uint32_t extraIndex = 0;
};

struct FiledTicket {
  TicketPosition position;
  VaultPublicKey vaultKey{};
};

// `tickets` are the ones filed for one secret. The earliest decides where its notes go.
std::optional<FiledTicket> earliestTicket(const std::vector<FiledTicket>& tickets);

} // namespace CryptoNote
