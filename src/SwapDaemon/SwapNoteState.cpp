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

#include <limits>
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
      !readPod(in, "peerHashedPoint", state.peerNonce.hashedPoint) || !readFlag(in, "prepared", state.prepared) ||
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

Common::JsonValue noteToJson(const NoteEscrowNote& entry, const std::string& encryptedNonceHex) {
  Common::JsonValue out(Common::JsonValue::OBJECT);
  const SwapNote& note = entry.note;
  out.insert("partyAKey", hexOf(note.terms.partyAKey));
  out.insert("partyBKey", hexOf(note.terms.partyBKey));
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
  out.insert("peerImagesAccepted", flagOf(entry.peerImagesAccepted));
  out.insert("ring", ringToJson(entry.ring));
  out.insert("ringAgreed", flagOf(entry.ringAgreed));
  out.insert("signer", signerToJson(entry.signer, encryptedNonceHex));
  out.insert("ourResponse", hexOf(entry.ourResponse));
  out.insert("ourResponseStored", flagOf(entry.ourResponseStored));
  out.insert("ourNonceProof", hexOf(entry.ourNonceProof));
  out.insert("ourNonceProofStored", flagOf(entry.ourNonceProofStored));
  out.insert("peerResponse", hexOf(entry.peerResponse));
  out.insert("peerResponseReceived", flagOf(entry.peerResponseReceived));
  out.insert("claimed", flagOf(entry.claimed));
  out.insert("refunded", flagOf(entry.refunded));
  return out;
}

bool isZeroScalar(const Crypto::EllipticCurveScalar& scalar) {
  const Crypto::EllipticCurveScalar zero{};
  return std::memcmp(&scalar, &zero, sizeof(zero)) == 0;
}

// Records before version 8 wrote neither the nonce proof nor whether the response was kept.
bool readStoredSigningOutputs(const Common::JsonValue& in, NoteEscrowNote& entry) {
  if (!in.contains("ourResponseStored")) {
    entry.ourResponseStored = in.contains("signer") && in("signer").contains("nonceConsumed") &&
                              in("signer")("nonceConsumed").isInteger() &&
                              in("signer")("nonceConsumed").getInteger() != 0 && !isZeroScalar(entry.ourResponse);
    entry.ourNonceProofStored = false;
    return true;
  }
  return readFlag(in, "ourResponseStored", entry.ourResponseStored) &&
         readFlag(in, "ourNonceProofStored", entry.ourNonceProofStored) &&
         readPod(in, "ourNonceProof", entry.ourNonceProof);
}

bool noteFromJson(const Common::JsonValue& in, NoteEscrowNote& entry) {
  if (!in.isObject()) return false;
  SwapNote& note = entry.note;
  uint32_t refundHeight = 0;
  if (!readPod(in, "partyAKey", note.terms.partyAKey) || !readPod(in, "partyBKey", note.terms.partyBKey) ||
      !readPod(in, "refundKey", note.terms.refundKey) || !readUint32(in, "refundHeight", refundHeight) ||
      !readPod(in, "binding", note.terms.binding) || !readUint32(in, "noteIndex", note.terms.noteIndex) ||
      !readPod(in, "key", note.key) || !readPod(in, "fundingTxId", note.fundingTxId) ||
      !readUint32(in, "outputIndex", note.outputIndex) || !readUint32(in, "globalIndex", note.globalIndex) ||
      !readPod(in, "partyAImage", note.partyAImage) || !readPod(in, "partyBImage", note.partyBImage) ||
      !readPod(in, "keyImage", note.keyImage) || !readPod(in, "partyAProof", note.partyAProof) ||
      !readPod(in, "partyBProof", note.partyBProof) || !readFlag(in, "imagesKnown", note.imagesKnown) ||
      !readPod(in, "adaptorHashed", entry.adaptorHashed) || !readPod(in, "adaptorProof", entry.adaptorProof) ||
      !readFlag(in, "adaptorKnown", entry.adaptorKnown) || !readFlag(in, "peerImagesAccepted", entry.peerImagesAccepted) || !readFlag(in, "ringAgreed", entry.ringAgreed) ||
      !readPod(in, "ourResponse", entry.ourResponse) || !readStoredSigningOutputs(in, entry) ||
      !readPod(in, "peerResponse", entry.peerResponse) ||
      !readFlag(in, "peerResponseReceived", entry.peerResponseReceived) || !readFlag(in, "claimed", entry.claimed) ||
      !readFlag(in, "refunded", entry.refunded))
    return false;
  note.terms.refundHeight = refundHeight;
  if (!in.contains("amount") || !in("amount").isString()) return false;
  const std::string& amount = in("amount").getString();
  if (amount.empty() || amount.size() > 20 || amount.find_first_not_of("0123456789") != std::string::npos) return false;
  note.terms.amount = std::strtoull(amount.c_str(), nullptr, 10);
  if (std::to_string(note.terms.amount) != amount) return false;
  return in.contains("ring") && ringFromJson(in("ring"), entry.ring) && in.contains("signer") &&
         signerFromJson(in("signer"), entry.signer, entry.encryptedNonceSecret);
}

}  // namespace

