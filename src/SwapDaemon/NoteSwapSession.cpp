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

#include "SwapDaemon/NoteSwapSession.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <openssl/crypto.h>

#include "crypto/hash.h"

namespace XfgSwap {

namespace {

template <typename T, typename U>
bool sameBytes(const T& a, const U& b) {
  static_assert(sizeof(T) == sizeof(U), "compared types differ in size");
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

bool sameRings(const NoteEscrowRecord& record, const std::vector<SwapNoteRingMembers>& rings) {
  if (record.notes.size() != rings.size()) return false;
  for (size_t i = 0; i < rings.size(); ++i) {
    const SwapNoteRingMembers& held = record.notes[i].ring;
    if (held.globalIndices != rings[i].globalIndices || held.keys != rings[i].keys || held.realIndex != rings[i].realIndex)
      return false;
  }
  return true;
}

template <typename Item>
bool sameItems(const std::vector<Item>& a, const std::vector<Item>& b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](const Item& x, const Item& y) { return sameBytes(x, y); });
}

bool sameTerms(const MsgNoteTerms& a, const MsgNoteTerms& b) {
  return sameBytes(a.refundKey, b.refundKey) && a.refundHeight == b.refundHeight && a.amounts == b.amounts &&
         sameItems(a.noteKeys, b.noteKeys);
}

bool sameKeyImages(const NoteEscrowRecord& record, Crypto::SwapNoteRole sender, const MsgNoteKeyImages& message) {
  const bool fromFunder = sender == Crypto::SwapNoteRole::PartyB;
  std::vector<Crypto::KeyImage> images;
  std::vector<Crypto::PublicKey> adaptors;
  for (const NoteEscrowNote& entry : record.notes) {
    images.push_back(fromFunder ? entry.note.partyBImage : entry.note.partyAImage);
    if (fromFunder) adaptors.push_back(entry.adaptorHashed);
  }
  return sameItems(images, message.images) && sameItems(adaptors, message.adaptorHashed);
}

}  // namespace

struct NoteSwapSession::SpendContext {
  std::vector<size_t> noteIndexes;
  std::vector<SwapNote> notes;
  std::vector<SwapNoteRingMembers> rings;
  CryptoNote::Transaction skeleton;
  Crypto::Hash prefixHash;
  Crypto::EllipticCurvePoint sharedPoint;
};

NoteSwapSession::NoteSwapSession(SwapParams& params, AddressParser parseAddress)
    : m_params(params), m_parseAddress(std::move(parseAddress)) {}

Crypto::SwapNoteRole NoteSwapSession::ourRole() const {
  return m_params.role == SwapRole::ALICE ? Crypto::SwapNoteRole::PartyA : Crypto::SwapNoteRole::PartyB;
}

Crypto::Hash NoteSwapSession::binding() const {
  Crypto::Hash swapHash;
  Crypto::cn_fast_hash(m_params.swapId.data(), m_params.swapId.size(), swapHash);
  return swapNoteBinding(swapHash);
}

void NoteSwapSession::adoptNotes(const std::vector<SwapNote>& notes, const SwapNoteKeys& keys) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  record = NoteEscrowRecord();
  record.format = EscrowFormat::NOTE_SPLIT;
  record.refundHeight = keys.refundHeight;
  record.refundKey = keys.refundKey;
  for (const SwapNote& note : notes) {
    NoteEscrowNote entry;
    entry.note = note;
    entry.signer.binding = note.terms.binding;
    entry.signer.noteIndex = note.terms.noteIndex;
    entry.signer.noteKey = note.key;
    record.notes.push_back(entry);
  }
  m_params.escrowFormat = EscrowFormat::NOTE_SPLIT;
}

