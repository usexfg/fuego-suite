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
#include <algorithm>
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

struct NoteSigningRound {
  SwapNoteRingMembers ring;
  bool ringAgreed = false;

  SwapNoteSignerState signer;
  std::vector<uint8_t> encryptedNonceSecret;

  Crypto::EllipticCurveScalar ourResponse{};
  Crypto::EllipticCurveScalar peerResponse{};
  bool peerResponseReceived = false;
};

struct NoteEscrowNote : NoteSigningRound {
  NoteSigningRound refundRound;
  SwapNote note;
  bool fee = false;
  Crypto::PublicKey adaptorHashed;
  Crypto::DLEQProof adaptorProof;
  bool adaptorKnown = false;
  bool peerImagesAccepted = false;

  // This note's own claim (claimer) or cooperative refund (funder), saved signed
  // before it is first sent, and the height from which it is sent.
  std::string spendTxHex;
  std::string spendTxId;
  uint32_t spendDueHeight = 0;
  // Set by the funder before a one-sided refund: not one of the notes left.
  bool spent = false;
};

struct NoteEscrowRecord {
  EscrowFormat format = EscrowFormat::NOTE_SPLIT;
  Crypto::Hash fundingTxHash{};
  Crypto::Hash feeFundingTxHash{};
  uint32_t feeFundingIntentHeight = 0;
  uint32_t refundHeight = 0;
  uint8_t refundScheme = Crypto::SIGNATURE_SCHEME_ED25519;
  Crypto::PublicKey refundKey;
  std::string payoutAddress;
  std::vector<uint64_t> claimFeeFloors;
  std::string refundPayoutAddress;
  std::vector<uint64_t> refundFeeFloors;
  std::vector<NoteEscrowNote> notes;

  uint32_t fundingIntentHeight = 0;
  // Height at which the claimer drew the claim rings.
  uint32_t claimRingHeight = 0;
  std::string fundingBlockHash;
  bool ctrLockIntended = false;
  bool abandoned = false;
  bool cooperativeRefundRequested = false;
  bool cooperativeRefundSettled = false;
  std::vector<std::string> supersededRefundTxIds;
};

constexpr size_t MAX_SUPERSEDED_REFUNDS = 256;

// The oldest go first: they were signed for a chain furthest from this one.
inline void rememberSupersededRefund(NoteEscrowRecord& record, const std::string& txId) {
  std::vector<std::string>& kept = record.supersededRefundTxIds;
  if (txId.empty() || std::find(kept.begin(), kept.end(), txId) != kept.end()) return;
  if (kept.size() >= MAX_SUPERSEDED_REFUNDS) kept.erase(kept.begin());
  kept.push_back(txId);
}

using NonceSecretPacker = std::function<bool(const Crypto::SecretKey& secret, std::string& hexOut)>;
using NonceSecretUnpacker = std::function<bool(const std::vector<uint8_t>& blob, Crypto::SecretKey& secret)>;

bool noteIsFunded(const NoteEscrowNote& entry);

bool signingSessionIsSpent(const NoteSigningRound& round);

void restartSigningSession(const SwapNote& note, NoteSigningRound& round);

bool noteEscrowToJson(const NoteEscrowRecord& record, const NonceSecretPacker& pack, Common::JsonValue& out);
bool noteEscrowFromJson(const Common::JsonValue& in, NoteEscrowRecord& record);

// Decrypts every stored nonce secret; a note whose secret cannot be recovered, or
// whose session is spent, restarts its signing session. Returns how many restarted.
size_t restoreNoteEscrowSecrets(NoteEscrowRecord& record, const NonceSecretUnpacker& unpack);

}  // namespace XfgSwap
