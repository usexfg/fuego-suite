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

#include "CryptoNoteConfig.h"
#include "SwapDaemon/SwapFee.h"
#include "crypto/hash.h"

namespace XfgSwap {

namespace {

template <typename T, typename U>
bool sameBytes(const T& a, const U& b) {
  static_assert(sizeof(T) == sizeof(U), "compared types differ in size");
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

}  // namespace

struct NoteSwapSession::ClaimContext {
  std::vector<SwapNote> notes;
  std::vector<SwapNoteRingMembers> rings;
  std::vector<CryptoNote::Transaction> skeletons;
  std::vector<Crypto::Hash> prefixHashes;
  Crypto::EllipticCurvePoint sharedPoint;
};

NoteSwapSession::NoteSwapSession(SwapParams& params, AddressParser parseAddress, Round round)
    : m_params(params), m_parseAddress(std::move(parseAddress)), m_round(round) {}

NoteSigningRound& NoteSwapSession::roundOf(NoteEscrowNote& entry) const {
  return m_round == Round::Claim ? static_cast<NoteSigningRound&>(entry) : entry.refundRound;
}

const NoteSigningRound& NoteSwapSession::roundOf(const NoteEscrowNote& entry) const {
  return m_round == Round::Claim ? static_cast<const NoteSigningRound&>(entry) : entry.refundRound;
}

std::string& NoteSwapSession::payoutAddressOfRound() const {
  return m_round == Round::Claim ? m_params.noteEscrow.payoutAddress : m_params.noteEscrow.refundPayoutAddress;
}

std::vector<uint64_t>& NoteSwapSession::feeFloorsOfRound() const {
  return m_round == Round::Claim ? m_params.noteEscrow.claimFeeFloors : m_params.noteEscrow.refundFeeFloors;
}

bool NoteSwapSession::proposesRings() const {
  return (m_params.role == SwapRole::ALICE) == (m_round == Round::Claim);
}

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
  record.refundScheme = keys.refundScheme;
  record.refundKey = keys.refundKey;
  for (const SwapNote& note : notes) {
    NoteEscrowNote entry;
    entry.note = note;
    entry.fee = !sameBytes(note.terms.binding, keys.binding);
    for (NoteSigningRound* round : {static_cast<NoteSigningRound*>(&entry), &entry.refundRound}) {
      restartSigningSession(note, *round);
    }
    record.notes.push_back(entry);
  }
  m_params.escrowFormat = EscrowFormat::NOTE_SPLIT;
}

std::vector<SwapNote> NoteSwapSession::feeNotesOfSwap(const SwapNoteKeys& keys) const {
  SwapNoteKeys feeKeys = keys;
  feeKeys.binding = swapFeeNoteBinding(keys.binding);
  std::vector<uint64_t> amounts;
  std::vector<SwapNote> notes;
  if (planSwapFeeNotes(swapProtocolFee(m_params.xfgAmount), CryptoNote::parameters::MINIMUM_FEE_8KH, amounts))
    deriveSwapNotes(feeKeys, amounts, notes);
  return notes;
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
  std::vector<uint64_t> amounts;
  std::vector<SwapNote> notes;
  if (!derived || !planSwapNotes(m_params.xfgAmount, amounts) || !deriveSwapNotes(keys, amounts, notes)) return false;
  const std::vector<SwapNote> feeNotes = feeNotesOfSwap(keys);
  if (feeNotes.empty()) return false;
  std::vector<SwapNote> all = notes;
  all.insert(all.end(), feeNotes.begin(), feeNotes.end());
  adoptNotes(all, keys);
  terms = MsgNoteTerms();
  terms.refundScheme = keys.refundScheme;
  terms.refundKey = keys.refundKey;
  terms.refundHeight = refundHeight;
  terms.amounts = amounts;
  for (const SwapNote& note : notes) terms.noteKeys.push_back(note.key);
  return true;
}

std::vector<std::pair<std::string, uint64_t>> NoteSwapSession::fundingDestinations(bool feeNotes) const {
  std::vector<std::pair<std::string, uint64_t>> destinations;
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) {
    if (entry.fee == feeNotes) destinations.emplace_back(Common::podToHex(entry.note.key), entry.note.terms.amount);
  }
  return destinations;
}