bool NoteSwapSession::planAsFunder(uint32_t refundHeight, MsgNoteTerms& terms) {
  if (m_params.role != SwapRole::BOB || !m_params.noteEscrow.notes.empty()) return false;
  SwapNoteKeys keys;
  keys.binding = binding();
  keys.partyAKey = m_params.peerSwapPubKey;
  keys.partyBKey = m_params.ourSwapPubKey;
  keys.refundHeight = refundHeight;
  Crypto::Hash swapHash;
  Crypto::cn_fast_hash(m_params.swapId.data(), m_params.swapId.size(), swapHash);
  Crypto::SecretKey refundSecret;
  const bool derived = deriveSwapRefundKey(m_params.ourSwapSecKey, swapHash, refundSecret, keys.refundKey);
  OPENSSL_cleanse(&refundSecret, sizeof(refundSecret));
  SwapNotePlan plan;
  std::vector<SwapNote> notes;
  if (!derived || !planSwapNotes(m_params.xfgAmount, plan)) return false;
  const std::vector<uint64_t> amounts = plan.amounts();
  if (!deriveSwapNotes(keys, amounts, notes)) return false;
  adoptNotes(notes, keys);
  terms = MsgNoteTerms();
  terms.refundKey = keys.refundKey;
  terms.refundHeight = refundHeight;
  terms.amounts = amounts;
  for (const SwapNote& note : notes) terms.noteKeys.push_back(note.key);
  return true;
}

std::vector<std::pair<std::string, uint64_t>> NoteSwapSession::fundingDestinations() const {
  std::vector<std::pair<std::string, uint64_t>> destinations;
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) {
    destinations.emplace_back(Common::podToHex(entry.note.key), entry.note.terms.amount);
  }
  return destinations;
}

std::string NoteSwapSession::acceptTerms(const MsgNoteTerms& terms, uint64_t earliestRefundHeight,
                                         uint32_t currentHeight) {
  if (m_params.role != SwapRole::ALICE) return "only the claimer accepts note terms";
  if (!m_params.noteEscrow.notes.empty()) {
    MsgNoteTerms held;
    return storedTerms(held) && sameTerms(held, terms) ? "" : "note terms differ from the ones already accepted";
  }
  SwapNoteOffer offer;
  offer.keys.binding = binding();
  offer.keys.partyAKey = m_params.ourSwapPubKey;
  offer.keys.partyBKey = m_params.peerSwapPubKey;
  offer.keys.refundKey = terms.refundKey;
  offer.keys.refundHeight = terms.refundHeight;
  offer.amounts = terms.amounts;
  offer.noteKeys = terms.noteKeys;
  SwapNoteAgreement agreement;
  agreement.binding = offer.keys.binding;
  agreement.partyAKey = offer.keys.partyAKey;
  agreement.partyBKey = offer.keys.partyBKey;
  agreement.xfgAmount = m_params.xfgAmount;
  agreement.earliestRefundHeight = static_cast<uint32_t>(earliestRefundHeight);
  agreement.currentHeight = currentHeight;
  const std::string refusal = swapNoteOfferRefusal(offer, agreement);
  if (!refusal.empty()) return refusal;
  std::vector<SwapNote> notes;
  if (!deriveSwapNotes(offer.keys, offer.amounts, notes)) return "note terms cannot be derived";
  adoptNotes(notes, offer.keys);
  return "";
}

bool NoteSwapSession::recordFunding(const Crypto::Hash& fundingTxHash, const std::vector<NoteFundingOutput>& outputs) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || outputs.size() != record.notes.size()) return false;
  std::vector<NoteFundingOutput> matched(record.notes.size());
  std::vector<bool> used(outputs.size(), false);
  for (size_t i = 0; i < record.notes.size(); ++i) {
    bool found = false;
    for (size_t j = 0; j < outputs.size() && !found; ++j) {
      if (!used[j] && sameBytes(outputs[j].key, record.notes[i].note.key) &&
          outputs[j].amount == record.notes[i].note.terms.amount) {
        matched[i] = outputs[j];
        used[j] = true;
        found = true;
      }
    }
    if (!found) return false;
  }
  record.fundingTxHash = fundingTxHash;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    record.notes[i].note.fundingTxId = fundingTxHash;
    record.notes[i].note.outputIndex = matched[i].outputIndex;
    record.notes[i].note.globalIndex = matched[i].globalIndex;
  }
  return true;
}

bool NoteSwapSession::anyCommitmentExists() const {
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) {
    if (entry.signer.prepared || entry.signer.peerCommitmentKnown) return true;
  }
  return false;
}

NoteSwapSession::SessionAge NoteSwapSession::ageOf(uint32_t sessionNumber) const {
  const uint32_t ours = m_params.noteEscrow.sessionNumber;
  if (sessionNumber == ours) return SessionAge::Current;
  return sessionNumber < ours ? SessionAge::Older : SessionAge::Newer;
}