EscrowFormat escrowFormatOfLegacyRecord(uint8_t amountProtocolVersion) {
  return amountProtocolVersion >= 2 ? EscrowFormat::SWAP_ESCROW_OUTPUT : EscrowFormat::LEGACY_KEYOUTPUT;
}

bool signingSessionIsSpent(const NoteEscrowNote& note) {
  return note.signer.nonceConsumed && !note.ourResponseStored;
}

void restartSigningSession(NoteEscrowNote& note) {
  Crypto::SwapNoteNonce blank;
  std::memset(&blank, 0, sizeof(blank));
  note.signer = SwapNoteSignerState();
  note.signer.binding = note.note.terms.binding;
  note.signer.noteIndex = note.note.terms.noteIndex;
  note.signer.noteKey = note.note.key;
  note.signer.ourNonce = blank;
  note.signer.peerNonce = blank;
  note.encryptedNonceSecret.clear();
  std::memset(&note.ourResponse, 0, sizeof(note.ourResponse));
  std::memset(&note.peerResponse, 0, sizeof(note.peerResponse));
  note.ourResponseStored = false;
  std::memset(&note.ourNonceProof, 0, sizeof(note.ourNonceProof));
  note.ourNonceProofStored = false;
  note.peerResponseReceived = false;
}

void restartNoteSessions(NoteEscrowRecord& record) {
  for (NoteEscrowNote& entry : record.notes) restartSigningSession(entry);
  record.claimFeeFloors.clear();
  if (record.sessionNumber < UINT32_MAX) ++record.sessionNumber;
}