std::string NoteSwapSession::acceptTerms(const MsgNoteTerms& terms, uint64_t earliestRefundHeight,
                                         uint32_t currentHeight) {
  if (m_params.role != SwapRole::ALICE) return "only the claimer accepts note terms";
  if (!m_params.noteEscrow.notes.empty()) return "note terms were already accepted";
  SwapNoteOffer offer;
  offer.keys.binding = binding();
  offer.keys.partyAKey = m_params.ourSwapPubKey;
  offer.keys.partyBKey = m_params.peerSwapPubKey;
  offer.keys.refundScheme = terms.refundScheme;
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
  const std::vector<SwapNote> feeNotes = feeNotesOfSwap(offer.keys);
  if (feeNotes.empty()) return "the fee notes cannot be derived";
  notes.insert(notes.end(), feeNotes.begin(), feeNotes.end());
  adoptNotes(notes, offer.keys);
  return "";
}

bool NoteSwapSession::recordFunding(const Crypto::Hash& fundingTxHash, const std::vector<NoteFundingOutput>& outputs,
                                    bool feeNotes) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  std::vector<size_t> group;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    if (record.notes[i].fee == feeNotes) group.push_back(i);
  }
  if (group.empty() || outputs.size() != group.size()) return false;
  std::vector<NoteFundingOutput> matched(group.size());
  std::vector<bool> used(outputs.size(), false);
  for (size_t i = 0; i < group.size(); ++i) {
    const SwapNote& note = record.notes[group[i]].note;
    bool found = false;
    for (size_t j = 0; j < outputs.size() && !found; ++j) {
      if (!used[j] && sameBytes(outputs[j].key, note.key) && outputs[j].amount == note.terms.amount) {
        matched[i] = outputs[j];
        used[j] = true;
        found = true;
      }
    }
    if (!found) return false;
  }
  (feeNotes ? record.feeFundingTxHash : record.fundingTxHash) = fundingTxHash;
  for (size_t i = 0; i < group.size(); ++i) {
    SwapNote& note = record.notes[group[i]].note;
    note.fundingTxId = fundingTxHash;
    note.outputIndex = matched[i].outputIndex;
    note.globalIndex = matched[i].globalIndex;
  }
  return true;
}

bool NoteSwapSession::anyCommitmentExists() const {
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) {
    if (roundOf(entry).signer.prepared || roundOf(entry).signer.peerCommitmentKnown) return true;
  }
  return false;
}

void NoteSwapSession::restartAllSessions() {
  for (NoteEscrowNote& entry : m_params.noteEscrow.notes) restartSigningSession(entry.note, roundOf(entry));
  feeFloorsOfRound().clear();
}

void NoteSwapSession::fixMinimumFee(const MinimumFee& minimumFee) {
  std::vector<uint64_t>& floors = feeFloorsOfRound();
  if (!floors.empty()) return;
  for (size_t outputs = 1; outputs <= CLAIM_FEE_TABLE_SIZE; ++outputs) floors.push_back(minimumFee(outputs));
}

MinimumFee NoteSwapSession::fixedMinimumFee() const {
  const std::vector<uint64_t> floors = feeFloorsOfRound();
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
  for (const NoteEscrowNote& entry : record.notes) {
    if (entry.peerImagesAccepted) return "key images were already accepted";
  }
  const Crypto::SwapNoteRole peerRole =
      ourRole() == Crypto::SwapNoteRole::PartyA ? Crypto::SwapNoteRole::PartyB : Crypto::SwapNoteRole::PartyA;
  const bool peerSendsAdaptors = peerRole == Crypto::SwapNoteRole::PartyB;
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
  if (!proposesRings() || rings.size() != record.notes.size() || !allImagesKnown() ||
      !m_parseAddress(payoutAddress, parsed))
    return false;
  for (size_t i = 0; i < rings.size(); ++i) {
    if (!ringMembersAreSound(rings[i], record.notes[i].note, minimumRingSize)) return false;
  }
  if (allPeerPresigsAccepted()) return false;
  if (anyCommitmentExists()) restartAllSessions();
  message = MsgNoteRings();
  for (size_t i = 0; i < rings.size(); ++i) {
    roundOf(record.notes[i]).ring = rings[i];
    roundOf(record.notes[i]).ringAgreed = true;
    message.globalIndices.push_back(rings[i].globalIndices);
    message.ringKeys.push_back(rings[i].keys);
    message.realIndices.push_back(static_cast<uint32_t>(rings[i].realIndex));
  }
  payoutAddressOfRound() = payoutAddress;
  message.payoutAddress = payoutAddress;
  return true;
}