void NoteSwapSession::fixMinimumFee(const MinimumFee& minimumFee) {
  std::vector<uint64_t>& floors = m_params.noteEscrow.claimFeeFloors;
  if (!floors.empty()) return;
  for (size_t outputs = 1; outputs <= CLAIM_FEE_TABLE_SIZE; ++outputs) floors.push_back(minimumFee(outputs));
}

MinimumFee NoteSwapSession::fixedMinimumFee() const {
  const std::vector<uint64_t> floors = m_params.noteEscrow.claimFeeFloors;
  return [floors](size_t outputs) {
    if (outputs == 0 || outputs > floors.size()) return std::numeric_limits<uint64_t>::max();
    return floors[outputs - 1];
  };
}

bool NoteSwapSession::makeKeyImages(MsgNoteKeyImages& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  message = MsgNoteKeyImages();
  const Crypto::SwapNoteRole role = ourRole();
  for (NoteEscrowNote& entry : record.notes) {
    Crypto::SecretKey partialSecret;
    if (!ourPartialSecretOfNote(role, m_params.ourSwapSecKey, entry.note, partialSecret)) return false;
    const bool computed = computeOurNoteImage(entry.note, role, partialSecret);
    OPENSSL_cleanse(&partialSecret, sizeof(partialSecret));
    if (!computed) return false;
    joinNoteKeyImage(entry.note);
    if (role == Crypto::SwapNoteRole::PartyA) {
      message.images.push_back(entry.note.partyAImage);
      message.proofs.push_back(entry.note.partyAProof);
    } else {
      message.images.push_back(entry.note.partyBImage);
      message.proofs.push_back(entry.note.partyBProof);
      Crypto::PublicKey hashed;
      Crypto::DLEQProof proof;
      const Crypto::Hash context = Crypto::swapNoteAdaptorContext(entry.note.terms.binding, entry.note.terms.noteIndex);
      if (!Crypto::generateSwapNoteAdaptor(m_params.adaptorSecret, m_params.adaptorPoint, entry.note.key, context,
                                           hashed, proof))
        return false;
      entry.adaptorHashed = hashed;
      entry.adaptorProof = proof;
      entry.adaptorKnown = true;
      message.adaptorHashed.push_back(hashed);
      message.adaptorProofs.push_back(proof);
    }
  }
  return true;
}

std::string NoteSwapSession::acceptKeyImages(const MsgNoteKeyImages& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || message.images.size() != record.notes.size() ||
      message.proofs.size() != record.notes.size())
    return "key images do not match the notes";
  const Crypto::SwapNoteRole peerRole =
      ourRole() == Crypto::SwapNoteRole::PartyA ? Crypto::SwapNoteRole::PartyB : Crypto::SwapNoteRole::PartyA;
  const bool peerSendsAdaptors = peerRole == Crypto::SwapNoteRole::PartyB;
  if (allPeerImagesAccepted()) {
    return sameKeyImages(record, peerRole, message) ? "" : "key images differ from the ones already accepted";
  }
  if (peerSendsAdaptors && (message.adaptorHashed.size() != record.notes.size() ||
                            message.adaptorProofs.size() != record.notes.size()))
    return "the funder's key images must carry an adaptor for every note";
  if (!peerSendsAdaptors && (!message.adaptorHashed.empty() || !message.adaptorProofs.empty()))
    return "the claimer's key images carry no adaptors";
  std::vector<SwapNote> updated;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    SwapNote note = record.notes[i].note;
    if (peerRole == Crypto::SwapNoteRole::PartyA) {
      note.partyAImage = message.images[i];
      note.partyAProof = message.proofs[i];
    } else {
      note.partyBImage = message.images[i];
      note.partyBProof = message.proofs[i];
    }
    if (!checkPeerNoteImage(note, peerRole)) return "a peer key image does not verify";
    if (peerSendsAdaptors) {
      const Crypto::Hash context = Crypto::swapNoteAdaptorContext(note.terms.binding, note.terms.noteIndex);
      if (!Crypto::checkSwapNoteAdaptor(m_params.adaptorPoint, note.key, message.adaptorHashed[i], context,
                                        message.adaptorProofs[i]))
        return "a note adaptor does not verify";
    }
    updated.push_back(note);
  }
  for (size_t i = 0; i < record.notes.size(); ++i) {
    record.notes[i].note = updated[i];
    if (peerSendsAdaptors) {
      record.notes[i].adaptorHashed = message.adaptorHashed[i];
      record.notes[i].adaptorProof = message.adaptorProofs[i];
      record.notes[i].adaptorKnown = true;
    }
    record.notes[i].peerImagesAccepted = true;
    joinNoteKeyImage(record.notes[i].note);
  }
  return "";
}

