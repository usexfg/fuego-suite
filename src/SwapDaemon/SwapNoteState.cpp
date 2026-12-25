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

#include "SwapDaemon/SwapNoteState.h"

#include <cstring>

#include "Common/StringTools.h"

namespace XfgSwap {

namespace {

constexpr size_t PUBLIC_KEY_HEX = 64;

template <typename T>
std::string hexOf(const T& value) {
  return Common::podToHex(value);
}

template <typename T>
bool readPod(const Common::JsonValue& object, const char* name, T& value) {
  return object.contains(name) && object(name).isString() && Common::podFromHex(object(name).getString(), value);
}

bool readFlag(const Common::JsonValue& object, const char* name, bool& flag) {
  if (!object.contains(name) || !object(name).isInteger()) return false;
  flag = object(name).getInteger() != 0;
  return true;
}

bool readUint32(const Common::JsonValue& object, const char* name, uint32_t& value) {
  if (!object.contains(name) || !object(name).isInteger()) return false;
  const int64_t raw = object(name).getInteger();
  if (raw < 0 || raw > static_cast<int64_t>(UINT32_MAX)) return false;
  value = static_cast<uint32_t>(raw);
  return true;
}

bool readSignatureScheme(const Common::JsonValue& object, const char* name, uint8_t& scheme) {
  uint32_t raw = 0;
  if (!readUint32(object, name, raw) || raw > UINT8_MAX || !Crypto::isKnownSignatureScheme(static_cast<uint8_t>(raw)))
    return false;
  scheme = static_cast<uint8_t>(raw);
  return true;
}

int64_t flagOf(bool flag) { return flag ? 1 : 0; }

Common::JsonValue ringToJson(const SwapNoteRingMembers& ring) {
  Common::JsonValue out(Common::JsonValue::OBJECT);
  std::string indices;
  for (uint32_t index : ring.globalIndices) indices += Common::toHex(&index, sizeof(index));
  std::string keys;
  for (const Crypto::PublicKey& key : ring.keys) keys += hexOf(key);
  out.insert("indices", indices);
  out.insert("keys", keys);
  out.insert("real", static_cast<int64_t>(ring.realIndex));
  return out;
}

bool ringFromJson(const Common::JsonValue& in, SwapNoteRingMembers& ring) {
  if (!in.isObject() || !in.contains("indices") || !in("indices").isString() || !in.contains("keys") ||
      !in("keys").isString() || !in.contains("real") || !in("real").isInteger())
    return false;
  const std::string& indices = in("indices").getString();
  const std::string& keys = in("keys").getString();
  if (indices.size() % 8 != 0 || keys.size() % PUBLIC_KEY_HEX != 0) return false;
  ring.globalIndices.clear();
  ring.keys.clear();
  for (size_t at = 0; at < indices.size(); at += 8) {
    uint32_t index = 0;
    if (!Common::podFromHex(indices.substr(at, 8), index)) return false;
    ring.globalIndices.push_back(index);
  }
  for (size_t at = 0; at < keys.size(); at += PUBLIC_KEY_HEX) {
    Crypto::PublicKey key;
    if (!Common::podFromHex(keys.substr(at, PUBLIC_KEY_HEX), key)) return false;
    ring.keys.push_back(key);
  }
  const int64_t real = in("real").getInteger();
  if (ring.globalIndices.size() != ring.keys.size() || real < 0 ||
      (!ring.keys.empty() && static_cast<size_t>(real) >= ring.keys.size()))
    return false;
  ring.realIndex = static_cast<size_t>(real);
  return true;
}

Common::JsonValue signerToJson(const SwapNoteSignerState& state, const std::string& encryptedNonceHex) {
  Common::JsonValue out(Common::JsonValue::OBJECT);
  out.insert("binding", hexOf(state.binding));
  out.insert("noteIndex", static_cast<int64_t>(state.noteIndex));
  out.insert("noteKey", hexOf(state.noteKey));
  out.insert("ourPoint", hexOf(state.ourNonce.point));
  out.insert("ourHashedPoint", hexOf(state.ourNonce.hashedPoint));
  out.insert("ourNonceSecretEnc", encryptedNonceHex);
  out.insert("ourCommitment", hexOf(state.ourCommitment));
  out.insert("peerCommitment", hexOf(state.peerCommitment));
  out.insert("peerPoint", hexOf(state.peerNonce.point));
  out.insert("peerHashedPoint", hexOf(state.peerNonce.hashedPoint));
  out.insert("ourProof", hexOf(state.ourProof));
  out.insert("prepared", flagOf(state.prepared));
  out.insert("peerCommitmentKnown", flagOf(state.peerCommitmentKnown));
  out.insert("nonceRevealed", flagOf(state.nonceRevealed));
  out.insert("peerNonceAccepted", flagOf(state.peerNonceAccepted));
  out.insert("nonceConsumed", flagOf(state.nonceConsumed));
  return out;
}

bool signerFromJson(const Common::JsonValue& in, SwapNoteSignerState& state, std::vector<uint8_t>& encryptedNonce) {
  if (!in.isObject()) return false;
  uint32_t noteIndex = 0;
  if (!readPod(in, "binding", state.binding) || !readUint32(in, "noteIndex", noteIndex) ||
      !readPod(in, "noteKey", state.noteKey) || !readPod(in, "ourPoint", state.ourNonce.point) ||
      !readPod(in, "ourHashedPoint", state.ourNonce.hashedPoint) || !readPod(in, "ourCommitment", state.ourCommitment) ||
      !readPod(in, "peerCommitment", state.peerCommitment) || !readPod(in, "peerPoint", state.peerNonce.point) ||
      !readPod(in, "peerHashedPoint", state.peerNonce.hashedPoint) || !readPod(in, "ourProof", state.ourProof) || !readFlag(in, "prepared", state.prepared) ||
      !readFlag(in, "peerCommitmentKnown", state.peerCommitmentKnown) ||
      !readFlag(in, "nonceRevealed", state.nonceRevealed) ||
      !readFlag(in, "peerNonceAccepted", state.peerNonceAccepted) || !readFlag(in, "nonceConsumed", state.nonceConsumed))
    return false;
  state.noteIndex = noteIndex;
  encryptedNonce.clear();
  if (in.contains("ourNonceSecretEnc") && in("ourNonceSecretEnc").isString() &&
      !in("ourNonceSecretEnc").getString().empty()) {
    if (!Common::fromHex(in("ourNonceSecretEnc").getString(), encryptedNonce)) return false;
  }
  std::memset(&state.ourNonce.secret, 0, sizeof(state.ourNonce.secret));
  std::memset(&state.peerNonce.secret, 0, sizeof(state.peerNonce.secret));
  return true;
}

void roundToJson(const NoteSigningRound& round, const std::string& encryptedNonceHex, Common::JsonValue& out) {
  out.insert("ring", ringToJson(round.ring));
  out.insert("ringAgreed", flagOf(round.ringAgreed));
  out.insert("signer", signerToJson(round.signer, encryptedNonceHex));
  out.insert("ourResponse", hexOf(round.ourResponse));
  out.insert("peerResponse", hexOf(round.peerResponse));
  out.insert("peerResponseReceived", flagOf(round.peerResponseReceived));
}

bool roundFromJson(const Common::JsonValue& in, NoteSigningRound& round) {
  return in.isObject() && in.contains("ring") && ringFromJson(in("ring"), round.ring) &&
         readFlag(in, "ringAgreed", round.ringAgreed) && in.contains("signer") &&
         signerFromJson(in("signer"), round.signer, round.encryptedNonceSecret) &&
         readPod(in, "ourResponse", round.ourResponse) && readPod(in, "peerResponse", round.peerResponse) &&
         readFlag(in, "peerResponseReceived", round.peerResponseReceived);
}

Common::JsonValue noteToJson(const NoteEscrowNote& entry, const std::string& encryptedNonceHex,
                             const std::string& encryptedRefundNonceHex) {
  Common::JsonValue out(Common::JsonValue::OBJECT);
  const SwapNote& note = entry.note;
  out.insert("partyAKey", hexOf(note.terms.partyAKey));
  out.insert("partyBKey", hexOf(note.terms.partyBKey));
  out.insert("refundScheme", static_cast<int64_t>(note.terms.refundScheme));
  out.insert("refundKey", hexOf(note.terms.refundKey));
  out.insert("refundHeight", static_cast<int64_t>(note.terms.refundHeight));
  out.insert("binding", hexOf(note.terms.binding));
  out.insert("noteIndex", static_cast<int64_t>(note.terms.noteIndex));
  out.insert("amount", std::to_string(note.terms.amount));
  out.insert("key", hexOf(note.key));
  out.insert("fundingTxId", hexOf(note.fundingTxId));
  out.insert("outputIndex", static_cast<int64_t>(note.outputIndex));
  out.insert("globalIndex", static_cast<int64_t>(note.globalIndex));
  out.insert("partyAImage", hexOf(note.partyAImage));
  out.insert("partyBImage", hexOf(note.partyBImage));
  out.insert("keyImage", hexOf(note.keyImage));
  out.insert("partyAProof", hexOf(note.partyAProof));
  out.insert("partyBProof", hexOf(note.partyBProof));
  out.insert("imagesKnown", flagOf(note.imagesKnown));
  out.insert("adaptorHashed", hexOf(entry.adaptorHashed));
  out.insert("adaptorProof", hexOf(entry.adaptorProof));
  out.insert("adaptorKnown", flagOf(entry.adaptorKnown));
  out.insert("fee", flagOf(entry.fee));
  out.insert("peerImagesAccepted", flagOf(entry.peerImagesAccepted));
  roundToJson(entry, encryptedNonceHex, out);
  Common::JsonValue refundRound(Common::JsonValue::OBJECT);
  roundToJson(entry.refundRound, encryptedRefundNonceHex, refundRound);
  out.insert("refundRound", refundRound);
  out.insert("spendTxHex", entry.spendTxHex);
  out.insert("spendTxId", entry.spendTxId);
  out.insert("spendDueHeight", static_cast<int64_t>(entry.spendDueHeight));
  out.insert("spent", flagOf(entry.spent));
  return out;
}

bool noteFromJson(const Common::JsonValue& in, NoteEscrowNote& entry) {
  if (!in.isObject()) return false;
  SwapNote& note = entry.note;
  uint32_t refundHeight = 0;
  if (!readPod(in, "partyAKey", note.terms.partyAKey) || !readPod(in, "partyBKey", note.terms.partyBKey) ||
      !readSignatureScheme(in, "refundScheme", note.terms.refundScheme) ||
      !readPod(in, "refundKey", note.terms.refundKey) || !readUint32(in, "refundHeight", refundHeight) ||
      !readPod(in, "binding", note.terms.binding) || !readUint32(in, "noteIndex", note.terms.noteIndex) ||
      !readPod(in, "key", note.key) || !readPod(in, "fundingTxId", note.fundingTxId) ||
      !readUint32(in, "outputIndex", note.outputIndex) || !readUint32(in, "globalIndex", note.globalIndex) ||
      !readPod(in, "partyAImage", note.partyAImage) || !readPod(in, "partyBImage", note.partyBImage) ||
      !readPod(in, "keyImage", note.keyImage) || !readPod(in, "partyAProof", note.partyAProof) ||
      !readPod(in, "partyBProof", note.partyBProof) || !readFlag(in, "imagesKnown", note.imagesKnown) ||
      !readPod(in, "adaptorHashed", entry.adaptorHashed) || !readPod(in, "adaptorProof", entry.adaptorProof) ||
      !readFlag(in, "adaptorKnown", entry.adaptorKnown) || !readFlag(in, "fee", entry.fee) || !readFlag(in, "peerImagesAccepted", entry.peerImagesAccepted) ||
      !in.contains("refundRound") ||
      !roundFromJson(in("refundRound"), entry.refundRound) || !in.contains("spendTxHex") ||
      !in("spendTxHex").isString() || !in.contains("spendTxId") || !in("spendTxId").isString() ||
      !readUint32(in, "spendDueHeight", entry.spendDueHeight) || !readFlag(in, "spent", entry.spent))
    return false;
  entry.spendTxHex = in("spendTxHex").getString();
  entry.spendTxId = in("spendTxId").getString();
  note.terms.refundHeight = refundHeight;
  if (!in.contains("amount") || !in("amount").isString()) return false;
  const std::string& amount = in("amount").getString();
  if (amount.empty() || amount.size() > 20 || amount.find_first_not_of("0123456789") != std::string::npos) return false;
  note.terms.amount = std::strtoull(amount.c_str(), nullptr, 10);
  if (std::to_string(note.terms.amount) != amount) return false;
  return roundFromJson(in, entry);
}

}  // namespace

EscrowFormat escrowFormatOfLegacyRecord(uint8_t amountProtocolVersion) {
  return amountProtocolVersion >= 2 ? EscrowFormat::SWAP_ESCROW_OUTPUT : EscrowFormat::LEGACY_KEYOUTPUT;
}

namespace {

bool isZero(const Crypto::EllipticCurveScalar& scalar) {
  unsigned char bits = 0;
  for (size_t i = 0; i < sizeof(scalar); ++i) bits |= reinterpret_cast<const unsigned char*>(&scalar)[i];
  return bits == 0;
}

Common::JsonValue amountsToJson(const std::vector<uint64_t>& amounts) {
  Common::JsonValue out(Common::JsonValue::ARRAY);
  for (uint64_t amount : amounts) out.pushBack(std::to_string(amount));
  return out;
}

bool feeTableFromJson(const Common::JsonValue& in, const char* name, std::vector<uint64_t>& floors) {
  floors.clear();
  if (!in.contains(name) || !in(name).isArray() || (in(name).size() != 0 && in(name).size() != CLAIM_FEE_TABLE_SIZE))
    return false;
  for (size_t i = 0; i < in(name).size(); ++i) {
    if (!in(name)[i].isString()) return false;
    const std::string& text = in(name)[i].getString();
    if (text.empty() || text.size() > 20 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    const uint64_t floor = std::strtoull(text.c_str(), nullptr, 10);
    if (std::to_string(floor) != text) return false;
    floors.push_back(floor);
  }
  return true;
}

bool packRound(const NoteSigningRound& round, const NonceSecretPacker& pack, std::string& encryptedHex) {
  if (round.signer.prepared && !round.signer.nonceConsumed) {
    if (!round.encryptedNonceSecret.empty()) {
      encryptedHex = Common::toHex(round.encryptedNonceSecret.data(), round.encryptedNonceSecret.size());
      return true;
    }
    return pack(round.signer.ourNonce.secret, encryptedHex);
  }
  return true;
}

bool unpackRound(NoteSigningRound& round, const NonceSecretUnpacker& unpack) {
  if (signingSessionIsSpent(round)) return false;
  if (!round.signer.prepared || round.signer.nonceConsumed) return true;
  if (round.encryptedNonceSecret.empty() || !unpack(round.encryptedNonceSecret, round.signer.ourNonce.secret))
    return false;
  round.encryptedNonceSecret.clear();
  return true;
}

}  // namespace

bool noteIsFunded(const NoteEscrowNote& entry) {
  unsigned char bits = 0;
  for (uint8_t byte : entry.note.fundingTxId.data) bits |= byte;
  return bits != 0;
}

bool signingSessionIsSpent(const NoteSigningRound& round) {
  return round.signer.nonceConsumed && !round.peerResponseReceived && isZero(round.ourResponse);
}

void restartSigningSession(const SwapNote& note, NoteSigningRound& round) {
  Crypto::SwapNoteNonce blank;
  std::memset(&blank, 0, sizeof(blank));
  round.signer = SwapNoteSignerState();
  round.signer.binding = note.terms.binding;
  round.signer.noteIndex = note.terms.noteIndex;
  round.signer.noteKey = note.key;
  round.signer.ourNonce = blank;
  round.signer.peerNonce = blank;
  std::memset(&round.signer.ourProof, 0, sizeof(round.signer.ourProof));
  round.encryptedNonceSecret.clear();
  std::memset(&round.ourResponse, 0, sizeof(round.ourResponse));
  std::memset(&round.peerResponse, 0, sizeof(round.peerResponse));
  round.peerResponseReceived = false;
}

bool noteEscrowToJson(const NoteEscrowRecord& record, const NonceSecretPacker& pack, Common::JsonValue& out) {
  if (record.notes.empty()) return false;
  out = Common::JsonValue(Common::JsonValue::OBJECT);
  out.insert("format", static_cast<int64_t>(static_cast<uint8_t>(record.format)));
  out.insert("oneClaimPerNote", flagOf(true));
  out.insert("feeNotes", flagOf(true));
  out.insert("feeFundingTxHash", hexOf(record.feeFundingTxHash));
  out.insert("feeFundingIntentHeight", static_cast<int64_t>(record.feeFundingIntentHeight));
  out.insert("fundingTxHash", hexOf(record.fundingTxHash));
  out.insert("refundHeight", static_cast<int64_t>(record.refundHeight));
  out.insert("refundScheme", static_cast<int64_t>(record.refundScheme));
  out.insert("refundKey", hexOf(record.refundKey));
  out.insert("payoutAddress", record.payoutAddress);
  out.insert("claimFeeFloors", amountsToJson(record.claimFeeFloors));
  out.insert("refundPayoutAddress", record.refundPayoutAddress);
  out.insert("refundFeeFloors", amountsToJson(record.refundFeeFloors));
  out.insert("fundingIntentHeight", static_cast<int64_t>(record.fundingIntentHeight));
  out.insert("claimRingHeight", static_cast<int64_t>(record.claimRingHeight));
  out.insert("fundingBlockHash", record.fundingBlockHash);
  out.insert("ctrLockIntended", flagOf(record.ctrLockIntended));
  out.insert("abandoned", flagOf(record.abandoned));
  out.insert("cooperativeRefundRequested", flagOf(record.cooperativeRefundRequested));
  out.insert("cooperativeRefundSettled", flagOf(record.cooperativeRefundSettled));
  Common::JsonValue superseded(Common::JsonValue::ARRAY);
  for (const std::string& txId : record.supersededRefundTxIds) superseded.pushBack(Common::JsonValue(txId));
  out.insert("supersededRefundTxIds", superseded);
  Common::JsonValue notes(Common::JsonValue::ARRAY);
  for (const NoteEscrowNote& entry : record.notes) {
    std::string encryptedHex;
    std::string encryptedRefundHex;
    if (!packRound(entry, pack, encryptedHex) || !packRound(entry.refundRound, pack, encryptedRefundHex)) return false;
    notes.pushBack(noteToJson(entry, encryptedHex, encryptedRefundHex));
  }
  out.insert("notes", notes);
  return true;
}

bool noteEscrowFromJson(const Common::JsonValue& in, NoteEscrowRecord& record) {
  if (!in.isObject() || !in.contains("format") || !in("format").isInteger() || !in.contains("notes") ||
      !in("notes").isArray())
    return false;
  const int64_t format = in("format").getInteger();
  if (format < 0 || format > 2) return false;
  record.format = static_cast<EscrowFormat>(static_cast<uint8_t>(format));
  if (!readPod(in, "fundingTxHash", record.fundingTxHash) || !readUint32(in, "refundHeight", record.refundHeight) ||
      !readSignatureScheme(in, "refundScheme", record.refundScheme) || !readPod(in, "refundKey", record.refundKey))
    return false;
  if (!in.contains("payoutAddress") || !in("payoutAddress").isString()) return false;
  record.payoutAddress = in("payoutAddress").getString();
  if (in("notes").size() > MAX_ESCROW_RECORD_NOTES) return false;
  if (!feeTableFromJson(in, "claimFeeFloors", record.claimFeeFloors) ||
      !feeTableFromJson(in, "refundFeeFloors", record.refundFeeFloors) || !in.contains("refundPayoutAddress") ||
      !in("refundPayoutAddress").isString())
    return false;
  record.refundPayoutAddress = in("refundPayoutAddress").getString();
  if (!readUint32(in, "claimRingHeight", record.claimRingHeight) ||
      !readUint32(in, "fundingIntentHeight", record.fundingIntentHeight) ||
      !in.contains("fundingBlockHash") || !in("fundingBlockHash").isString() ||
      !readPod(in, "feeFundingTxHash", record.feeFundingTxHash) ||
      !readUint32(in, "feeFundingIntentHeight", record.feeFundingIntentHeight) || !readFlag(in, "ctrLockIntended", record.ctrLockIntended) ||
      !readFlag(in, "abandoned", record.abandoned) ||
      !readFlag(in, "cooperativeRefundRequested", record.cooperativeRefundRequested) ||
      !readFlag(in, "cooperativeRefundSettled", record.cooperativeRefundSettled) ||
      !in.contains("supersededRefundTxIds") || !in("supersededRefundTxIds").isArray())
    return false;
  record.supersededRefundTxIds.clear();
  for (size_t i = 0; i < in("supersededRefundTxIds").size(); ++i) {
    if (!in("supersededRefundTxIds")[i].isString()) return false;
    record.supersededRefundTxIds.push_back(in("supersededRefundTxIds")[i].getString());
  }
  record.fundingBlockHash = in("fundingBlockHash").getString();
  record.notes.clear();
  for (size_t i = 0; i < in("notes").size(); ++i) {
    NoteEscrowNote entry;
    if (!noteFromJson(in("notes")[i], entry)) return false;
    record.notes.push_back(entry);
  }
  return !record.notes.empty();
}

size_t restoreNoteEscrowSecrets(NoteEscrowRecord& record, const NonceSecretUnpacker& unpack) {
  bool claimRestarts = false;
  bool refundRestarts = false;
  for (NoteEscrowNote& entry : record.notes) {
    claimRestarts = !unpackRound(entry, unpack) || claimRestarts;
    refundRestarts = !unpackRound(entry.refundRound, unpack) || refundRestarts;
  }
  if (claimRestarts) {
    for (NoteEscrowNote& entry : record.notes) restartSigningSession(entry.note, entry);
    record.claimFeeFloors.clear();
  }
  if (refundRestarts) {
    for (NoteEscrowNote& entry : record.notes) restartSigningSession(entry.note, entry.refundRound);
    record.refundFeeFloors.clear();
  }
  return (claimRestarts ? record.notes.size() : 0) + (refundRestarts ? record.notes.size() : 0);
}

}  // namespace XfgSwap
