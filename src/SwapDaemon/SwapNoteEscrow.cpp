// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "SwapNoteEscrow.h"

#include <algorithm>
#include <cstring>

#include <openssl/crypto.h>

#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "crypto/crypto-ops.h"
#include "crypto/hash.h"

namespace XfgSwap {

namespace {

using CryptoNote::AssetType;

const char NOTE_BINDING_DOMAIN[] = "fuego-swap-binding-v1";
const char REFUND_KEY_DOMAIN[] = "fuego-swap-refund-key-v1";
const char CLAIM_TXKEY_DOMAIN[] = "fuego-swap-note-claim-txkey-v2";
const char CLAIM_CUT_DOMAIN[] = "fuego-swap-note-claim-cut-v1";

const char FEE_NOTE_DOMAIN[] = "fuego-swap-fee-note-v1";
const char FEE_TAG_DOMAIN[] = "fuego-swap-fee-tag-v1";
const char FEE_DELAY_DOMAIN[] = "fuego-swap-fee-delay-v1";

void append(std::vector<uint8_t>& out, const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  out.insert(out.end(), bytes, bytes + size);
}

uint64_t sumOf(const std::vector<uint64_t>& amounts) {
  uint64_t total = 0;
  for (uint64_t amount : amounts) total += amount;
  return total;
}

bool sameBytes(const void* first, const void* second, size_t size) { return std::memcmp(first, second, size) == 0; }

Crypto::EllipticCurvePoint asPoint(const Crypto::PublicKey& key) {
  Crypto::EllipticCurvePoint point;
  std::memcpy(&point, &key, sizeof(point));
  return point;
}

}  // namespace

uint64_t maxSwapAmount() {
  return MAX_SWAP_NOTES * CryptoNote::noteDenominations(AssetType::XFG).front();
}

bool planSwapNotes(uint64_t xfgAmount, std::vector<uint64_t>& amounts) {
  amounts.clear();
  if (xfgAmount == 0 || xfgAmount > maxSwapAmount() || xfgAmount % SWAP_NOTE_UNIT != 0) return false;
  std::vector<uint64_t> split;
  if (CryptoNote::splitIntoNotes(AssetType::XFG, xfgAmount, split) != 0) return false;
  if (split.empty() || split.size() > MAX_SWAP_NOTES) return false;
  amounts = split;
  return true;
}

Crypto::Hash swapNoteBinding(const Crypto::Hash& swapId) {
  std::vector<uint8_t> preimage;
  append(preimage, NOTE_BINDING_DOMAIN, sizeof(NOTE_BINDING_DOMAIN) - 1);
  append(preimage, &swapId, sizeof(swapId));
  return Crypto::cn_fast_hash(preimage.data(), preimage.size());
}

bool deriveSwapRefundKey(const Crypto::SecretKey& funderSwapSecret, const Crypto::Hash& swapId,
                         Crypto::SecretKey& refundSecret, Crypto::PublicKey& refundPublic) {
  std::vector<uint8_t> preimage;
  append(preimage, REFUND_KEY_DOMAIN, sizeof(REFUND_KEY_DOMAIN) - 1);
  append(preimage, &funderSwapSecret, sizeof(funderSwapSecret));
  append(preimage, &swapId, sizeof(swapId));
  Crypto::EllipticCurveScalar scalar;
  Crypto::hash_to_scalar(preimage.data(), preimage.size(), scalar);
  OPENSSL_cleanse(preimage.data(), preimage.size());
  std::memcpy(&refundSecret, &scalar, sizeof(refundSecret));
  OPENSSL_cleanse(&scalar, sizeof(scalar));
  return Crypto::secret_key_to_public_key(refundSecret, refundPublic);
}

bool deriveSwapNotes(const SwapNoteKeys& keys, const std::vector<uint64_t>& amounts, std::vector<SwapNote>& notes) {
  notes.clear();
  if (amounts.empty() || amounts.size() > MAX_SWAP_NOTES) return false;
  for (size_t i = 0; i < amounts.size(); ++i) {
    SwapNote note;
    note.terms.partyAKey = keys.partyAKey;
    note.terms.partyBKey = keys.partyBKey;
    note.terms.refundScheme = keys.refundScheme;
    note.terms.refundKey = keys.refundKey;
    note.terms.refundHeight = keys.refundHeight;
    note.terms.binding = keys.binding;
    note.terms.noteIndex = static_cast<uint32_t>(i);
    note.terms.amount = amounts[i];
    note.outputIndex = static_cast<uint32_t>(i);
    if (!Crypto::swapNoteKey(note.terms, note.key)) {
      notes.clear();
      return false;
    }
    notes.push_back(note);
  }
  return true;
}

std::string swapNoteOfferRefusal(const SwapNoteOffer& offer, const SwapNoteAgreement& agreement) {
  if (!sameBytes(&offer.keys.binding, &agreement.binding, sizeof(Crypto::Hash))) return "note terms are not bound to this swap";
  if (!sameBytes(&offer.keys.partyAKey, &agreement.partyAKey, sizeof(Crypto::PublicKey))) return "note terms use a different party A key";
  if (!sameBytes(&offer.keys.partyBKey, &agreement.partyBKey, sizeof(Crypto::PublicKey))) return "note terms use a different party B key";
  if (!Crypto::isKnownSignatureScheme(offer.keys.refundScheme)) return "note terms use an unknown refund signature scheme";
  if (!Crypto::isPrimeOrderPoint(offer.keys.partyAKey) || !Crypto::isPrimeOrderPoint(offer.keys.partyBKey) ||
      !Crypto::isPrimeOrderPoint(offer.keys.refundKey)) {
    return "note terms carry a key outside the prime-order subgroup";
  }
  if (sameBytes(&offer.keys.refundKey, &offer.keys.partyAKey, sizeof(Crypto::PublicKey)) ||
      sameBytes(&offer.keys.refundKey, &offer.keys.partyBKey, sizeof(Crypto::PublicKey))) {
    return "refund key repeats a swap key";
  }
  if (offer.keys.refundHeight < agreement.earliestRefundHeight) return "refund height is earlier than the agreed timelock allows";
  if (offer.keys.refundHeight <= agreement.currentHeight) return "refund height is not in the future";
  if (offer.amounts.empty() || offer.amounts.size() > MAX_SWAP_NOTES) return "note count is outside 1..32";
  if (offer.noteKeys.size() != offer.amounts.size()) return "note key count differs from note amount count";
  for (uint64_t amount : offer.amounts) {
    if (!CryptoNote::isCanonicalNote(AssetType::XFG, amount)) return "note amount is not a canonical denomination";
  }
  if (sumOf(offer.amounts) != agreement.xfgAmount) return "note amounts do not add up to the agreed swap amount";
  std::vector<uint64_t> expected;
  if (!planSwapNotes(agreement.xfgAmount, expected) || expected.size() != offer.amounts.size() ||
      !std::equal(expected.begin(), expected.end(), offer.amounts.begin())) {
    return "note amounts are not the agreed split";
  }
  std::vector<SwapNote> derived;
  if (!deriveSwapNotes(offer.keys, offer.amounts, derived)) return "note keys cannot be derived";
  for (size_t i = 0; i < derived.size(); ++i) {
    if (!sameBytes(&derived[i].key, &offer.noteKeys[i], sizeof(Crypto::PublicKey))) return "note key differs from the key the terms derive";
  }
  return std::string();
}

bool partialPublicOfNote(const SwapNote& note, Crypto::SwapNoteRole role, Crypto::PublicKey& partialPublic) {
  if (role == Crypto::SwapNoteRole::PartyA) return Crypto::swapNotePartyAPublic(note.terms, partialPublic);
  partialPublic = note.terms.partyBKey;
  return true;
}

bool ourPartialSecretOfNote(Crypto::SwapNoteRole role, const Crypto::SecretKey& swapSecret, const SwapNote& note,
                            Crypto::SecretKey& partialSecret) {
  if (role == Crypto::SwapNoteRole::PartyB) {
    partialSecret = swapSecret;
    return true;
  }
  Crypto::EllipticCurveScalar tweak;
  if (!Crypto::swapNoteTweak(note.terms, tweak)) return false;
  sc_add(reinterpret_cast<unsigned char*>(&partialSecret), reinterpret_cast<const unsigned char*>(&swapSecret),
         reinterpret_cast<const unsigned char*>(&tweak));
  OPENSSL_cleanse(&tweak, sizeof(tweak));
  return true;
}

bool computeOurNoteImage(SwapNote& note, Crypto::SwapNoteRole role, const Crypto::SecretKey& partialSecret) {
  Crypto::PublicKey partialPublic;
  if (!partialPublicOfNote(note, role, partialPublic)) return false;
  const Crypto::Hash context = Crypto::swapNoteKeyImageContext(note.terms.binding, note.terms.noteIndex, role);
  if (role == Crypto::SwapNoteRole::PartyA) {
    return Crypto::generateSwapNotePartialKeyImage(partialSecret, partialPublic, note.key, context, note.partyAImage,
                                                   note.partyAProof);
  }
  return Crypto::generateSwapNotePartialKeyImage(partialSecret, partialPublic, note.key, context, note.partyBImage,
                                                 note.partyBProof);
}

bool checkPeerNoteImage(const SwapNote& note, Crypto::SwapNoteRole role) {
  Crypto::PublicKey partialPublic;
  if (!partialPublicOfNote(note, role, partialPublic)) return false;
  const Crypto::Hash context = Crypto::swapNoteKeyImageContext(note.terms.binding, note.terms.noteIndex, role);
  if (role == Crypto::SwapNoteRole::PartyA) {
    return Crypto::checkSwapNotePartialKeyImage(partialPublic, note.key, note.partyAImage, context, note.partyAProof);
  }
  return Crypto::checkSwapNotePartialKeyImage(partialPublic, note.key, note.partyBImage, context, note.partyBProof);
}

bool joinNoteKeyImage(SwapNote& note) {
  if (!checkPeerNoteImage(note, Crypto::SwapNoteRole::PartyA) || !checkPeerNoteImage(note, Crypto::SwapNoteRole::PartyB)) {
    return false;
  }
  Crypto::EllipticCurvePoint sum;
  Crypto::EllipticCurvePoint first;
  Crypto::EllipticCurvePoint second;
  std::memcpy(&first, &note.partyAImage, sizeof(first));
  std::memcpy(&second, &note.partyBImage, sizeof(second));
  if (!Crypto::addPoints(first, second, sum)) return false;
  std::memcpy(&note.keyImage, &sum, sizeof(note.keyImage));
  note.imagesKnown = true;
  return true;
}

namespace {

bool isZeroSecret(const Crypto::SecretKey& secret) {
  unsigned char bits = 0;
  for (size_t i = 0; i < sizeof(secret); ++i) bits |= reinterpret_cast<const unsigned char*>(&secret)[i];
  return bits == 0;
}

}  // namespace

SwapNoteSigner::SwapNoteSigner(const Crypto::Hash& binding, uint32_t noteIndex, const Crypto::PublicKey& noteKey) {
  m_state.binding = binding;
  m_state.noteIndex = noteIndex;
  m_state.noteKey = noteKey;
}

SwapNoteSigner::SwapNoteSigner(const SwapNoteSignerState& restored) : m_state(restored) {}

bool SwapNoteSigner::prepare() {
  if (m_state.prepared) return false;
  if (!Crypto::generateSwapNoteNonce(m_state.noteKey, m_state.ourNonce)) return false;
  m_state.ourCommitment = Crypto::swapNoteNonceCommitment(m_state.binding, m_state.noteIndex, m_state.ourNonce.point,
                                                          m_state.ourNonce.hashedPoint);
  m_state.prepared = true;
  return true;
}

bool SwapNoteSigner::acceptPeerCommitment(const Crypto::Hash& commitment) {
  if (m_state.peerCommitmentKnown) return sameBytes(&commitment, &m_state.peerCommitment, sizeof(Crypto::Hash));
  m_state.peerCommitment = commitment;
  m_state.peerCommitmentKnown = true;
  return true;
}

bool SwapNoteSigner::revealNonce(Crypto::SwapNoteRole ourRole, Crypto::SwapNoteNonce& revealed,
                                 Crypto::DLEQProof& knowledgeProof) {
  if (!m_state.prepared || !m_state.peerCommitmentKnown) return false;
  if (m_state.nonceRevealed) {
    revealed = ourPublicNonce();
    knowledgeProof = m_state.ourProof;
    return true;
  }
  if (m_state.nonceConsumed || isZeroSecret(m_state.ourNonce.secret)) return false;
  const Crypto::Hash context = Crypto::swapNoteNonceProofContext(m_state.binding, m_state.noteIndex, ourRole, m_state.ourCommitment);
  if (!Crypto::generateSwapNoteNonceProof(m_state.ourNonce, m_state.noteKey, context, knowledgeProof)) return false;
  revealed = ourPublicNonce();
  m_state.ourProof = knowledgeProof;
  m_state.nonceRevealed = true;
  return true;
}

bool SwapNoteSigner::acceptPeerNonce(Crypto::SwapNoteRole peerRole, const Crypto::PublicKey& point,
                                     const Crypto::PublicKey& hashedPoint, const Crypto::DLEQProof& knowledgeProof) {
  if (!m_state.peerCommitmentKnown || m_state.peerNonceAccepted) return false;
  if (!Crypto::isPrimeOrderPoint(point) || !Crypto::isPrimeOrderPoint(hashedPoint)) return false;
  const Crypto::Hash context = Crypto::swapNoteNonceProofContext(m_state.binding, m_state.noteIndex, peerRole, m_state.peerCommitment);
  if (!Crypto::checkSwapNoteNonceProof(point, hashedPoint, m_state.noteKey, context, knowledgeProof)) return false;
  const Crypto::Hash expected = Crypto::swapNoteNonceCommitment(m_state.binding, m_state.noteIndex, point, hashedPoint);
  if (!sameBytes(&expected, &m_state.peerCommitment, sizeof(Crypto::Hash))) return false;
  m_state.peerNonce.point = point;
  m_state.peerNonce.hashedPoint = hashedPoint;
  m_state.peerNonceAccepted = true;
  return true;
}

bool SwapNoteSigner::partialResponse(const Crypto::EllipticCurveScalar& challenge, const Crypto::SecretKey& partialSecret,
                                     Crypto::EllipticCurveScalar& response) {
  if (!m_state.prepared || !m_state.nonceRevealed || !m_state.peerNonceAccepted || m_state.nonceConsumed) return false;
  if (isZeroSecret(m_state.ourNonce.secret)) return false;
  m_state.nonceConsumed = true;
  const bool signed_ = Crypto::swapNotePartialResponse(m_state.ourNonce.secret, challenge, partialSecret, response);
  Crypto::wipeSwapNoteNonce(m_state.ourNonce);
  return signed_;
}

Crypto::SwapNoteNonce SwapNoteSigner::ourPublicNonce() const {
  Crypto::SwapNoteNonce publicNonce;
  std::memset(&publicNonce.secret, 0, sizeof(publicNonce.secret));
  publicNonce.point = m_state.ourNonce.point;
  publicNonce.hashedPoint = m_state.ourNonce.hashedPoint;
  return publicNonce;
}

Crypto::SwapNoteNonce SwapNoteSigner::peerPublicNonce() const {
  Crypto::SwapNoteNonce publicNonce;
  std::memset(&publicNonce.secret, 0, sizeof(publicNonce.secret));
  publicNonce.point = m_state.peerNonce.point;
  publicNonce.hashedPoint = m_state.peerNonce.hashedPoint;
  return publicNonce;
}

bool sumNoteNonces(const Crypto::SwapNoteNonce& ours, const Crypto::SwapNoteNonce& peers, Crypto::PublicKey& aggregate,
                   Crypto::PublicKey& aggregateHashed) {
  Crypto::EllipticCurvePoint sum;
  Crypto::EllipticCurvePoint hashedSum;
  if (!Crypto::addPoints(asPoint(ours.point), asPoint(peers.point), sum) ||
      !Crypto::addPoints(asPoint(ours.hashedPoint), asPoint(peers.hashedPoint), hashedSum))
    return false;
  std::memcpy(&aggregate, &sum, sizeof(aggregate));
  std::memcpy(&aggregateHashed, &hashedSum, sizeof(aggregateHashed));
  return true;
}

bool aggregateNoteNonces(const Crypto::SwapNoteNonce& ours, const Crypto::SwapNoteNonce& peers,
                         const Crypto::PublicKey& adaptorPoint, const Crypto::PublicKey& hashedAdaptor,
                         Crypto::PublicKey& aggregate, Crypto::PublicKey& aggregateHashed) {
  Crypto::EllipticCurvePoint sum;
  Crypto::EllipticCurvePoint hashedSum;
  if (!Crypto::addPoints(asPoint(ours.point), asPoint(peers.point), sum) ||
      !Crypto::addPoints(sum, asPoint(adaptorPoint), sum) ||
      !Crypto::addPoints(asPoint(ours.hashedPoint), asPoint(peers.hashedPoint), hashedSum) ||
      !Crypto::addPoints(hashedSum, asPoint(hashedAdaptor), hashedSum)) {
    return false;
  }
  std::memcpy(&aggregate, &sum, sizeof(aggregate));
  std::memcpy(&aggregateHashed, &hashedSum, sizeof(aggregateHashed));
  return true;
}

bool ringMembersAreSound(const SwapNoteRingMembers& ring, const SwapNote& note, size_t minimumRingSize) {
  if (ring.keys.size() != ring.globalIndices.size() || ring.keys.size() < minimumRingSize) return false;
  if (ring.keys.size() > CryptoNote::parameters::MAX_TX_MIXIN_SIZE + 1) return false;
  if (ring.realIndex >= ring.keys.size()) return false;
  for (size_t i = 1; i < ring.globalIndices.size(); ++i) {
    if (ring.globalIndices[i] <= ring.globalIndices[i - 1]) return false;
  }
  if (ring.globalIndices[ring.realIndex] != note.globalIndex) return false;
  if (!sameBytes(&ring.keys[ring.realIndex], &note.key, sizeof(Crypto::PublicKey))) return false;
  for (size_t i = 0; i < ring.keys.size(); ++i) {
    if (!Crypto::check_key(ring.keys[i])) return false;
    for (size_t j = 0; j < i; ++j) {
      if (sameBytes(&ring.keys[i], &ring.keys[j], sizeof(Crypto::PublicKey))) return false;
    }
  }
  return true;
}

bool planSwapPayout(uint64_t inputTotal, const MinimumFee& minimumFee, std::vector<uint64_t>& payoutAmounts,
                    size_t otherOutputs) {
  payoutAmounts.clear();
  uint64_t fee = minimumFee(otherOutputs);
  if (inputTotal <= fee) return false;
  uint64_t payout = inputTotal - fee;
  for (size_t round = 0; round < 8; ++round) {
    std::vector<uint64_t> notes;
    CryptoNote::splitIntoNotes(AssetType::XFG, payout, notes);
    const uint64_t paid = sumOf(notes);
    const uint64_t floor = minimumFee(otherOutputs + notes.size());
    if (!notes.empty() && inputTotal - paid >= floor) {
      std::sort(notes.begin(), notes.end());
      payoutAmounts = notes;
      return true;
    }
    if (inputTotal <= floor) return false;
    payout = inputTotal - floor;
  }
  return false;
}

bool noteCanPayItsClaim(uint64_t amount, const MinimumFee& minimumFee) {
  const uint64_t fee = minimumFee(1);
  return amount > fee && amount - fee >= SWAP_NOTE_UNIT;
}

namespace {

uint64_t drawFrom(const Crypto::SecretKey& seed, uint32_t attempt, uint8_t which) {
  std::vector<uint8_t> preimage;
  append(preimage, CLAIM_CUT_DOMAIN, sizeof(CLAIM_CUT_DOMAIN) - 1);
  append(preimage, &seed, sizeof(seed));
  append(preimage, &attempt, sizeof(attempt));
  append(preimage, &which, sizeof(which));
  Crypto::Hash hash = Crypto::cn_fast_hash(preimage.data(), preimage.size());
  uint64_t value = 0;
  std::memcpy(&value, &hash, sizeof(value));
  OPENSSL_cleanse(preimage.data(), preimage.size());
  OPENSSL_cleanse(&hash, sizeof(hash));
  return value;
}

// Payment sizes spread evenly over orders of magnitude, half of them round, in
// integers so that both parties compute the same one.
uint64_t drawPart(const Crypto::SecretKey& seed, uint32_t attempt, uint64_t units) {
  uint64_t decades = 1;
  for (uint64_t bound = 10; bound < units; bound *= 10) ++decades;
  uint64_t low = 1;
  for (uint64_t e = drawFrom(seed, attempt, 0) % decades; e > 0; --e) low *= 10;
  const uint64_t high = std::min<uint64_t>(low * 10, units);
  uint64_t part = low + drawFrom(seed, attempt, 1) % (high - low);
  if (drawFrom(seed, attempt, 2) & 1) {
    uint64_t step = 1;
    while (part / step >= 100) step *= 10;
    part -= part % step;
  }
  return part;
}

}  // namespace

bool planSwapCut(uint64_t inputTotal, const MinimumFee& minimumFee, const Crypto::SecretKey& seed,
                 std::vector<uint64_t>& payoutAmounts) {
  payoutAmounts.clear();
  const uint64_t fee = minimumFee(2);
  const uint64_t units = inputTotal > fee ? (inputTotal - fee) / SWAP_NOTE_UNIT : 0;
  for (uint32_t attempt = 0; units >= 2 && attempt < 64; ++attempt) {
    const uint64_t part = drawPart(seed, attempt, units) * SWAP_NOTE_UNIT;
    std::vector<uint64_t> first;
    if (CryptoNote::splitIntoNotes(AssetType::XFG, part, first) != 0 || first.empty()) continue;
    const size_t firstCount = first.size();
    std::vector<uint64_t> rest;
    if (!planSwapPayout(inputTotal - part, minimumFee, rest, firstCount) || sumOf(rest) == part)
      continue;
    payoutAmounts = first;
    payoutAmounts.insert(payoutAmounts.end(), rest.begin(), rest.end());
    std::sort(payoutAmounts.begin(), payoutAmounts.end());
    return true;
  }
  return planSwapPayout(inputTotal, minimumFee, payoutAmounts);
}

bool swapClaimTxKey(const Crypto::SecretKey& ourSecret, const Crypto::PublicKey& peerPublic, const Crypto::Hash& binding,
                    const CryptoNote::AccountPublicAddress& destination, uint32_t noteIndex,
                    const std::vector<SwapNote>& spent, const std::vector<SwapNoteRingMembers>& rings,
                    CryptoNote::KeyPair& txKey) {
  if (spent.empty() || spent.size() != rings.size()) return false;
  Crypto::KeyDerivation shared;
  if (!Crypto::generate_key_derivation(peerPublic, ourSecret, shared)) return false;
  std::vector<uint8_t> preimage;
  append(preimage, CLAIM_TXKEY_DOMAIN, sizeof(CLAIM_TXKEY_DOMAIN) - 1);
  append(preimage, &shared, sizeof(shared));
  append(preimage, &binding, sizeof(binding));
  append(preimage, &destination.spendPublicKey, sizeof(Crypto::PublicKey));
  append(preimage, &destination.viewPublicKey, sizeof(Crypto::PublicKey));
  append(preimage, &noteIndex, sizeof(noteIndex));
  // A transaction signed again with other ring members gets other output keys;
  // a wallet that saw the first one would refuse to see them twice.
  for (size_t i = 0; i < spent.size(); ++i) {
    const uint32_t members = static_cast<uint32_t>(rings[i].globalIndices.size());
    append(preimage, &members, sizeof(members));
    append(preimage, rings[i].globalIndices.data(), members * sizeof(uint32_t));
    append(preimage, &spent[i].keyImage, sizeof(Crypto::KeyImage));
  }
  Crypto::EllipticCurveScalar scalar;
  Crypto::hash_to_scalar(preimage.data(), preimage.size(), scalar);
  std::memcpy(&txKey.secretKey, &scalar, sizeof(txKey.secretKey));
  const bool derived = Crypto::secret_key_to_public_key(txKey.secretKey, txKey.publicKey);
  OPENSSL_cleanse(preimage.data(), preimage.size());
  OPENSSL_cleanse(&scalar, sizeof(scalar));
  OPENSSL_cleanse(&shared, sizeof(shared));
  return derived;
}

namespace {

bool appendPayoutOutputs(CryptoNote::Transaction& tx, const std::vector<uint64_t>& amounts, const SwapPayout& payout) {
  Crypto::KeyDerivation derivation;
  if (!Crypto::generate_key_derivation(payout.address.viewPublicKey, payout.txKey.secretKey, derivation)) return false;
  for (size_t i = 0; i < amounts.size(); ++i) {
    CryptoNote::KeyOutput target;
    if (!Crypto::derive_public_key(derivation, i, payout.address.spendPublicKey, target.key)) return false;
    CryptoNote::TransactionOutput output;
    output.amount = amounts[i];
    output.target = target;
    tx.outputs.push_back(output);
  }
  return true;
}

bool finishPayoutTransaction(CryptoNote::Transaction& tx, const std::vector<uint64_t>& amounts, const SwapPayout& payout,
                             bool janusFiller) {
  if (!CryptoNote::addTransactionPublicKeyToExtra(tx.extra, payout.txKey.publicKey)) return false;
  if (janusFiller && !CryptoNote::addJanusFillerWhenMissing(tx.extra, payout.txKey.secretKey)) return false;
  return appendPayoutOutputs(tx, amounts, payout);
}

Crypto::Hash prefixHashOf(const CryptoNote::Transaction& tx) {
  Crypto::Hash hash;
  CryptoNote::getObjectHash(*static_cast<const CryptoNote::TransactionPrefix*>(&tx), hash);
  return hash;
}

}  // namespace

bool buildSwapClaimSkeleton(const SwapNote& note, const SwapNoteRingMembers& ring, const SwapPayout& payout,
                            const MinimumFee& minimumFee, CryptoNote::Transaction& tx, Crypto::Hash& prefixHash) {
  if (!note.imagesKnown || !noteCanPayItsClaim(note.terms.amount, minimumFee)) return false;
  tx = CryptoNote::Transaction{};
  tx.version = CryptoNote::TRANSACTION_VERSION_1;
  tx.unlockTime = 0;
  CryptoNote::KeyInput input;
  input.amount = note.terms.amount;
  input.outputIndexes = CryptoNote::absolute_output_offsets_to_relative(ring.globalIndices);
  input.keyImage = note.keyImage;
  tx.inputs.push_back(input);
  std::vector<uint64_t> amounts;
  if (!planSwapCut(note.terms.amount, minimumFee, payout.txKey.secretKey, amounts) ||
      !finishPayoutTransaction(tx, amounts, payout, payout.janusFiller))
    return false;
  tx.signatures.assign(1, std::vector<Crypto::Signature>(ring.keys.size(), Crypto::Signature{}));
  prefixHash = prefixHashOf(tx);
  return true;
}

bool makeNoteRingTerms(const Crypto::Hash& prefixHash, const SwapNoteRingMembers& ring, const SwapNote& note,
                       const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::PublicKey& aggregateNonce,
                       const Crypto::PublicKey& aggregateHashedNonce, Crypto::SwapNoteRingTerms& terms) {
  if (!note.imagesKnown) return false;
  terms.prefixHash = prefixHash;
  terms.ringKeys = ring.keys;
  terms.realIndex = ring.realIndex;
  terms.keyImage = note.keyImage;
  terms.decoySeed = Crypto::swapNoteDecoySeed(sharedPoint, note.terms.binding, note.terms.noteIndex, prefixHash, ring.keys,
                                              aggregateNonce, aggregateHashedNonce);
  return true;
}

bool attachNoteRingSignature(CryptoNote::Transaction& tx, const SwapNoteRingMembers& ring,
                             const std::vector<Crypto::Signature>& signature) {
  if (tx.inputs.size() != 1 || signature.size() != ring.keys.size()) return false;
  tx.signatures.assign(1, signature);
  return true;
}

bool swapClaimVerifies(const CryptoNote::Transaction& tx, const SwapNoteRingMembers& ring) {
  if (tx.inputs.size() != 1 || tx.signatures.size() != 1 || tx.inputs[0].type() != typeid(CryptoNote::KeyInput) ||
      tx.signatures[0].size() != ring.keys.size())
    return false;
  std::vector<const Crypto::PublicKey*> keys;
  for (const Crypto::PublicKey& key : ring.keys) keys.push_back(&key);
  return Crypto::check_ring_signature(prefixHashOf(tx), boost::get<CryptoNote::KeyInput>(tx.inputs[0]).keyImage,
                                      keys.data(), keys.size(), tx.signatures[0].data());
}

bool buildSwapRefund(const std::vector<SwapNote>& notes, const Crypto::SecretKey& refundSecret, const SwapPayout& payout,
                     const MinimumFee& minimumFee, CryptoNote::Transaction& tx) {
  if (notes.empty() || notes.size() > MAX_ESCROW_RECORD_NOTES) return false;
  Crypto::PublicKey refundPublic;
  if (!Crypto::secret_key_to_public_key(refundSecret, refundPublic)) return false;
  tx = CryptoNote::Transaction{};
  tx.version = CryptoNote::TRANSACTION_VERSION_2;
  tx.unlockTime = 0;
  uint64_t inputTotal = 0;
  for (const SwapNote& note : notes) {
    if (!note.imagesKnown || !sameBytes(&note.terms.refundKey, &refundPublic, sizeof(refundPublic))) return false;
    CryptoNote::TransactionInputSwapNoteRefund input;
    input.amount = note.terms.amount;
    input.fundingTxId = note.fundingTxId;
    input.outputIndex = note.outputIndex;
    input.partyAKey = note.terms.partyAKey;
    input.partyBKey = note.terms.partyBKey;
    input.refundScheme = note.terms.refundScheme;
    input.refundKey = note.terms.refundKey;
    input.refundHeight = static_cast<uint32_t>(note.terms.refundHeight);
    input.noteIndex = note.terms.noteIndex;
    input.binding = note.terms.binding;
    input.keyImage = note.keyImage;
    input.partyAKeyImage = note.partyAImage;
    input.partyBKeyImage = note.partyBImage;
    input.partyAProof.challenge = note.partyAProof.challenge;
    input.partyAProof.response = note.partyAProof.response;
    input.partyBProof.challenge = note.partyBProof.challenge;
    input.partyBProof.response = note.partyBProof.response;
    tx.inputs.push_back(input);
    inputTotal += note.terms.amount;
  }
  std::vector<uint64_t> amounts;
  if (!planSwapPayout(inputTotal, minimumFee, amounts) || !finishPayoutTransaction(tx, amounts, payout, false))
    return false;
  const Crypto::Hash prefixHash = prefixHashOf(tx);
  tx.signatures.assign(notes.size(), std::vector<Crypto::Signature>(1));
  for (size_t i = 0; i < notes.size(); ++i) {
    Crypto::generate_signature(prefixHash, refundPublic, refundSecret, tx.signatures[i][0]);
  }
  return true;
}

bool planSwapFeeNotes(uint64_t protocolFee, uint64_t networkFee, std::vector<uint64_t>& amounts) {
  amounts.clear();
  if (protocolFee == 0 || protocolFee > maxSwapAmount() || networkFee > maxSwapAmount()) return false;
  const uint64_t total = (protocolFee + networkFee + SWAP_NOTE_UNIT - 1) / SWAP_NOTE_UNIT * SWAP_NOTE_UNIT;
  return planSwapNotes(total, amounts);
}

Crypto::Hash swapFeeNoteBinding(const Crypto::Hash& binding) {
  std::vector<uint8_t> preimage;
  append(preimage, FEE_NOTE_DOMAIN, sizeof(FEE_NOTE_DOMAIN) - 1);
  append(preimage, &binding, sizeof(binding));
  return Crypto::cn_fast_hash(preimage.data(), preimage.size());
}

namespace {

Crypto::Hash sharedSwapHash(const char* domain, size_t domainSize, const Crypto::EllipticCurvePoint& sharedPoint,
                            const Crypto::Hash& binding) {
  std::vector<uint8_t> preimage;
  append(preimage, domain, domainSize);
  append(preimage, &sharedPoint, sizeof(sharedPoint));
  append(preimage, &binding, sizeof(binding));
  const Crypto::Hash hash = Crypto::cn_fast_hash(preimage.data(), preimage.size());
  OPENSSL_cleanse(preimage.data(), preimage.size());
  return hash;
}

bool feeNoteInputs(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                   CryptoNote::Transaction& tx, uint64_t& total) {
  if (notes.empty() || notes.size() > MAX_SWAP_NOTES || rings.size() != notes.size()) return false;
  tx = CryptoNote::Transaction{};
  tx.version = CryptoNote::TRANSACTION_VERSION_1;
  tx.unlockTime = 0;
  total = 0;
  for (size_t i = 0; i < notes.size(); ++i) {
    if (!notes[i].imagesKnown) return false;
    CryptoNote::KeyInput input;
    input.amount = notes[i].terms.amount;
    input.outputIndexes = CryptoNote::absolute_output_offsets_to_relative(rings[i].globalIndices);
    input.keyImage = notes[i].keyImage;
    tx.inputs.push_back(input);
    total += notes[i].terms.amount;
  }
  return true;
}

void finishFeeNoteSkeleton(const std::vector<SwapNoteRingMembers>& rings, CryptoNote::Transaction& tx,
                           Crypto::Hash& prefixHash) {
  tx.signatures.clear();
  for (const SwapNoteRingMembers& ring : rings) tx.signatures.emplace_back(ring.keys.size(), Crypto::Signature{});
  prefixHash = prefixHashOf(tx);
}

}  // namespace

Crypto::Hash swapFeeTagBinding(const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::Hash& binding) {
  return sharedSwapHash(FEE_TAG_DOMAIN, sizeof(FEE_TAG_DOMAIN) - 1, sharedPoint, binding);
}

uint32_t swapFeeSendHeight(const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::Hash& binding,
                           uint32_t secretHeight, uint32_t refundHeight) {
  const Crypto::Hash draw = sharedSwapHash(FEE_DELAY_DOMAIN, sizeof(FEE_DELAY_DOMAIN) - 1, sharedPoint, binding);
  uint64_t value = 0;
  for (size_t i = 0; i < sizeof(value); ++i) value |= static_cast<uint64_t>(draw.data[i]) << (8 * i);
  const uint32_t delayed = secretHeight + 1 + static_cast<uint32_t>(value % SWAP_FEE_SEND_WINDOW_BLOCKS);
  const uint32_t latest = refundHeight > SWAP_FEE_SEND_MARGIN_BLOCKS ? refundHeight - SWAP_FEE_SEND_MARGIN_BLOCKS : 0;
  return std::max(secretHeight, std::min(delayed, latest));
}

bool buildSwapFeeSkeleton(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                          uint64_t protocolFee, uint64_t networkFee, const Crypto::Hash& tagBinding,
                          CryptoNote::Transaction& tx, Crypto::Hash& prefixHash) {
  uint64_t total = 0;
  if (!feeNoteInputs(notes, rings, tx, total) || protocolFee == 0 || total < protocolFee ||
      total - protocolFee < networkFee || !CryptoNote::addAuntPolFeeToExtra(tx.extra, protocolFee, tagBinding))
    return false;
  finishFeeNoteSkeleton(rings, tx, prefixHash);
  return true;
}

bool buildSwapFeeReturnSkeleton(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                                const SwapPayout& payout, const MinimumFee& minimumFee, CryptoNote::Transaction& tx,
                                Crypto::Hash& prefixHash) {
  uint64_t total = 0;
  std::vector<uint64_t> amounts;
  const MinimumFee floor = [&minimumFee](size_t outputs) { return minimumFee(std::max<size_t>(outputs, 1)); };
  if (!feeNoteInputs(notes, rings, tx, total) || !planSwapPayout(total, floor, amounts) ||
      !finishPayoutTransaction(tx, amounts, payout, payout.janusFiller))
    return false;
  finishFeeNoteSkeleton(rings, tx, prefixHash);
  return true;
}

bool swapFeeNotesVerify(const CryptoNote::Transaction& tx, const std::vector<SwapNoteRingMembers>& rings) {
  if (tx.inputs.empty() || tx.inputs.size() != rings.size() || tx.signatures.size() != rings.size()) return false;
  const Crypto::Hash prefixHash = prefixHashOf(tx);
  for (size_t i = 0; i < rings.size(); ++i) {
    if (tx.inputs[i].type() != typeid(CryptoNote::KeyInput) || tx.signatures[i].size() != rings[i].keys.size())
      return false;
    std::vector<const Crypto::PublicKey*> keys;
    for (const Crypto::PublicKey& key : rings[i].keys) keys.push_back(&key);
    if (!Crypto::check_ring_signature(prefixHash, boost::get<CryptoNote::KeyInput>(tx.inputs[i]).keyImage, keys.data(),
                                      keys.size(), tx.signatures[i].data()))
      return false;
  }
  return true;
}

}  // namespace XfgSwap