bool NoteSwapSession::storedTerms(MsgNoteTerms& message) const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  message = MsgNoteTerms();
  message.refundKey = record.refundKey;
  message.refundHeight = record.refundHeight;
  for (const NoteEscrowNote& entry : record.notes) {
    message.amounts.push_back(entry.note.terms.amount);
    message.noteKeys.push_back(entry.note.key);
  }
  return true;
}

bool NoteSwapSession::storedKeyImages(MsgNoteKeyImages& message) const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  const bool weAreFunder = ourRole() == Crypto::SwapNoteRole::PartyB;
  static const Crypto::KeyImage noImage{};
  if (record.notes.empty()) return false;
  message = MsgNoteKeyImages();
  for (const NoteEscrowNote& entry : record.notes) {
    const Crypto::KeyImage& image = weAreFunder ? entry.note.partyBImage : entry.note.partyAImage;
    if (sameBytes(image, noImage)) return false;
    message.images.push_back(image);
    message.proofs.push_back(weAreFunder ? entry.note.partyBProof : entry.note.partyAProof);
    if (!weAreFunder) continue;
    message.adaptorHashed.push_back(entry.adaptorHashed);
    message.adaptorProofs.push_back(entry.adaptorProof);
  }
  return true;
}

bool NoteSwapSession::storedRings(MsgNoteRings& message) const {
  if (!ringsAgreed()) return false;
  message = MsgNoteRings();
  message.payoutAddress = m_params.noteEscrow.payoutAddress;
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) {
    message.globalIndices.push_back(entry.ring.globalIndices);
    message.ringKeys.push_back(entry.ring.keys);
    message.realIndices.push_back(static_cast<uint32_t>(entry.ring.realIndex));
  }
  return true;
}

bool NoteSwapSession::everyNote(bool (*holds)(const NoteEscrowNote&)) const {
  const std::vector<NoteEscrowNote>& notes = m_params.noteEscrow.notes;
  return !notes.empty() && std::all_of(notes.begin(), notes.end(), holds);
}

bool NoteSwapSession::allPeerImagesAccepted() const {
  return everyNote([](const NoteEscrowNote& entry) { return entry.peerImagesAccepted; });
}

bool NoteSwapSession::allCommitmentsAccepted() const {
  return everyNote([](const NoteEscrowNote& entry) { return entry.signer.peerCommitmentKnown; });
}

bool NoteSwapSession::committed() const {
  return everyNote([](const NoteEscrowNote& entry) { return entry.signer.prepared; });
}

bool NoteSwapSession::nonceRevealed() const {
  return everyNote([](const NoteEscrowNote& entry) { return entry.signer.nonceRevealed && entry.ourNonceProofStored; });
}

bool NoteSwapSession::allImagesKnown() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.note.imagesKnown || !entry.adaptorKnown) return false;
  }
  return true;
}

bool NoteSwapSession::proposeRings(const std::vector<SwapNoteRingMembers>& rings, const std::string& payoutAddress,
                                   size_t minimumRingSize, MsgNoteRings& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  CryptoNote::AccountPublicAddress parsed;
  if (m_params.role != SwapRole::ALICE || rings.size() != record.notes.size() || !allImagesKnown() ||
      !m_parseAddress(payoutAddress, parsed))
    return false;
  for (size_t i = 0; i < rings.size(); ++i) {
    if (!ringMembersAreSound(rings[i], record.notes[i].note, minimumRingSize)) return false;
  }
  if (allPeerPresigsAccepted()) return false;
  if (anyCommitmentExists()) restartNoteSessions(record);
  message = MsgNoteRings();
  for (size_t i = 0; i < rings.size(); ++i) {
    record.notes[i].ring = rings[i];
    record.notes[i].ringAgreed = true;
    message.globalIndices.push_back(rings[i].globalIndices);
    message.ringKeys.push_back(rings[i].keys);
    message.realIndices.push_back(static_cast<uint32_t>(rings[i].realIndex));
  }
  record.payoutAddress = payoutAddress;
  message.payoutAddress = payoutAddress;
  return true;
}