std::string NoteSwapSession::acceptRings(const MsgNoteRings& message, size_t minimumRingSize) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  CryptoNote::AccountPublicAddress parsed;
  if (proposesRings()) return "the proposer of the rings does not accept them";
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
  if (allPeerPresigsAccepted()) return "the peer's presignatures are held; the rings cannot change";
  if (anyCommitmentExists()) restartAllSessions();
  for (size_t i = 0; i < rings.size(); ++i) {
    roundOf(record.notes[i]).ring = rings[i];
    roundOf(record.notes[i]).ringAgreed = true;
  }
  payoutAddressOfRound() = message.payoutAddress;
  return "";
}

bool NoteSwapSession::ringsAgreed() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || payoutAddressOfRound().empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!roundOf(entry).ringAgreed) return false;
  }
  return true;
}

bool NoteSwapSession::makeNonceCommit(MsgNoteNonceCommit& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || !ringsAgreed()) return false;
  message = MsgNoteNonceCommit();
  for (NoteEscrowNote& entry : record.notes) {
    NoteSigningRound& round = roundOf(entry);
    SwapNoteSigner signer(round.signer);
    if (!round.signer.prepared && !signer.prepare()) return false;
    round.signer = signer.state();
    message.commitments.push_back(round.signer.ourCommitment);
  }
  return true;
}

std::string NoteSwapSession::acceptNonceCommit(const MsgNoteNonceCommit& message, bool& restarted) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  restarted = false;
  if (record.notes.empty() || message.commitments.size() != record.notes.size()) return "commitments do not match the notes";
  bool differs = false;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    const SwapNoteSignerState& state = roundOf(record.notes[i]).signer;
    differs = differs || (state.peerCommitmentKnown && !sameBytes(state.peerCommitment, message.commitments[i]));
  }
  if (differs) {
    if (allPeerPresigsAccepted()) return "the peer's presignatures are held; the session cannot restart";
    restartAllSessions();
    restarted = true;
  }
  std::vector<SwapNoteSignerState> updated;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    SwapNoteSigner signer(roundOf(record.notes[i]).signer);
    if (!signer.acceptPeerCommitment(message.commitments[i])) return "a commitment differs from the one already received";
    updated.push_back(signer.state());
  }
  for (size_t i = 0; i < record.notes.size(); ++i) roundOf(record.notes[i]).signer = updated[i];
  return "";
}

bool NoteSwapSession::makeNonceReveal(MsgNoteNonceReveal& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  message = MsgNoteNonceReveal();
  std::vector<SwapNoteSignerState> updated;
  for (const NoteEscrowNote& entry : record.notes) {
    SwapNoteSigner signer(roundOf(entry).signer);
    Crypto::SwapNoteNonce revealed;
    Crypto::DLEQProof knowledgeProof;
    if (!signer.revealNonce(ourRole(), revealed, knowledgeProof)) return false;
    message.points.push_back(revealed.point);
    message.hashedPoints.push_back(revealed.hashedPoint);
    message.proofs.push_back(knowledgeProof);
    updated.push_back(signer.state());
  }
  for (size_t i = 0; i < record.notes.size(); ++i) roundOf(record.notes[i]).signer = updated[i];
  return true;
}

