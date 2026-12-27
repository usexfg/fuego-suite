// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "Common/JsonValue.h"
#include "SwapDaemon/SwapNoteEscrow.h"

namespace XfgSwap {

enum class EscrowFormat : uint8_t {
  LEGACY_KEYOUTPUT = 0,
  SWAP_ESCROW_OUTPUT = 1,
  NOTE_SPLIT = 2,
};

// What the format of a record written before the field existed must have been.
EscrowFormat escrowFormatOfLegacyRecord(uint8_t amountProtocolVersion);

struct NoteEscrowNote {
  SwapNote note;
  Crypto::PublicKey adaptorHashed;
  Crypto::DLEQProof adaptorProof;
  bool adaptorKnown = false;
  bool peerImagesAccepted = false;

  SwapNoteRingMembers ring;
  bool ringAgreed = false;

  SwapNoteSignerState signer;
  std::vector<uint8_t> encryptedNonceSecret;
  Crypto::DLEQProof ourNonceProof{};
  bool ourNonceProofStored = false;

  Crypto::EllipticCurveScalar ourResponse{};
  bool ourResponseStored = false;
  Crypto::EllipticCurveScalar peerResponse{};
  bool peerResponseReceived = false;

  bool claimed = false;
  bool refunded = false;
};

// A finished transaction of one spend group, saved before it is first sent.
struct NoteSpend {
  std::string txHex;
  std::string txId;
  // The claimer holds a claim back until this XFG height, so the claims of one swap arrive apart.
  uint32_t sendHeight = 0;
};

struct NoteEscrowRecord {
  EscrowFormat format = EscrowFormat::NOTE_SPLIT;
  Crypto::Hash fundingTxHash;
  uint32_t refundHeight = 0;
  Crypto::PublicKey refundKey;
  std::string payoutAddress;
  std::vector<uint64_t> claimFeeFloors;
  // Rises with every restart of the signing session; messages of an older one are ignored.
  uint32_t sessionNumber = 1;
  // Chain height when the one funding call was about to be made; 0 means never attempted.
  uint32_t fundingAttemptHeight = 0;
  std::vector<NoteEscrowNote> notes;
  // Indexed by spend group; empty until this party has built one of them.
  std::vector<NoteSpend> spends;
};

using NonceSecretPacker = std::function<bool(const Crypto::SecretKey& secret, std::string& hexOut)>;
using NonceSecretUnpacker = std::function<bool(const std::vector<uint8_t>& blob, Crypto::SecretKey& secret)>;

// The nonce is used up and the response it produced was never stored, so the
// session can neither resend that response nor make another one.
bool signingSessionIsSpent(const NoteEscrowNote& note);

// Discards every per-note signing artefact so the next round starts from fresh nonces.
void restartSigningSession(NoteEscrowNote& note);

// Restarts every note, clears the fee table and moves to the next session number.
void restartNoteSessions(NoteEscrowRecord& record);

bool noteEscrowToJson(const NoteEscrowRecord& record, const NonceSecretPacker& pack, Common::JsonValue& out);
bool noteEscrowFromJson(const Common::JsonValue& in, NoteEscrowRecord& record);

// Decrypts every stored nonce secret; a note whose secret cannot be recovered, or
// whose session is spent, restarts its signing session. Returns how many restarted.
size_t restoreNoteEscrowSecrets(NoteEscrowRecord& record, const NonceSecretUnpacker& unpack);

}  // namespace XfgSwap