std::string NoteSwapSession::acceptRings(const MsgNoteRings& message, size_t minimumRingSize) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  CryptoNote::AccountPublicAddress parsed;
  if (m_params.role != SwapRole::BOB) return "only the funder accepts rings";
  if (!allImagesKnown()) return "rings arrived before the key images";
  if (message.globalIndices.size() != record.notes.size() || message.ringKeys.size() != record.notes.size() ||
      message.realIndices.size() != record.notes.size())
    return "rings do not match the notes";
  if (!m_parseAddress(message.payoutAddress, parsed)) return "the payout address does not parse";
  std::vector<SwapNoteRingMembers> rings(record.notes.size());
  for (size_t i = 0; i < rings.size(); ++i) {
    rings[i].globalIndices = message.globalIndices[i];
    rings[i].keys = message.ringKeys[i];
    rings[i].realIndex = message.realIndices[i];
    if (!ringMembersAreSound(rings[i], record.notes[i].note, minimumRingSize)) return "a ring is not sound for its note";
  }
  if (ringsAgreed() && sameRings(record, rings) && record.payoutAddress == message.payoutAddress) return "";
  if (allPeerPresigsAccepted()) return "the peer's presignatures are held; the rings cannot change";
  if (anyCommitmentExists()) restartNoteSessions(record);
  for (size_t i = 0; i < rings.size(); ++i) {
    record.notes[i].ring = rings[i];
    record.notes[i].ringAgreed = true;
  }
  record.payoutAddress = message.payoutAddress;
  return "";
}

bool NoteSwapSession::ringsAgreed() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || record.payoutAddress.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.ringAgreed) return false;
  }
  return true;
}

bool NoteSwapSession::makeNonceCommit(MsgNoteNonceCommit& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || !ringsAgreed()) return false;
  message = MsgNoteNonceCommit();
  message.sessionNumber = record.sessionNumber;
  for (NoteEscrowNote& entry : record.notes) {
    SwapNoteSigner signer(entry.signer);
    if (!entry.signer.prepared && !signer.prepare()) return false;
    entry.signer = signer.state();
    message.commitments.push_back(entry.signer.ourCommitment);
  }
  return true;
}

std::string NoteSwapSession::acceptNonceCommit(const MsgNoteNonceCommit& message, bool& restarted) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  restarted = false;
  if (record.notes.empty() || message.commitments.size() != record.notes.size()) return "commitments do not match the notes";
  const SessionAge age = ageOf(message.sessionNumber);
  if (age == SessionAge::Older) return "";
  if (age == SessionAge::Newer) {
    if (message.sessionNumber > MAX_NOTE_SESSION_NUMBER) return "the session number is out of range";
    if (allPeerPresigsAccepted()) return "the peer's presignatures are held; the session cannot restart";
    restartNoteSessions(record);
    record.sessionNumber = message.sessionNumber;
    restarted = true;
  }
  std::vector<SwapNoteSignerState> updated;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    SwapNoteSigner signer(record.notes[i].signer);
    if (!signer.acceptPeerCommitment(message.commitments[i])) return "a commitment differs from the one already received";
    updated.push_back(signer.state());
  }
  for (size_t i = 0; i < record.notes.size(); ++i) record.notes[i].signer = updated[i];
  return "";
}

bool NoteSwapSession::makeNonceReveal(MsgNoteNonceReveal& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  message = MsgNoteNonceReveal();
  message.sessionNumber = record.sessionNumber;
  std::vector<NoteEscrowNote> updated = record.notes;
  for (NoteEscrowNote& entry : updated) {
    if (!entry.signer.nonceRevealed || !entry.ourNonceProofStored) {
      SwapNoteSigner signer(entry.signer);
      Crypto::SwapNoteNonce revealed;
      if (!signer.revealNonce(ourRole(), revealed, entry.ourNonceProof)) return false;
      entry.signer = signer.state();
      entry.ourNonceProofStored = true;
    }
    message.points.push_back(entry.signer.ourNonce.point);
    message.hashedPoints.push_back(entry.signer.ourNonce.hashedPoint);
    message.proofs.push_back(entry.ourNonceProof);
  }
  record.notes = updated;
  return true;
}