std::string NoteSwapSession::acceptNonceReveal(const MsgNoteNonceReveal& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty() || message.points.size() != record.notes.size() ||
      message.hashedPoints.size() != record.notes.size() || message.proofs.size() != record.notes.size())
    return "nonces do not match the notes";
  const Crypto::SwapNoteRole peerRole =
      ourRole() == Crypto::SwapNoteRole::PartyA ? Crypto::SwapNoteRole::PartyB : Crypto::SwapNoteRole::PartyA;
  std::vector<SwapNoteSignerState> updated;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    SwapNoteSigner signer(roundOf(record.notes[i]).signer);
    if (!signer.acceptPeerNonce(peerRole, message.points[i], message.hashedPoints[i], message.proofs[i]))
      return "a revealed nonce does not match its commitment or carries no proof of knowledge";
    updated.push_back(signer.state());
  }
  for (size_t i = 0; i < record.notes.size(); ++i) roundOf(record.notes[i]).signer = updated[i];
  return "";
}

bool NoteSwapSession::allNoncesAccepted() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!roundOf(entry).signer.peerNonceAccepted) return false;
  }
  return true;
}

bool NoteSwapSession::buildClaimContext(ClaimContext& context) const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  SwapPayout payout;
  if (!ringsAgreed() || !allImagesKnown() || !m_parseAddress(payoutAddressOfRound(), payout.address)) return false;
  if (!Crypto::swapNoteSharedPoint(m_params.ourSwapSecKey, m_params.peerSwapPubKey, context.sharedPoint)) return false;
  std::vector<SwapNote> feeNotes;
  std::vector<SwapNoteRingMembers> feeRings;
  for (const NoteEscrowNote& entry : record.notes) {
    context.notes.push_back(entry.note);
    context.rings.push_back(roundOf(entry).ring);
    if (entry.fee) {
      feeNotes.push_back(entry.note);
      feeRings.push_back(roundOf(entry).ring);
    }
  }
  const auto payoutKey = [&](const Crypto::Hash& noteBinding, uint32_t noteIndex, const std::vector<SwapNote>& spent,
                             const std::vector<SwapNoteRingMembers>& rings) {
    return swapClaimTxKey(m_params.ourSwapSecKey, m_params.peerSwapPubKey, noteBinding, payout.address, noteIndex,
                          spent, rings, payout.txKey);
  };
  CryptoNote::Transaction feeSkeleton;
  Crypto::Hash feePrefix;
  if (!feeNotes.empty()) {
    bool built = false;
    if (m_round == Round::Claim) {
      built = buildSwapFeeSkeleton(feeNotes, feeRings, swapProtocolFee(m_params.xfgAmount),
                                   CryptoNote::parameters::MINIMUM_FEE_8KH,
                                   swapFeeTagBinding(context.sharedPoint, binding()), feeSkeleton, feePrefix);
    } else {
      built = payoutKey(feeNotes.front().terms.binding, 0, feeNotes, feeRings) &&
              buildSwapFeeReturnSkeleton(feeNotes, feeRings, payout, fixedMinimumFee(), feeSkeleton, feePrefix);
      OPENSSL_cleanse(&payout.txKey.secretKey, sizeof(payout.txKey.secretKey));
    }
    if (!built) return false;
  }
  for (size_t i = 0; i < record.notes.size(); ++i) {
    const NoteEscrowNote& entry = record.notes[i];
    CryptoNote::Transaction skeleton = feeSkeleton;
    Crypto::Hash prefixHash = feePrefix;
    if (!entry.fee) {
      const bool built =
          payoutKey(entry.note.terms.binding, entry.note.terms.noteIndex, {entry.note}, {context.rings[i]}) &&
          buildSwapClaimSkeleton(entry.note, context.rings[i], payout, fixedMinimumFee(), skeleton, prefixHash);
      OPENSSL_cleanse(&payout.txKey.secretKey, sizeof(payout.txKey.secretKey));
      if (!built) return false;
    }
    context.skeletons.push_back(skeleton);
    context.prefixHashes.push_back(prefixHash);
  }
  return true;
}