bool noteEscrowToJson(const NoteEscrowRecord& record, const NonceSecretPacker& pack, Common::JsonValue& out) {
  if (record.notes.empty()) return false;
  out = Common::JsonValue(Common::JsonValue::OBJECT);
  out.insert("format", static_cast<int64_t>(static_cast<uint8_t>(record.format)));
  out.insert("fundingTxHash", hexOf(record.fundingTxHash));
  out.insert("refundHeight", static_cast<int64_t>(record.refundHeight));
  out.insert("refundKey", hexOf(record.refundKey));
  out.insert("payoutAddress", record.payoutAddress);
  out.insert("sessionNumber", static_cast<int64_t>(record.sessionNumber));
  out.insert("fundingAttemptHeight", static_cast<int64_t>(record.fundingAttemptHeight));
  Common::JsonValue floors(Common::JsonValue::ARRAY);
  for (uint64_t floor : record.claimFeeFloors) floors.pushBack(std::to_string(floor));
  out.insert("claimFeeFloors", floors);
  Common::JsonValue spends(Common::JsonValue::ARRAY);
  for (const NoteSpend& spend : record.spends) {
    Common::JsonValue entry(Common::JsonValue::OBJECT);
    entry.insert("txHex", spend.txHex);
    entry.insert("txId", spend.txId);
    entry.insert("sendHeight", static_cast<Common::JsonValue::Integer>(spend.sendHeight));
    spends.pushBack(entry);
  }
  out.insert("spends", spends);
  Common::JsonValue notes(Common::JsonValue::ARRAY);
  for (const NoteEscrowNote& entry : record.notes) {
    std::string encryptedHex;
    if (entry.signer.prepared && !entry.signer.nonceConsumed) {
      if (!pack(entry.signer.ourNonce.secret, encryptedHex)) return false;
    }
    notes.pushBack(noteToJson(entry, encryptedHex));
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
      !readPod(in, "refundKey", record.refundKey))
    return false;
  if (!in.contains("payoutAddress") || !in("payoutAddress").isString()) return false;
  record.payoutAddress = in("payoutAddress").getString();
  if (in("notes").size() > MAX_SWAP_NOTES) return false;
  record.sessionNumber = 1;
  if (in.contains("sessionNumber") &&
      (!readUint32(in, "sessionNumber", record.sessionNumber) || record.sessionNumber == 0))
    return false;
  record.fundingAttemptHeight = 0;
  if (in.contains("fundingAttemptHeight") && !readUint32(in, "fundingAttemptHeight", record.fundingAttemptHeight))
    return false;
  record.claimFeeFloors.clear();
  if (!in.contains("claimFeeFloors") || !in("claimFeeFloors").isArray() ||
      (in("claimFeeFloors").size() != 0 && in("claimFeeFloors").size() != CLAIM_FEE_TABLE_SIZE))
    return false;
  for (size_t i = 0; i < in("claimFeeFloors").size(); ++i) {
    if (!in("claimFeeFloors")[i].isString()) return false;
    const std::string& text = in("claimFeeFloors")[i].getString();
    if (text.empty() || text.size() > 20 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    const uint64_t floor = std::strtoull(text.c_str(), nullptr, 10);
    if (std::to_string(floor) != text) return false;
    record.claimFeeFloors.push_back(floor);
  }
  record.spends.clear();
  if (in.contains("spends")) {
    const Common::JsonValue& spends = in("spends");
    if (!spends.isArray() || spends.size() > MAX_SWAP_NOTES) return false;
    for (size_t i = 0; i < spends.size(); ++i) {
      const Common::JsonValue& stored = spends[i];
      if (!stored.isObject() || !stored.contains("txHex") || !stored("txHex").isString() || !stored.contains("txId") ||
          !stored("txId").isString() || !stored.contains("sendHeight") || !stored("sendHeight").isInteger() ||
          stored("sendHeight").getInteger() < 0 ||
          stored("sendHeight").getInteger() > std::numeric_limits<uint32_t>::max())
        return false;
      record.spends.push_back({stored("txHex").getString(), stored("txId").getString(),
                               static_cast<uint32_t>(stored("sendHeight").getInteger())});
    }
  }
  record.notes.clear();
  for (size_t i = 0; i < in("notes").size(); ++i) {
    NoteEscrowNote entry;
    if (!noteFromJson(in("notes")[i], entry)) return false;
    record.notes.push_back(entry);
  }
  return !record.notes.empty();
}

size_t restoreNoteEscrowSecrets(NoteEscrowRecord& record, const NonceSecretUnpacker& unpack) {
  bool restartNeeded = false;
  for (NoteEscrowNote& entry : record.notes) {
    if (signingSessionIsSpent(entry)) {
      restartNeeded = true;
      continue;
    }
    if (!entry.signer.prepared || entry.signer.nonceConsumed) continue;
    if (entry.encryptedNonceSecret.empty() || !unpack(entry.encryptedNonceSecret, entry.signer.ourNonce.secret)) {
      restartNeeded = true;
      continue;
    }
    entry.encryptedNonceSecret.clear();
  }
  if (!restartNeeded) return 0;
  restartNoteSessions(record);
  return record.notes.size();
}

}  // namespace XfgSwap