std::string NoteSwapSession::acceptNonceReveal(const MsgNoteNonceReveal& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || message.points.size() != record.notes.size() ||
      message.hashedPoints.size() != record.notes.size() || message.proofs.size() != record.notes.size())
    return "nonces do not match the notes";
  const SessionAge age = ageOf(message.sessionNumber);
  if (age == SessionAge::Older) return "";
  if (age == SessionAge::Newer) return "nonces of a session that has no commitment yet";
  const Crypto::SwapNoteRole peerRole =
      ourRole() == Crypto::SwapNoteRole::PartyA ? Crypto::SwapNoteRole::PartyB : Crypto::SwapNoteRole::PartyA;
  if (allNoncesAccepted()) {
    for (size_t i = 0; i < record.notes.size(); ++i) {
      const Crypto::SwapNoteNonce& held = record.notes[i].signer.peerNonce;
      if (!sameBytes(held.point, message.points[i]) || !sameBytes(held.hashedPoint, message.hashedPoints[i]))
        return "a revealed nonce differs from the one already accepted";
    }
    return "";
  }
  std::vector<SwapNoteSignerState> updated;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    SwapNoteSigner signer(record.notes[i].signer);
    if (!signer.acceptPeerNonce(peerRole, message.points[i], message.hashedPoints[i], message.proofs[i]))
      return "a revealed nonce does not match its commitment or carries no proof of knowledge";
    updated.push_back(signer.state());
  }
  for (size_t i = 0; i < record.notes.size(); ++i) record.notes[i].signer = updated[i];
  return "";
}

bool NoteSwapSession::allNoncesAccepted() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.signer.peerNonceAccepted) return false;
  }
  return true;
}

std::vector<std::vector<size_t>> NoteSwapSession::spendGroups() const {
  SwapNotePlan plan;
  if (!planSwapNotes(m_params.xfgAmount, plan)) return {};
  std::vector<uint64_t> held;
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) held.push_back(entry.note.terms.amount);
  if (held != plan.amounts()) return {};
  return plan.spendGroups();
}

size_t NoteSwapSession::groupCount() const { return spendGroups().size(); }

size_t NoteSwapSession::claimCount() const {
  const size_t groups = groupCount();
  return groups == 0 ? 0 : groups - 1;
}

bool NoteSwapSession::buildSpendContext(const std::vector<size_t>& group, uint32_t groupIndex, bool feeGroup,
                                        SpendContext& context) const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (!ringsAgreed() || !allImagesKnown()) return false;
  context.noteIndexes = group;
  for (size_t index : group) {
    context.notes.push_back(record.notes[index].note);
    context.rings.push_back(record.notes[index].ring);
  }
  if (feeGroup) {
    Crypto::Hash swapHash;
    Crypto::cn_fast_hash(m_params.swapId.data(), m_params.swapId.size(), swapHash);
    SwapNotePlan plan;
    if (!planSwapNotes(m_params.xfgAmount, plan) ||
        !buildSwapFeeSkeleton(context.notes, context.rings, plan.protocolFee, swapFeeBinding(swapHash), context.skeleton,
                              context.prefixHash))
      return false;
  } else {
    SwapPayout payout;
    if (!m_parseAddress(record.payoutAddress, payout.address) ||
        !swapClaimTxKey(m_params.ourSwapSecKey, m_params.peerSwapPubKey, record.notes[0].note.terms.binding, groupIndex,
                        payout.address, payout.txKey) ||
        !buildSwapClaimSkeleton(context.notes, context.rings, payout, fixedMinimumFee(), context.skeleton,
                                context.prefixHash))
      return false;
  }
  return Crypto::swapNoteSharedPoint(m_params.ourSwapSecKey, m_params.peerSwapPubKey, context.sharedPoint);
}