bool NoteSwapSession::noteChallenge(const ClaimContext& context, size_t index,
                                    Crypto::SwapNoteRingChallenge& challenge) const {
  const NoteEscrowNote& entry = m_params.noteEscrow.notes[index];
  const NoteSigningRound& round = roundOf(entry);
  if (!round.signer.peerNonceAccepted || !entry.adaptorKnown) return false;
  const SwapNoteSigner signer(round.signer);
  Crypto::SwapNoteRingTerms terms;
  Crypto::PublicKey aggregate;
  Crypto::PublicKey aggregateHashed;
  const bool aggregated =
      m_round == Round::Claim
          ? aggregateNoteNonces(signer.ourPublicNonce(), signer.peerPublicNonce(), m_params.adaptorPoint,
                                entry.adaptorHashed, aggregate, aggregateHashed)
          : sumNoteNonces(signer.ourPublicNonce(), signer.peerPublicNonce(), aggregate, aggregateHashed);
  return aggregated &&
         makeNoteRingTerms(context.prefixHashes[index], context.rings[index], context.notes[index], context.sharedPoint, aggregate,
                           aggregateHashed, terms) &&
         Crypto::swapNoteRingChallenge(terms, aggregate, aggregateHashed, challenge);
}

bool NoteSwapSession::makePresig(const MinimumFee& minimumFee, MsgNotePresig& message) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  ClaimContext context;
  if (ourRole() == Crypto::SwapNoteRole::PartyB && !allPeerPresigsAccepted()) return false;
  const bool tableIsNew = feeFloorsOfRound().empty();
  fixMinimumFee(minimumFee);
  const auto refuse = [&]() {
    if (tableIsNew) feeFloorsOfRound().clear();
    return false;
  };
  if (!buildClaimContext(context) || !allNoncesAccepted() || signedOurPresig()) return refuse();
  std::vector<Crypto::SwapNoteRingChallenge> challenges(record.notes.size());
  for (size_t i = 0; i < record.notes.size(); ++i) {
    const SwapNoteSignerState& state = roundOf(record.notes[i]).signer;
    if (!state.nonceRevealed || state.nonceConsumed ||
        !noteChallenge(context, i, challenges[i]))
      return refuse();
  }
  message = MsgNotePresig();
  for (size_t i = 0; i < record.notes.size(); ++i) {
    NoteEscrowNote& entry = record.notes[i];
    Crypto::SecretKey partialSecret;
    if (!ourPartialSecretOfNote(ourRole(), m_params.ourSwapSecKey, entry.note, partialSecret)) return false;
    NoteSigningRound& round = roundOf(entry);
    SwapNoteSigner signer(round.signer);
    Crypto::EllipticCurveScalar response;
    const bool signed_ = signer.partialResponse(challenges[i].realChallenge, partialSecret, response);
    OPENSSL_cleanse(&partialSecret, sizeof(partialSecret));
    round.signer = signer.state();
    if (!signed_) return false;
    round.ourResponse = response;
    message.responses.push_back(response);
  }
  return true;
}

bool NoteSwapSession::signedOurPresig() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  for (const NoteEscrowNote& entry : record.notes) {
    if (roundOf(entry).signer.nonceConsumed) return true;
  }
  return false;
}

std::string NoteSwapSession::acceptPresig(const MsgNotePresig& message, const MinimumFee& minimumFee) {
  NoteEscrowRecord& record = m_params.noteEscrow;
  if (message.responses.size() != record.notes.size()) return "responses do not match the notes";
  ClaimContext context;
  const bool tableIsNew = feeFloorsOfRound().empty();
  fixMinimumFee(minimumFee);
  const auto refuse = [&](const char* reason) {
    if (tableIsNew) feeFloorsOfRound().clear();
    return std::string(reason);
  };
  if (!buildClaimContext(context)) return refuse("the claim cannot be built yet");
  const Crypto::SwapNoteRole peerRole =
      ourRole() == Crypto::SwapNoteRole::PartyA ? Crypto::SwapNoteRole::PartyB : Crypto::SwapNoteRole::PartyA;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    Crypto::SwapNoteRingChallenge challenge;
    if (!noteChallenge(context, i, challenge)) return refuse("the nonces are not agreed yet");
    const NoteEscrowNote& entry = record.notes[i];
    Crypto::PublicKey peerPartialPublic;
    if (!partialPublicOfNote(entry.note, peerRole, peerPartialPublic)) return refuse("peer key cannot be derived");
    const Crypto::KeyImage& peerImage =
        peerRole == Crypto::SwapNoteRole::PartyA ? entry.note.partyAImage : entry.note.partyBImage;
    const SwapNoteSigner signer(roundOf(entry).signer);
    if (!Crypto::checkSwapNotePartialResponse(peerPartialPublic, peerImage, entry.note.key, signer.peerPublicNonce(),
                                              challenge.realChallenge, message.responses[i]))
      return refuse("a partial response does not verify");
  }
  for (size_t i = 0; i < record.notes.size(); ++i) {
    roundOf(record.notes[i]).peerResponse = message.responses[i];
    roundOf(record.notes[i]).peerResponseReceived = true;
  }
  return "";
}

