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

// One ring signature being built jointly over one note.
struct NoteSigningRound {
  SwapNoteRingMembers ring;
  bool ringAgreed = false;

  SwapNoteSignerState signer;
  std::vector<uint8_t> encryptedNonceSecret;

  Crypto::EllipticCurveScalar ourResponse{};
  Crypto::EllipticCurveScalar peerResponse{};
  bool peerResponseReceived = false;
};

// The base round signs the claim; `refundRound` signs the cooperative refund,
// which never involves the adaptor.
struct NoteEscrowNote : NoteSigningRound {
  NoteSigningRound refundRound;
  SwapNote note;
  Crypto::PublicKey adaptorHashed;
  Crypto::DLEQProof adaptorProof;
  bool adaptorKnown = false;
  bool peerImagesAccepted = false;

  bool claimed = false;
  bool refunded = false;
};

struct NoteEscrowRecord {
  EscrowFormat format = EscrowFormat::NOTE_SPLIT;
  Crypto::Hash fundingTxHash;
  uint32_t refundHeight = 0;
  uint8_t refundScheme = Crypto::SIGNATURE_SCHEME_ED25519;
  Crypto::PublicKey refundKey;
  std::string payoutAddress;
  std::vector<uint64_t> claimFeeFloors;
  std::string refundPayoutAddress;
  std::vector<uint64_t> refundFeeFloors;
  std::vector<NoteEscrowNote> notes;

  // Set before the wallet is asked to fund; the funding hash follows it.
  uint32_t fundingIntentHeight = 0;
  // The block the recorded funding was seen in.
  std::string fundingBlockHash;
  // Set before the counterparty lock is sent.
  bool ctrLockIntended = false;
  // The claimer gave the swap up and will never lock.
  bool abandoned = false;
  bool cooperativeRefundRequested = false;
  bool cooperativeRefundSettled = false;
  // encodeSwapFeeProof of this swap's leaf, once the fee is paid.
  std::string feeProof;
};

using NonceSecretPacker = std::function<bool(const Crypto::SecretKey& secret, std::string& hexOut)>;
using NonceSecretUnpacker = std::function<bool(const std::vector<uint8_t>& blob, Crypto::SecretKey& secret)>;

// A nonce that was consumed without leaving a response to send again.
bool signingSessionIsSpent(const NoteSigningRound& round);

// Discards every signing artefact of one note's round so it starts from fresh nonces.
void restartSigningSession(const SwapNote& note, NoteSigningRound& round);

bool noteEscrowToJson(const NoteEscrowRecord& record, const NonceSecretPacker& pack, Common::JsonValue& out);
bool noteEscrowFromJson(const Common::JsonValue& in, NoteEscrowRecord& record);

// Decrypts every stored nonce secret; a note whose secret cannot be recovered, or
// whose session is spent, restarts its signing session. Returns how many restarted.
size_t restoreNoteEscrowSecrets(NoteEscrowRecord& record, const NonceSecretUnpacker& unpack);

}  // namespace XfgSwap