bool NoteSwapSession::noteChallenge(const SpendContext& context, size_t position,
                                    Crypto::SwapNoteRingChallenge& challenge) const {
  const NoteEscrowNote& entry = m_params.noteEscrow.notes[context.noteIndexes[position]];
  if (!entry.signer.peerNonceAccepted || !entry.adaptorKnown) return false;
  const SwapNoteSigner signer(entry.signer);
  Crypto::SwapNoteRingTerms terms;
  Crypto::PublicKey aggregate;
  Crypto::PublicKey aggregateHashed;
  return aggregateNoteNonces(signer.ourPublicNonce(), signer.peerPublicNonce(), m_params.adaptorPoint,
                             entry.adaptorHashed, aggregate, aggregateHashed) &&
         makeNoteRingTerms(context.prefixHash, context.rings[position], context.notes[position], context.sharedPoint,
                           aggregate, aggregateHashed, terms) &&
         Crypto::swapNoteRingChallenge(terms, aggregate, aggregateHashed, challenge);
}

// The real challenge of every note, in note order, each taken against the transaction of its group.
bool NoteSwapSession::everyChallenge(std::vector<Crypto::SwapNoteRingChallenge>& challenges) const {
  const std::vector<std::vector<size_t>> groups = spendGroups();
  challenges.assign(m_params.noteEscrow.notes.size(), Crypto::SwapNoteRingChallenge{});
  for (size_t group = 0; group < groups.size(); ++group) {
    SpendContext context;
    if (!buildSpendContext(groups[group], static_cast<uint32_t>(group), group + 1 == groups.size(), context)) return false;
    for (size_t position = 0; position < groups[group].size(); ++position) {
      if (!noteChallenge(context, position, challenges[groups[group][position]])) return false;
    }
  }
  return !groups.empty();
}

bool NoteSwapSession::makePresig(const MinimumFee& minimumFee, MsgNotePresig& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (signedOurPresig()) {
    message = MsgNotePresig();
    message.sessionNumber = record.sessionNumber;
    for (const NoteEscrowNote& entry : record.notes) message.responses.push_back(entry.ourResponse);
    return true;
  }
  if (ourRole() == Crypto::SwapNoteRole::PartyB && !allPeerPresigsAccepted()) return false;
  const bool tableIsNew = record.claimFeeFloors.empty();
  fixMinimumFee(minimumFee);
  const auto refuse = [&]() {
    if (tableIsNew) record.claimFeeFloors.clear();
    return false;
  };
  std::vector<Crypto::SwapNoteRingChallenge> challenges;
  if (!allNoncesAccepted()) return refuse();
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.signer.nonceRevealed || entry.signer.nonceConsumed) return refuse();
  }
  if (!everyChallenge(challenges)) return refuse();
  message = MsgNotePresig();
  message.sessionNumber = record.sessionNumber;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    NoteEscrowNote& entry = record.notes[i];
    Crypto::SecretKey partialSecret;
    if (!ourPartialSecretOfNote(ourRole(), m_params.ourSwapSecKey, entry.note, partialSecret)) return false;
    SwapNoteSigner signer(entry.signer);
    Crypto::EllipticCurveScalar response;
    const bool signed_ = signer.partialResponse(challenges[i].realChallenge, partialSecret, response);
    OPENSSL_cleanse(&partialSecret, sizeof(partialSecret));
    entry.signer = signer.state();
    if (!signed_) return false;
    entry.ourResponse = response;
    entry.ourResponseStored = true;
    message.responses.push_back(response);
  }
  return true;
}

bool NoteSwapSession::signedOurPresig() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.signer.nonceConsumed || !entry.ourResponseStored) return false;
  }
  return true;
}