bool NoteSwapSession::allPeerPresigsAccepted() const {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  if (record.notes.empty()) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!roundOf(entry).peerResponseReceived) return false;
  }
  return true;
}

bool NoteSwapSession::feeSendHeight(uint32_t secretHeight, uint32_t& height) const {
  Crypto::EllipticCurvePoint sharedPoint;
  if (!Crypto::swapNoteSharedPoint(m_params.ourSwapSecKey, m_params.peerSwapPubKey, sharedPoint)) return false;
  height = swapFeeSendHeight(sharedPoint, binding(), secretHeight, m_params.noteEscrow.refundHeight);
  return true;
}

bool NoteSwapSession::claimTransactions(const Crypto::SecretKey* adaptorSecret,
                                        std::vector<CryptoNote::Transaction>& txs) {
  const NoteEscrowRecord& record = m_params.noteEscrow;
  ClaimContext context;
  if (m_round == Round::CooperativeRefund && adaptorSecret != nullptr) return false;
  if (!allPeerPresigsAccepted() || !signedOurPresig() || !buildClaimContext(context)) return false;
  const bool complete = adaptorSecret != nullptr || m_round == Round::CooperativeRefund;
  std::vector<CryptoNote::Transaction> assembled;
  CryptoNote::Transaction feeTx;
  std::vector<SwapNoteRingMembers> feeRings;
  std::vector<size_t> feePositions;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    Crypto::SwapNoteRingChallenge challenge;
    if (!noteChallenge(context, i, challenge)) return false;
    const NoteSigningRound& round = roundOf(record.notes[i]);
    const bool weAreA = ourRole() == Crypto::SwapNoteRole::PartyA;
    std::vector<Crypto::Signature> signature;
    if (!Crypto::completeSwapNoteRingSignature(challenge, round.ring.realIndex,
                                               weAreA ? round.ourResponse : round.peerResponse,
                                               weAreA ? round.peerResponse : round.ourResponse, adaptorSecret,
                                               signature))
      return false;
    CryptoNote::Transaction tx = context.skeletons[i];
    if (record.notes[i].fee) {
      if (feePositions.empty()) feeTx = tx;
      feeTx.signatures.resize(feeTx.inputs.size());
      feeTx.signatures.at(feeRings.size()) = signature;
      feeRings.push_back(context.rings[i]);
      feePositions.push_back(i);
    } else if (!attachNoteRingSignature(tx, context.rings[i], signature) ||
               (complete && !swapClaimVerifies(tx, context.rings[i]))) {
      return false;
    }
    assembled.push_back(tx);
  }
  if (complete && !feePositions.empty() && !swapFeeNotesVerify(feeTx, feeRings)) return false;
  for (size_t position : feePositions) assembled[position] = feeTx;
  txs = assembled;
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
    if (!entry.spent && noteIsFunded(entry)) notes.push_back(entry.note);
  }
  const bool built = !notes.empty() && buildSwapRefund(notes, refundSecret, payout, minimumFee, tx);
  OPENSSL_cleanse(&refundSecret, sizeof(refundSecret));
  return built;
}

}  // namespace XfgSwap