std::string NoteSwapSession::acceptPresig(const MsgNotePresig& message, const MinimumFee& minimumFee) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (message.responses.size() != record.notes.size()) return "responses do not match the notes";
  const SessionAge age = ageOf(message.sessionNumber);
  if (age == SessionAge::Older) return "";
  if (age == SessionAge::Newer) return "responses of a session that has no commitment yet";
  if (allPeerPresigsAccepted()) {
    for (size_t i = 0; i < record.notes.size(); ++i) {
      if (!sameBytes(record.notes[i].peerResponse, message.responses[i]))
        return "a partial response differs from the one already accepted";
    }
    return "";
  }
  const bool tableIsNew = m_params.noteEscrow.claimFeeFloors.empty();
  fixMinimumFee(minimumFee);
  const auto refuse = [&](const char* reason) {
    if (tableIsNew) m_params.noteEscrow.claimFeeFloors.clear();
    return std::string(reason);
  };
  std::vector<Crypto::SwapNoteRingChallenge> challenges;
  if (!everyChallenge(challenges)) return refuse("the claims cannot be built yet");
  const Crypto::SwapNoteRole peerRole =
      ourRole() == Crypto::SwapNoteRole::PartyA ? Crypto::SwapNoteRole::PartyB : Crypto::SwapNoteRole::PartyA;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    const Crypto::SwapNoteRingChallenge& challenge = challenges[i];
    const NoteEscrowNote& entry = record.notes[i];
    Crypto::PublicKey peerPartialPublic;
    if (!partialPublicOfNote(entry.note, peerRole, peerPartialPublic)) return refuse("peer key cannot be derived");
    const Crypto::KeyImage& peerImage =
        peerRole == Crypto::SwapNoteRole::PartyA ? entry.note.partyAImage : entry.note.partyBImage;
    const SwapNoteSigner signer(entry.signer);
    if (!Crypto::checkSwapNotePartialResponse(peerPartialPublic, peerImage, entry.note.key, signer.peerPublicNonce(),
                                              challenge.realChallenge, message.responses[i]))
      return refuse("a partial response does not verify");
  }
  for (size_t i = 0; i < record.notes.size(); ++i) {
    record.notes[i].peerResponse = message.responses[i];
    record.notes[i].peerResponseReceived = true;
  }
  return "";
}

bool NoteSwapSession::allPeerPresigsAccepted() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.peerResponseReceived) return false;
  }
  return true;
}

bool NoteSwapSession::spendTransaction(size_t group, const Crypto::SecretKey* adaptorSecret,
                                       CryptoNote::Transaction& tx) {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  const std::vector<std::vector<size_t>> groups = spendGroups();
  SpendContext context;
  if (group >= groups.size() || !allPeerPresigsAccepted() || !signedOurPresig() ||
      !buildSpendContext(groups[group], static_cast<uint32_t>(group), group + 1 == groups.size(), context))
    return false;
  std::vector<std::vector<Crypto::Signature>> signatures;
  for (size_t position = 0; position < context.noteIndexes.size(); ++position) {
    Crypto::SwapNoteRingChallenge challenge;
    if (!noteChallenge(context, position, challenge)) return false;
    const NoteEscrowNote& entry = record.notes[context.noteIndexes[position]];
    const bool weAreA = ourRole() == Crypto::SwapNoteRole::PartyA;
    std::vector<Crypto::Signature> signature;
    if (!Crypto::completeSwapNoteRingSignature(challenge, entry.ring.realIndex,
                                               weAreA ? entry.ourResponse : entry.peerResponse,
                                               weAreA ? entry.peerResponse : entry.ourResponse, adaptorSecret, signature))
      return false;
    signatures.push_back(signature);
  }
  CryptoNote::Transaction assembled = context.skeleton;
  if (!attachNoteRingSignatures(assembled, context.rings, signatures)) return false;
  if (adaptorSecret != nullptr && !swapClaimVerifies(assembled, context.rings)) return false;
  tx = assembled;
  return true;
}

bool NoteSwapSession::refundTransaction(const CryptoNote::AccountPublicAddress& payoutAddress,
                                        const MinimumFee& minimumFee, CryptoNote::Transaction& tx) {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (m_params.role != SwapRole::BOB || record.notes.empty() || !allImagesKnown()) return false;
  Crypto::Hash swapHash;
  Crypto::cn_fast_hash(m_params.swapId.data(), m_params.swapId.size(), swapHash);
  Crypto::SecretKey refundSecret;
  Crypto::PublicKey refundPublic;
  if (!deriveSwapRefundKey(m_params.ourSwapSecKey, swapHash, refundSecret, refundPublic)) return false;
  SwapPayout payout;
  payout.address = payoutAddress;
  Crypto::generate_keys(payout.txKey.publicKey, payout.txKey.secretKey);
  std::vector<SwapNote> notes;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.claimed && !entry.refunded) notes.push_back(entry.note);
  }
  const bool built = !notes.empty() && buildSwapRefund(notes, refundSecret, payout, minimumFee, tx);
  OPENSSL_cleanse(&refundSecret, sizeof(refundSecret));
  return built;
}

}  // namespace XfgSwap
