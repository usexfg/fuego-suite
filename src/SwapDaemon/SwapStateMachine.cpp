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

#include "SwapStateMachine.h"
#include "SwapSecretEncryption.h"
#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "../Common/pod-class.h"
#include "../crypto/hash.h"
#include <sstream>
#include <cstring>

#include <openssl/crypto.h>

namespace XfgSwap {

namespace {

std::string encodeRingIndices(const std::vector<uint32_t>& indices) {
  std::string out;
  out.reserve(indices.size() * 8);
  for (uint32_t v : indices) out += Common::toHex(&v, sizeof(v));
  return out;
}

bool decodeRingIndices(const std::string& hex, std::vector<uint32_t>& indices) {
  indices.clear();
  if (hex.size() % 8 != 0) return false;
  for (size_t off = 0; off < hex.size(); off += 8) {
    uint32_t v = 0;
    if (!Common::podFromHex(hex.substr(off, 8), v)) return false;
    indices.push_back(v);
  }
  return true;
}

std::string encodeRingPubKeys(const std::vector<Crypto::PublicKey>& keys) {
  std::string out;
  out.reserve(keys.size() * 64);
  for (const auto& k : keys) out += Common::toHex(&k, sizeof(k));
  return out;
}

bool decodeRingPubKeys(const std::string& hex, std::vector<Crypto::PublicKey>& keys) {
  keys.clear();
  if (hex.size() % 64 != 0) return false;
  for (size_t off = 0; off < hex.size(); off += 64) {
    Crypto::PublicKey k{};
    if (!Common::podFromHex(hex.substr(off, 64), k)) return false;
    keys.push_back(k);
  }
  return true;
}

// Round state written before the cooperative spend fix (random tx key, both
// parties choosing a ring) can never complete. Its nonces were bound to
// prefixes that will not be signed again, so fresh rounds are safe.
void discardRingRoundsFromBrokenProtocol(SwapParams& params) {
  params.ringPeerPartialKeyImage = Crypto::KeyImage{};
  params.ringPeerRingNoncePub = Crypto::PublicKey{};
  params.ringPeerRingNonceHp = Crypto::EllipticCurvePoint{};
  params.ringPeerPartialResponse = Crypto::EllipticCurveScalar{};
  params.ringPeerRound1Received = false;
  params.ringPeerRound2Received = false;
  params.ringOurRound1Sent = false;
  params.ringOurRound2Sent = false;
  params.ringGlobalIndices.clear();
  params.ringPubKeys.clear();
  params.ringRealIndex = 0;
  params.ringDescriptorValid = false;
  params.ringJanusFiller = false;
  params.ringOurPartialKeyImage = Crypto::KeyImage{};
  params.ringOurRingNoncePub = Crypto::PublicKey{};
  params.ringOurRingNonceHp = Crypto::EllipticCurvePoint{};
  OPENSSL_cleanse(&params.ringOurRingNonceSec, sizeof(params.ringOurRingNonceSec));
  params.ringOurPartialResponse = Crypto::EllipticCurveScalar{};
  params.ringOurRound1MaterialValid = false;
  params.encRingNonceBlob.clear();
}

} // anonymous namespace

SwapStateMachine::SwapStateMachine()
  : m_params()
  , m_state(SwapState::INITIATED)
  , m_createdAt(std::time(nullptr))
  , m_updatedAt(m_createdAt) {
  std::memset(&m_params.aliceXfgPubKey, 0, sizeof(m_params.aliceXfgPubKey));
  std::memset(&m_params.bobXfgPubKey, 0, sizeof(m_params.bobXfgPubKey));
  std::memset(&m_params.ourSwapSecKey, 0, sizeof(m_params.ourSwapSecKey));
  std::memset(&m_params.ourSwapPubKey, 0, sizeof(m_params.ourSwapPubKey));
  std::memset(&m_params.peerSwapPubKey, 0, sizeof(m_params.peerSwapPubKey));
  std::memset(&m_params.expectedPeerSwapPubKey, 0, sizeof(m_params.expectedPeerSwapPubKey));
  std::memset(&m_params.escrowPubKey, 0, sizeof(m_params.escrowPubKey));
  std::memset(&m_params.adaptorPoint, 0, sizeof(m_params.adaptorPoint));
  std::memset(&m_params.adaptorSecret, 0, sizeof(m_params.adaptorSecret));
  std::memset(&m_params.adaptorDleqQ, 0, sizeof(m_params.adaptorDleqQ));
  std::memset(&m_params.ptlcPoint, 0, sizeof(m_params.ptlcPoint));
  m_params.lockType = SwapLockType::HTLC;
  m_params.requirePtlc = false;
  std::memset(&m_params.escrowTxHash, 0, sizeof(m_params.escrowTxHash));
  std::memset(&m_params.hashLock, 0, sizeof(m_params.hashLock));
  std::memset(&m_params.preimage, 0, sizeof(m_params.preimage));
  std::memset(&m_params.ringPeerPartialKeyImage, 0, sizeof(m_params.ringPeerPartialKeyImage));
  std::memset(&m_params.ringPeerRingNoncePub, 0, sizeof(m_params.ringPeerRingNoncePub));
  std::memset(&m_params.ringPeerRingNonceHp, 0, sizeof(m_params.ringPeerRingNonceHp));
  std::memset(&m_params.ringPeerPartialResponse, 0, sizeof(m_params.ringPeerPartialResponse));
  m_params.ringPeerRound1Received = false;
  m_params.ringPeerRound2Received = false;
  m_params.ringOurRound1Sent = false;
  m_params.ringOurRound2Sent = false;
  m_params.ringTxBroadcast = false;
  m_params.ringGlobalIndices.clear();
  m_params.ringPubKeys.clear();
  m_params.ringRealIndex = 0;
  m_params.ringDescriptorValid = false;
  m_params.ringJanusFiller = false;
  m_params.pair = SwapPair::SOL;
  m_params.role = SwapRole::BOB;
  m_params.xfgAmount = 0;
  m_params.ctrAmount = 0;
  m_params.xfgTimeoutHeight = 0;
  m_params.ctrDeadline = 0;
  m_params.escrowOutputIndex = 0;
  m_params.htlcOutputIndex = 0;
}

SwapStateMachine::SwapStateMachine(SwapParams params)
  : m_params(std::move(params))
  , m_state(SwapState::INITIATED)
  , m_createdAt(std::time(nullptr))
  , m_updatedAt(m_createdAt) {
  // Crypto POD fields in SwapParams may be uninitialized if the caller used
  // bare `SwapParams p;` — leave encryption fail-closed honest only when
  // secrets are intentionally non-zero.
}

bool SwapStateMachine::isValidTransition(SwapState newState) const {
  // Any state can transition to FAILED
  if (newState == SwapState::FAILED) {
    return true;
  }

  switch (m_state) {
    // ── ADAPTOR SWAP STATES (active — v1) ────────────────────────────────────
    case SwapState::INITIATED:
      return newState == SwapState::ADAPTOR_KEYS_EXCHANGED ||
             newState == SwapState::AFK_OFFER_LOCKED;

    case SwapState::ADAPTOR_KEYS_EXCHANGED:
      return newState == SwapState::ADAPTOR_ESCROW_FUNDED ||
             (m_params.escrowFormat == EscrowFormat::NOTE_SPLIT && newState == SwapState::ADAPTOR_REFUNDED);

    case SwapState::ADAPTOR_ESCROW_FUNDED:
      return newState == SwapState::ADAPTOR_PRESIGS_READY ||
             newState == SwapState::ADAPTOR_REFUNDED;

    case SwapState::ADAPTOR_PRESIGS_READY:
      return newState == SwapState::ADAPTOR_CTR_LOCKED ||
             newState == SwapState::ADAPTOR_REFUNDED ||
             (m_params.escrowFormat == EscrowFormat::NOTE_SPLIT && !m_params.noteEscrow.ctrLockIntended &&
              newState == SwapState::ADAPTOR_ESCROW_FUNDED);

    case SwapState::ADAPTOR_CTR_LOCKED:
      return newState == SwapState::ADAPTOR_SECRET_REVEALED ||
             newState == SwapState::ADAPTOR_WAITING_SPV ||
             newState == SwapState::ADAPTOR_REFUNDED;

    case SwapState::ADAPTOR_SECRET_REVEALED:
      return newState == SwapState::ADAPTOR_XFG_SPENT ||
             newState == SwapState::ADAPTOR_WAITING_SPV ||
             (newState == SwapState::ADAPTOR_REFUNDED && m_params.role == SwapRole::BOB &&
              m_params.escrowFormat == EscrowFormat::NOTE_SPLIT);

    case SwapState::ADAPTOR_WAITING_SPV:
      return newState == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV ||
             newState == SwapState::ADAPTOR_XFG_SPENT ||
             newState == SwapState::ADAPTOR_REFUNDED;

    case SwapState::ADAPTOR_SECRET_CONFIRMED_SPV:
      return newState == SwapState::ADAPTOR_XFG_SPENT ||
             newState == SwapState::ADAPTOR_REFUNDED;

    case SwapState::AFK_OFFER_LOCKED:
      return newState == SwapState::AFK_OFFER_ACCEPTED ||
             newState == SwapState::AFK_REFUNDED;

    case SwapState::AFK_OFFER_ACCEPTED:
      return newState == SwapState::AFK_CLAIMED ||
             newState == SwapState::AFK_REFUNDED;

    // Terminal states
    case SwapState::ADAPTOR_XFG_SPENT:
    case SwapState::ADAPTOR_REFUNDED:
    case SwapState::FAILED:
      return false;

    // Legacy HTLC states (kept for DB compat, no transitions)
    default:
      return false;
  }
}

bool SwapStateMachine::transition(SwapState newState, uint32_t currentHeight) {
  if (!isValidTransition(newState)) {
    return false;
  }

  if (newState == SwapState::AFK_REFUNDED ||
      newState == SwapState::ADAPTOR_REFUNDED ||
      newState == SwapState::XFG_REFUNDED ||
      newState == SwapState::CTR_REFUNDED) {
    if (currentHeight == 0) {
      return false;
    }
    // Alice's verified counterparty refund can settle before the later XFG
    // deadline. The caller must verify its chain's height and inclusion.
    const bool aliceCtrConfirmed = newState == SwapState::ADAPTOR_REFUNDED &&
        m_params.role == SwapRole::ALICE &&
        (m_params.ctrRefundOnChain || (m_params.ctrRefundSubmitted && !m_params.ctrRefundTxId.empty()));
    const bool notesReleased = newState == SwapState::ADAPTOR_REFUNDED &&
        m_params.escrowFormat == EscrowFormat::NOTE_SPLIT && m_params.noteEscrow.cooperativeRefundSettled;
    if (!aliceCtrConfirmed && !notesReleased && m_params.xfgTimeoutHeight > 0 &&
        currentHeight < m_params.xfgTimeoutHeight) {
      return false;
    }
  }

  m_state = newState;
  m_updatedAt = std::time(nullptr);
  return true;
}

SwapState SwapStateMachine::currentState() const {
  return m_state;
}

SwapParams& SwapStateMachine::params() {
  return m_params;
}

const SwapParams& SwapStateMachine::params() const {
  return m_params;
}

time_t SwapStateMachine::createdAt() const {
  return m_createdAt;
}

time_t SwapStateMachine::updatedAt() const {
  return m_updatedAt;
}

bool SwapStateMachine::isTerminal() const {
  return m_state == SwapState::ADAPTOR_XFG_SPENT ||
          m_state == SwapState::ADAPTOR_REFUNDED ||
          m_state == SwapState::FAILED ||
          m_state == SwapState::AFK_CLAIMED ||
          m_state == SwapState::AFK_REFUNDED ||
          // Legacy HTLC states (protocol v1, inactive but kept for DB compat).
         // XFG_CLAIMED and CTR_CLAIMED represent successful completion.
         // XFG_REFUNDED and CTR_REFUNDED represent timeout/refund completion.
         // XFG_LOCKED and CTR_LOCKED are intermediate — NOT included here.
         m_state == SwapState::XFG_CLAIMED ||    // Alice claimed XFG (success)
         m_state == SwapState::CTR_CLAIMED ||    // Bob claimed counterparty (success)
         m_state == SwapState::XFG_REFUNDED ||   // Bob refunded XFG after timeout
         m_state == SwapState::CTR_REFUNDED;     // Alice refunded counterparty after timeout
}

std::string SwapStateMachine::serialize() const {
  Common::JsonValue root(Common::JsonValue::OBJECT);

  // Serialization version — bump when adding new fields.
  root.insert("serVersion", static_cast<int64_t>(7));

  root.insert("swapId", m_params.swapId);
  root.insert("pair", static_cast<int64_t>(static_cast<uint8_t>(m_params.pair)));
  root.insert("role", static_cast<int64_t>(static_cast<uint8_t>(m_params.role)));
  root.insert("xfgAmount", static_cast<int64_t>(m_params.xfgAmount));
  // String encoding is mandatory: old readers call getInteger() and reject a
  // v6 record instead of silently truncating an EVM amount during recovery.
  root.insert("ctrAmount", atomicAmountToString(m_params.ctrAmount));
  root.insert("amountProtocolVersion",
              static_cast<int64_t>(m_params.amountProtocolVersion));
  root.insert("state", static_cast<int64_t>(static_cast<uint8_t>(m_state)));

  // Adaptor sig fields
  root.insert("ourSwapPubKey", Common::podToHex(m_params.ourSwapPubKey));
  root.insert("peerSwapPubKey", Common::podToHex(m_params.peerSwapPubKey));
  root.insert("expectedPeerSwapPubKey", Common::podToHex(m_params.expectedPeerSwapPubKey));
  root.insert("escrowPubKey", Common::podToHex(m_params.escrowPubKey));
  root.insert("adaptorPoint", Common::podToHex(m_params.adaptorPoint));
  root.insert("adaptorDleqQ", Common::podToHex(m_params.adaptorDleqQ));
  root.insert("hashLock", Common::podToHex(m_params.hashLock));
  root.insert("ptlcPoint", Common::podToHex(m_params.ptlcPoint));
  root.insert("lockType", static_cast<int64_t>(static_cast<uint8_t>(m_params.lockType)));
  root.insert("requirePtlc", static_cast<int64_t>(m_params.requirePtlc ? 1 : 0));
  root.insert("escrowTxHash", Common::podToHex(m_params.escrowTxHash));
  root.insert("escrowOutputIndex", static_cast<int64_t>(m_params.escrowOutputIndex));

  // Persist secrets encrypted at rest. No plaintext fallback.
  // Encryption key must be set before serialize(). Format per secret:
  //   nonce(8) || salt(16) || ciphertext(32) || tag(32) = 88 bytes → 176 hex.
  auto isNonZero = [](const Crypto::SecretKey& s) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
    for (size_t i = 0; i < sizeof(Crypto::SecretKey); ++i) if (p[i]) return true;
    return false;
  };
  auto isNonZeroBytes = [](const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) if (p[i]) return true;
    return false;
  };
  const bool musig2NonceLive = isNonZeroBytes(
      reinterpret_cast<const uint8_t*>(&m_params.musig2.ourSecNonce),
      sizeof(Crypto::Musig2SecNonce));
  bool noteNonceLive = false;
  for (const NoteEscrowNote& entry : m_params.noteEscrow.notes) {
    for (const NoteSigningRound* round : {static_cast<const NoteSigningRound*>(&entry), &entry.refundRound}) {
      noteNonceLive = noteNonceLive || (round->signer.prepared && !round->signer.nonceConsumed);
    }
  }
  const bool needEnc = isNonZero(m_params.adaptorSecret) || noteNonceLive || isNonZero(m_params.ourSwapSecKey)
      || m_params.ringOurRound1MaterialValid || musig2NonceLive
      || isNonZero(m_params.xmrSpendSec) || isNonZero(m_params.xmrViewSec)
      || isNonZero(m_params.peerXmrSpendShare);
  if (needEnc && !hasEncryptionKey()) {
    // Refuse to write a record that would permanently drop live secrets.
    return "";
  }

  auto packEncrypted = [&](const Crypto::SecretKey& secret, std::string& hexOut) -> bool {
    SwapSecretEncryption::EncryptedSecret encrypted;
    if (!SwapSecretEncryption::encrypt(secret, m_encryptionKey, encrypted)) return false;
    std::string encData;
    encData.reserve(CHACHA8_NONCE_SIZE + SALT_SIZE + encrypted.ciphertext.size() + TAG_SIZE);
    encData.insert(encData.end(), encrypted.nonce.begin(), encrypted.nonce.end());
    encData.insert(encData.end(), encrypted.salt.begin(), encrypted.salt.end());
    encData.insert(encData.end(), encrypted.ciphertext.begin(), encrypted.ciphertext.end());
    encData.insert(encData.end(), encrypted.tag.begin(), encrypted.tag.end());
    hexOut = Common::toHex(encData.data(), encData.size());
    return true;
  };

  auto packEncryptedBytes = [&](const uint8_t* data, size_t len, std::string& hexOut) -> bool {
    SwapSecretEncryption::EncryptedSecret encrypted;
    if (!SwapSecretEncryption::encrypt(data, len, m_encryptionKey, encrypted)) return false;
    std::string encData;
    encData.reserve(CHACHA8_NONCE_SIZE + SALT_SIZE + encrypted.ciphertext.size() + TAG_SIZE);
    encData.insert(encData.end(), encrypted.nonce.begin(), encrypted.nonce.end());
    encData.insert(encData.end(), encrypted.salt.begin(), encrypted.salt.end());
    encData.insert(encData.end(), encrypted.ciphertext.begin(), encrypted.ciphertext.end());
    encData.insert(encData.end(), encrypted.tag.begin(), encrypted.tag.end());
    hexOut = Common::toHex(encData.data(), encData.size());
    return true;
  };

  if (hasEncryptionKey()) {
    std::string adaptorHex, secKeyHex, ringNonceHex, musig2NonceHex;
    std::string xmrSpendHex, xmrViewHex, xmrPeerShareHex;
    if (!packEncrypted(m_params.adaptorSecret, adaptorHex)) return "";
    if (!packEncrypted(m_params.ourSwapSecKey, secKeyHex)) return "";
    // ring nonce secret is an EllipticCurveScalar (32 bytes) — same size as SecretKey
    Crypto::SecretKey ringNonceAsKey;
    std::memcpy(&ringNonceAsKey, &m_params.ringOurRingNonceSec, 32);
    if (!packEncrypted(ringNonceAsKey, ringNonceHex)) return "";
    if (musig2NonceLive) {
      if (!packEncryptedBytes(
              reinterpret_cast<const uint8_t*>(&m_params.musig2.ourSecNonce),
              sizeof(Crypto::Musig2SecNonce), musig2NonceHex)) return "";
    }
    if (!packEncrypted(m_params.xmrSpendSec, xmrSpendHex)) return "";
    if (!packEncrypted(m_params.xmrViewSec, xmrViewHex)) return "";
    if (!packEncrypted(m_params.peerXmrSpendShare, xmrPeerShareHex)) return "";
    root.insert("adaptorSecretEnc", adaptorHex);
    root.insert("ourSwapSecKeyEnc", secKeyHex);
    root.insert("ringOurRingNonceSecEnc", ringNonceHex);
    root.insert("musig2OurSecNonceEnc", musig2NonceHex);
    root.insert("xmrSpendSecEnc", xmrSpendHex);
    root.insert("xmrViewSecEnc", xmrViewHex);
    root.insert("peerXmrSpendShareEnc", xmrPeerShareHex);
  } else {
    root.insert("adaptorSecretEnc", "");
    root.insert("ourSwapSecKeyEnc", "");
    root.insert("ringOurRingNonceSecEnc", "");
    root.insert("musig2OurSecNonceEnc", "");
    root.insert("xmrSpendSecEnc", "");
    root.insert("xmrViewSecEnc", "");
    root.insert("peerXmrSpendShareEnc", "");
  }

  // Legacy fields (kept for backward compat in DB)
  root.insert("aliceXfgPubKey", Common::podToHex(m_params.aliceXfgPubKey));
  root.insert("bobXfgPubKey", Common::podToHex(m_params.bobXfgPubKey));

  root.insert("xfgTimeoutHeight", static_cast<int64_t>(m_params.xfgTimeoutHeight));
  root.insert("escrowClaimSigHex", m_params.escrowClaimSigHex);
  root.insert("secpPubHex", m_params.secpPubHex);
  root.insert("adaptorDleqProof", Common::podToHex(m_params.adaptorDleqProof));
  root.insert("crossCurveProofVerified", static_cast<int64_t>(m_params.crossCurveProofVerified ? 1 : 0));
  root.insert("xmrSpendPub", Common::podToHex(m_params.xmrSpendPub));
  root.insert("xmrViewPub", Common::podToHex(m_params.xmrViewPub));
  root.insert("peerXmrSpendPub", Common::podToHex(m_params.peerXmrSpendPub));
  root.insert("peerXmrViewPub", Common::podToHex(m_params.peerXmrViewPub));
  root.insert("peerXmrViewSec", Common::podToHex(m_params.peerXmrViewSec));
  root.insert("xmrKeysGenerated", static_cast<int64_t>(m_params.xmrKeysGenerated ? 1 : 0));
  root.insert("xmrKeysSent", static_cast<int64_t>(m_params.xmrKeysSent ? 1 : 0));
  root.insert("peerXmrKeysReceived", static_cast<int64_t>(m_params.peerXmrKeysReceived ? 1 : 0));
  root.insert("peerXmrShareReceived", static_cast<int64_t>(m_params.peerXmrShareReceived ? 1 : 0));
  root.insert("xmrShareSent", static_cast<int64_t>(m_params.xmrShareSent ? 1 : 0));
  root.insert("ctrDeadline", static_cast<int64_t>(m_params.ctrDeadline));

  root.insert("ctrLockTxId", m_params.ctrLockTxId);
  root.insert("ctrLockVout", static_cast<int64_t>(m_params.ctrLockVout));
  root.insert("ctrClaimTxId", m_params.ctrClaimTxId);
  root.insert("ctrClaimAttempted", static_cast<int64_t>(m_params.ctrClaimAttempted ? 1 : 0));
  root.insert("ctrClaimSubmittedHeight", static_cast<int64_t>(m_params.ctrClaimSubmittedHeight));
  root.insert("ctrRefundAttempted", static_cast<int64_t>(m_params.ctrRefundAttempted ? 1 : 0));
  root.insert("ctrRefundSubmitted", static_cast<int64_t>(m_params.ctrRefundSubmitted ? 1 : 0));
  root.insert("ctrRefundTxId", m_params.ctrRefundTxId);
  root.insert("ctrRefundOnChain", static_cast<int64_t>(m_params.ctrRefundOnChain ? 1 : 0));
  root.insert("ctrRefundAttemptedAt", static_cast<int64_t>(m_params.ctrRefundAttemptedAt));
  root.insert("ctrRefundSlot", m_params.ctrRefundSlot);
  root.insert("ctrClaimSlot", m_params.ctrClaimSlot);
  root.insert("ctrLockSlot", m_params.ctrLockSlot);
  root.insert("ctrClaimSlotUnknown", static_cast<int64_t>(m_params.ctrClaimSlotUnknown ? 1 : 0));
  root.insert("ctrClaimSentAt", static_cast<int64_t>(m_params.ctrClaimSentAt));
  root.insert("escrowRefundBroadcast", static_cast<int64_t>(m_params.escrowRefundBroadcast ? 1 : 0));
  root.insert("escrowRefundTxHex", m_params.escrowRefundTxHex);
  root.insert("escrowRefundTxId", m_params.escrowRefundTxId);
  root.insert("escrowClaimTxHex", m_params.escrowClaimTxHex);
  root.insert("escrowClaimTxId", m_params.escrowClaimTxId);
  root.insert("useSpvVerification", static_cast<int64_t>(m_params.useSpvVerification ? 1 : 0));
  root.insert("ctrAddress", m_params.ctrAddress);
  root.insert("ctrPubKey", m_params.ctrPubKey);
  root.insert("peerEndpoint", m_params.peerEndpoint);
  root.insert("chainState", m_params.chainState);

  // Collaborative ring state (peer + our public Round 1 material)
  root.insert("ringPeerPartialKeyImage", Common::podToHex(m_params.ringPeerPartialKeyImage));
  root.insert("ringPeerRingNoncePub",    Common::podToHex(m_params.ringPeerRingNoncePub));
  root.insert("ringPeerRingNonceHp",     Common::podToHex(m_params.ringPeerRingNonceHp));
  root.insert("ringPeerPartialResponse", Common::podToHex(m_params.ringPeerPartialResponse));
  root.insert("ringPeerRound1Received", static_cast<int64_t>(m_params.ringPeerRound1Received ? 1 : 0));
  root.insert("ringPeerRound2Received", static_cast<int64_t>(m_params.ringPeerRound2Received ? 1 : 0));
  root.insert("ringOurRound1Sent", static_cast<int64_t>(m_params.ringOurRound1Sent ? 1 : 0));
  root.insert("ringOurRound2Sent", static_cast<int64_t>(m_params.ringOurRound2Sent ? 1 : 0));
  root.insert("ringTxBroadcast", static_cast<int64_t>(m_params.ringTxBroadcast ? 1 : 0));

  root.insert("ringOurPartialKeyImage", Common::podToHex(m_params.ringOurPartialKeyImage));
  root.insert("ringOurRingNoncePub",    Common::podToHex(m_params.ringOurRingNoncePub));
  root.insert("ringOurRingNonceHp",     Common::podToHex(m_params.ringOurRingNonceHp));
  root.insert("ringOurPartialResponse", Common::podToHex(m_params.ringOurPartialResponse));
  root.insert("ringOurRound1MaterialValid",
              static_cast<int64_t>(m_params.ringOurRound1MaterialValid ? 1 : 0));
  root.insert("ringGlobalIndices", encodeRingIndices(m_params.ringGlobalIndices));
  root.insert("ringPubKeys", encodeRingPubKeys(m_params.ringPubKeys));
  root.insert("ringRealIndex", static_cast<int64_t>(m_params.ringRealIndex));
  root.insert("ringDescriptorValid", static_cast<int64_t>(m_params.ringDescriptorValid ? 1 : 0));
  root.insert("ringJanusFiller", static_cast<int64_t>(m_params.ringJanusFiller ? 1 : 0));
  root.insert("adaptorSecretRevealedToPeer",
              static_cast<int64_t>(m_params.adaptorSecretRevealedToPeer ? 1 : 0));
  root.insert("adaptorSecretReceived",
              static_cast<int64_t>(m_params.adaptorSecretReceived ? 1 : 0));
  root.insert("escrowFundedSent",
              static_cast<int64_t>(m_params.escrowFundedSent ? 1 : 0));

  // AFK completion state (maker side)
  root.insert("afkClaimReceived",
              static_cast<int64_t>(m_params.afkClaimReceived ? 1 : 0));
  root.insert("afkClaimCtrLockTxId", m_params.afkClaimCtrLockTxId);
  root.insert("afkClaimPayoutAddress", m_params.afkClaimPayoutAddress);
  root.insert("afkClaimFinalSigHex", m_params.afkClaimFinalSigHex);
  root.insert("afkPreSigHex", m_params.afkPreSigHex);

  // ── Musig2 pre-sig round state ──
  // Public nonces / partial sigs are not secret. The secret nonce is
  // persisted encrypted above (musig2OurSecNonceEnc). Persisting these makes
  // the ESCROW_FUNDED → PRESIGS_READY round restart-safe: a reloaded daemon
  // must never regenerate a nonce it may already have sent.
  root.insert("musig2OurPubNonce", Common::podToHex(m_params.musig2.ourPubNonce));
  root.insert("musig2PeerPubNonce", Common::podToHex(m_params.musig2.peerPubNonce));
  root.insert("musig2OurPartialSig", Common::podToHex(m_params.musig2.ourPartialSig));
  root.insert("musig2PeerPartialSig", Common::podToHex(m_params.musig2.peerPartialSig));
  root.insert("musig2NonceGenerated", static_cast<int64_t>(m_params.musig2.nonceGenerated ? 1 : 0));
  root.insert("musig2NonceSent", static_cast<int64_t>(m_params.musig2.nonceSent ? 1 : 0));
  root.insert("musig2PartialSigGenerated",
              static_cast<int64_t>(m_params.musig2.partialSigGenerated ? 1 : 0));
  root.insert("musig2PartialSigSent",
              static_cast<int64_t>(m_params.musig2.partialSigSent ? 1 : 0));
  root.insert("musig2PeerPartialSigVerified",
              static_cast<int64_t>(m_params.musig2.peerPartialSigVerified ? 1 : 0));

  root.insert("escrowFormat", static_cast<int64_t>(static_cast<uint8_t>(m_params.escrowFormat)));
  if (m_params.escrowFormat == EscrowFormat::NOTE_SPLIT)
    root.insert("noteCount", static_cast<int64_t>(m_params.noteEscrow.notes.size()));
  if (m_params.escrowFormat == EscrowFormat::NOTE_SPLIT && !m_params.noteEscrow.notes.empty()) {
    NoteEscrowRecord record = m_params.noteEscrow;
    record.format = m_params.escrowFormat;
    Common::JsonValue noteJson;
    const NonceSecretPacker pack = [&](const Crypto::SecretKey& secret, std::string& hexOut) {
      return hasEncryptionKey() && packEncrypted(secret, hexOut);
    };
    if (!noteEscrowToJson(record, pack, noteJson)) return "";
    root.insert("noteEscrow", noteJson);
  }

  root.insert("createdAt", static_cast<int64_t>(m_createdAt));
  root.insert("updatedAt", static_cast<int64_t>(m_updatedAt));
  root.insert("recordVersion", static_cast<int64_t>(m_recordVersion));

  return root.toString();
}

SwapStateMachine SwapStateMachine::deserialize(const std::string& json) {
  Common::JsonValue root = Common::JsonValue::fromString(json);

  SwapParams params{};
  // Secrets are never in plaintext JSON. Zero them until decryptStoredSecret().
  std::memset(&params.ourSwapSecKey, 0, sizeof(params.ourSwapSecKey));
  std::memset(&params.adaptorSecret, 0, sizeof(params.adaptorSecret));
  std::memset(&params.ringOurRingNonceSec, 0, sizeof(params.ringOurRingNonceSec));
  std::memset(&params.preimage, 0, sizeof(params.preimage));

  params.swapId = root("swapId").getString();
  // Older versions stored a block number under another name. Named before any
  // other field is read; retired escrow formats are refused further down.
  if (root.contains("ctrTimeoutBlock") && !root.contains("ctrDeadline")) {
    const auto number = [&root](const char* key) {
      return root.contains(key) && root(key).isInteger() ? root(key).getInteger() : -1;
    };
    const int64_t version = number("amountProtocolVersion");
    const bool directEscrow =
        number("escrowFormat") == static_cast<int64_t>(EscrowFormat::SWAP_ESCROW_OUTPUT) ||
        (number("escrowFormat") < 0 && version > 0 &&
         escrowFormatOfLegacyRecord(static_cast<uint8_t>(version)) == EscrowFormat::SWAP_ESCROW_OUTPUT);
    if (directEscrow) throw RetiredEscrowRecord(params.swapId);
    throw RetiredEscrowRecord(params.swapId,
                              "was saved by an older version of this program, and this version will not act on it. "
                              "Finish it or refund it with the version that started it");
  }
  params.pair = static_cast<SwapPair>(static_cast<uint8_t>(root("pair").getInteger()));
  params.role = static_cast<SwapRole>(static_cast<uint8_t>(root("role").getInteger()));
  params.xfgAmount = static_cast<uint64_t>(root("xfgAmount").getInteger());
  const int64_t serVersion = root.contains("serVersion")
      ? root("serVersion").getInteger() : 0;
  if (serVersion < 0 || serVersion > 7)
    throw std::runtime_error("unsupported swap record serialization version");
  if (serVersion >= 6) {
    if (!root("ctrAmount").isString() ||
        !parseAtomicAmount(root("ctrAmount").getString(), params.ctrAmount))
      throw std::runtime_error("invalid v6 counterparty amount");
    const int64_t version = root("amountProtocolVersion").getInteger();
    if (version != 1 && version != 2)
      throw std::runtime_error("unsupported swap amount protocol version");
    params.amountProtocolVersion = static_cast<uint8_t>(version);
  } else {
    params.ctrAmount = static_cast<uint64_t>(root("ctrAmount").getInteger());
    params.amountProtocolVersion = 1;
  }

  // Adaptor sig fields
  if (root.contains("ourSwapPubKey"))
    Common::podFromHex(root("ourSwapPubKey").getString(), params.ourSwapPubKey);
  if (root.contains("peerSwapPubKey"))
    Common::podFromHex(root("peerSwapPubKey").getString(), params.peerSwapPubKey);
  if (root.contains("expectedPeerSwapPubKey"))
    Common::podFromHex(root("expectedPeerSwapPubKey").getString(), params.expectedPeerSwapPubKey);
  if (root.contains("escrowPubKey"))
    Common::podFromHex(root("escrowPubKey").getString(), params.escrowPubKey);
  if (root.contains("adaptorPoint"))
    Common::podFromHex(root("adaptorPoint").getString(), params.adaptorPoint);
  if (root.contains("hashLock"))
    Common::podFromHex(root("hashLock").getString(), params.hashLock);
  if (root.contains("adaptorDleqQ"))
    Common::podFromHex(root("adaptorDleqQ").getString(), params.adaptorDleqQ);
  if (root.contains("ptlcPoint"))
    Common::podFromHex(root("ptlcPoint").getString(), params.ptlcPoint);
  if (root.contains("lockType") && root("lockType").isInteger()) {
    int64_t v = root("lockType").getInteger();
    if (v >= 0 && v <= 2) params.lockType = static_cast<SwapLockType>(static_cast<uint8_t>(v));
  }
  if (root.contains("requirePtlc"))
    params.requirePtlc = root("requirePtlc").getInteger() != 0;
  if (root.contains("escrowTxHash"))
    Common::podFromHex(root("escrowTxHash").getString(), params.escrowTxHash);
  if (root.contains("escrowOutputIndex"))
    params.escrowOutputIndex = static_cast<uint32_t>(root("escrowOutputIndex").getInteger());

  // Restore secrets: encrypted blobs only. Decrypted by decryptStoredSecret()
  // once the in-memory encryption key is applied.
  // NOTE: use Common::fromHex into a vector — podFromHex(T) uses sizeof(T), which
  // for std::vector is the object size (~24), not the hex payload length. That
  // bug permanently broke crash-restart recovery of adaptorSecret / ourSwapSecKey.
  auto decodeEncBlob = [](const std::string& hex, std::vector<uint8_t>& out) {
    out.clear();
    if (hex.empty() || (hex.size() % 2) != 0) return;
    if (!Common::fromHex(hex, out)) out.clear();
  };

  if (root.contains("adaptorSecretEnc") && !root("adaptorSecretEnc").getString().empty()) {
    decodeEncBlob(root("adaptorSecretEnc").getString(), params.encBlob);
  } else if (root.contains("adaptorSecret")) {
    // Legacy v2 record: the adaptor secret was stored under "adaptorSecret"
    // (with an inline "encKey"). That scheme is removed in v3 and cannot be
    // migrated — the secret is unrecoverable under the new at-rest format.
    // Fail loudly so the loader skips this record rather than resurrecting a
    // swap it can never complete (which would loop forever / risk escrow
    // lockup). Operators must refund such swaps on-chain manually.
    throw std::runtime_error(
      "legacy v2 swap record (pre-Wildfire) cannot be migrated to v3 — "
      "adaptorSecret unrecoverable; manual on-chain refund required");
  }

  if (root.contains("ourSwapSecKeyEnc") && !root("ourSwapSecKeyEnc").getString().empty()) {
    decodeEncBlob(root("ourSwapSecKeyEnc").getString(), params.encSecKeyBlob);
  }
  if (root.contains("xmrSpendSecEnc") && !root("xmrSpendSecEnc").getString().empty()) {
    decodeEncBlob(root("xmrSpendSecEnc").getString(), params.encXmrSpendBlob);
  }
  if (root.contains("xmrViewSecEnc") && !root("xmrViewSecEnc").getString().empty()) {
    decodeEncBlob(root("xmrViewSecEnc").getString(), params.encXmrViewBlob);
  }
  if (root.contains("peerXmrSpendShareEnc") && !root("peerXmrSpendShareEnc").getString().empty()) {
    decodeEncBlob(root("peerXmrSpendShareEnc").getString(), params.encPeerXmrShareBlob);
  }
  if (root.contains("ringOurRingNonceSecEnc") && !root("ringOurRingNonceSecEnc").getString().empty()) {
    decodeEncBlob(root("ringOurRingNonceSecEnc").getString(), params.encRingNonceBlob);
  }
  if (root.contains("musig2OurSecNonceEnc") && !root("musig2OurSecNonceEnc").getString().empty()) {
    decodeEncBlob(root("musig2OurSecNonceEnc").getString(), params.encMusig2NonceBlob);
  }

  // Legacy fields
  if (root.contains("aliceXfgPubKey"))
    Common::podFromHex(root("aliceXfgPubKey").getString(), params.aliceXfgPubKey);
  if (root.contains("bobXfgPubKey"))
    Common::podFromHex(root("bobXfgPubKey").getString(), params.bobXfgPubKey);

  params.xfgTimeoutHeight = static_cast<uint32_t>(root("xfgTimeoutHeight").getInteger());
  if (root.contains("escrowClaimSigHex") && root("escrowClaimSigHex").isString())
    params.escrowClaimSigHex = root("escrowClaimSigHex").getString();
  if (root.contains("adaptorDleqProof") && !Common::podFromHex(root("adaptorDleqProof").getString(), params.adaptorDleqProof))
    throw std::runtime_error("invalid adaptor proof in the swap record");
  if (root.contains("secpPubHex") && root("secpPubHex").isString())
    params.secpPubHex = root("secpPubHex").getString();
  if (root.contains("crossCurveProofVerified") && root("crossCurveProofVerified").isInteger())
    params.crossCurveProofVerified = root("crossCurveProofVerified").getInteger() != 0;
  if (root.contains("xmrSpendPub"))
    Common::podFromHex(root("xmrSpendPub").getString(), params.xmrSpendPub);
  if (root.contains("xmrViewPub"))
    Common::podFromHex(root("xmrViewPub").getString(), params.xmrViewPub);
  if (root.contains("peerXmrSpendPub"))
    Common::podFromHex(root("peerXmrSpendPub").getString(), params.peerXmrSpendPub);
  if (root.contains("peerXmrViewPub"))
    Common::podFromHex(root("peerXmrViewPub").getString(), params.peerXmrViewPub);
  if (root.contains("peerXmrViewSec"))
    Common::podFromHex(root("peerXmrViewSec").getString(), params.peerXmrViewSec);
  if (root.contains("xmrKeysGenerated"))
    params.xmrKeysGenerated = root("xmrKeysGenerated").getInteger() != 0;
  if (root.contains("xmrKeysSent"))
    params.xmrKeysSent = root("xmrKeysSent").getInteger() != 0;
  if (root.contains("peerXmrKeysReceived"))
    params.peerXmrKeysReceived = root("peerXmrKeysReceived").getInteger() != 0;
  if (root.contains("peerXmrShareReceived"))
    params.peerXmrShareReceived = root("peerXmrShareReceived").getInteger() != 0;
  if (root.contains("xmrShareSent"))
    params.xmrShareSent = root("xmrShareSent").getInteger() != 0;
  params.ctrDeadline = static_cast<uint64_t>(root("ctrDeadline").getInteger());

  params.ctrLockTxId = root("ctrLockTxId").getString();
  if (root.contains("ctrLockVout"))
    params.ctrLockVout = static_cast<uint32_t>(root("ctrLockVout").getInteger());
  if (root.contains("ctrClaimTxId"))
    params.ctrClaimTxId = root("ctrClaimTxId").getString();
  if (root.contains("ctrClaimAttempted"))
    params.ctrClaimAttempted = root("ctrClaimAttempted").getInteger() != 0;
  if (root.contains("ctrClaimSubmittedHeight") && root("ctrClaimSubmittedHeight").isInteger() &&
      root("ctrClaimSubmittedHeight").getInteger() >= 0)
    params.ctrClaimSubmittedHeight = static_cast<uint64_t>(root("ctrClaimSubmittedHeight").getInteger());
  if (root.contains("ctrRefundAttempted"))
    params.ctrRefundAttempted = root("ctrRefundAttempted").getInteger() != 0;
  if (root.contains("ctrRefundSubmitted"))
    params.ctrRefundSubmitted = root("ctrRefundSubmitted").getInteger() != 0;
  if (root.contains("ctrRefundTxId"))
    params.ctrRefundTxId = root("ctrRefundTxId").getString();
  if (root.contains("ctrRefundOnChain"))
    params.ctrRefundOnChain = root("ctrRefundOnChain").getInteger() != 0;
  if (root.contains("ctrRefundSlot")) params.ctrRefundSlot = root("ctrRefundSlot").getString();
  if (root.contains("ctrClaimSlot")) params.ctrClaimSlot = root("ctrClaimSlot").getString();
  if (root.contains("ctrLockSlot")) params.ctrLockSlot = root("ctrLockSlot").getString();
  params.ctrClaimSlotUnknown = root.contains("ctrClaimSlotUnknown") ? root("ctrClaimSlotUnknown").getInteger() != 0
                                                                    : !root.contains("ctrClaimSlot");
  if (root.contains("ctrClaimSentAt")) params.ctrClaimSentAt = static_cast<uint64_t>(root("ctrClaimSentAt").getInteger());
  if (root.contains("ctrRefundAttemptedAt"))
    params.ctrRefundAttemptedAt = static_cast<uint64_t>(root("ctrRefundAttemptedAt").getInteger());
  if (root.contains("escrowRefundBroadcast"))
    params.escrowRefundBroadcast = root("escrowRefundBroadcast").getInteger() != 0;
  if (root.contains("escrowRefundTxHex"))
    params.escrowRefundTxHex = root("escrowRefundTxHex").getString();
  if (root.contains("escrowRefundTxId"))
    params.escrowRefundTxId = root("escrowRefundTxId").getString();
  if (root.contains("escrowClaimTxHex"))
    params.escrowClaimTxHex = root("escrowClaimTxHex").getString();
  if (root.contains("escrowClaimTxId"))
    params.escrowClaimTxId = root("escrowClaimTxId").getString();
  if (root.contains("useSpvVerification"))
    params.useSpvVerification = root("useSpvVerification").getInteger() != 0;
  params.ctrAddress = root("ctrAddress").getString();
  if (root.contains("ctrPubKey"))
    params.ctrPubKey = root("ctrPubKey").getString();
  params.peerEndpoint = root("peerEndpoint").getString();
  params.chainState = root("chainState").getString();

  // Collaborative ring state (peer data, written by every record).
  Common::podFromHex(root("ringPeerPartialKeyImage").getString(), params.ringPeerPartialKeyImage);
  Common::podFromHex(root("ringPeerRingNoncePub").getString(),    params.ringPeerRingNoncePub);
  Common::podFromHex(root("ringPeerRingNonceHp").getString(),     params.ringPeerRingNonceHp);
  Common::podFromHex(root("ringPeerPartialResponse").getString(), params.ringPeerPartialResponse);
  params.ringPeerRound1Received = root("ringPeerRound1Received").getInteger() != 0;
  params.ringPeerRound2Received = root("ringPeerRound2Received").getInteger() != 0;
  params.ringOurRound1Sent      = root("ringOurRound1Sent").getInteger() != 0;
  params.ringOurRound2Sent      = root("ringOurRound2Sent").getInteger() != 0;
  params.ringTxBroadcast        = root("ringTxBroadcast").getInteger() != 0;

  if (root.contains("ringOurPartialKeyImage"))
    Common::podFromHex(root("ringOurPartialKeyImage").getString(), params.ringOurPartialKeyImage);
  if (root.contains("ringOurRingNoncePub"))
    Common::podFromHex(root("ringOurRingNoncePub").getString(), params.ringOurRingNoncePub);
  if (root.contains("ringOurRingNonceHp"))
    Common::podFromHex(root("ringOurRingNonceHp").getString(), params.ringOurRingNonceHp);
  if (root.contains("ringOurPartialResponse"))
    Common::podFromHex(root("ringOurPartialResponse").getString(), params.ringOurPartialResponse);
  if (root.contains("ringOurRound1MaterialValid"))
    params.ringOurRound1MaterialValid = root("ringOurRound1MaterialValid").getInteger() != 0;
  if (root.contains("ringGlobalIndices") && !root("ringGlobalIndices").getString().empty())
    decodeRingIndices(root("ringGlobalIndices").getString(), params.ringGlobalIndices);
  if (root.contains("ringPubKeys") && !root("ringPubKeys").getString().empty())
    decodeRingPubKeys(root("ringPubKeys").getString(), params.ringPubKeys);
  if (root.contains("ringRealIndex"))
    params.ringRealIndex = static_cast<size_t>(root("ringRealIndex").getInteger());
  if (root.contains("ringDescriptorValid"))
    params.ringDescriptorValid = root("ringDescriptorValid").getInteger() != 0;
  if (root.contains("ringJanusFiller"))
    params.ringJanusFiller = root("ringJanusFiller").getInteger() != 0;
  else if (!params.ringTxBroadcast)
    discardRingRoundsFromBrokenProtocol(params);
  if (root.contains("adaptorSecretRevealedToPeer"))
    params.adaptorSecretRevealedToPeer = root("adaptorSecretRevealedToPeer").getInteger() != 0;
  if (root.contains("adaptorSecretReceived"))
    params.adaptorSecretReceived = root("adaptorSecretReceived").getInteger() != 0;
  if (root.contains("escrowFundedSent"))
    params.escrowFundedSent = root("escrowFundedSent").getInteger() != 0;
  if (root.contains("afkClaimReceived"))
    params.afkClaimReceived = root("afkClaimReceived").getInteger() != 0;
  if (root.contains("afkClaimCtrLockTxId"))
    params.afkClaimCtrLockTxId = root("afkClaimCtrLockTxId").getString();
  if (root.contains("afkClaimPayoutAddress"))
    params.afkClaimPayoutAddress = root("afkClaimPayoutAddress").getString();
  if (root.contains("afkClaimFinalSigHex"))
    params.afkClaimFinalSigHex = root("afkClaimFinalSigHex").getString();
  if (root.contains("afkPreSigHex"))
    params.afkPreSigHex = root("afkPreSigHex").getString();

  // ── Musig2 pre-sig round state ──
  if (root.contains("musig2OurPubNonce") && !root("musig2OurPubNonce").getString().empty())
    Common::podFromHex(root("musig2OurPubNonce").getString(), params.musig2.ourPubNonce);
  if (root.contains("musig2PeerPubNonce") && !root("musig2PeerPubNonce").getString().empty())
    Common::podFromHex(root("musig2PeerPubNonce").getString(), params.musig2.peerPubNonce);
  if (root.contains("musig2OurPartialSig") && !root("musig2OurPartialSig").getString().empty())
    Common::podFromHex(root("musig2OurPartialSig").getString(), params.musig2.ourPartialSig);
  if (root.contains("musig2PeerPartialSig") && !root("musig2PeerPartialSig").getString().empty())
    Common::podFromHex(root("musig2PeerPartialSig").getString(), params.musig2.peerPartialSig);
  if (root.contains("musig2NonceGenerated"))
    params.musig2.nonceGenerated = root("musig2NonceGenerated").getInteger() != 0;
  if (root.contains("musig2NonceSent"))
    params.musig2.nonceSent = root("musig2NonceSent").getInteger() != 0;
  if (root.contains("musig2PartialSigGenerated"))
    params.musig2.partialSigGenerated = root("musig2PartialSigGenerated").getInteger() != 0;
  if (root.contains("musig2PartialSigSent"))
    params.musig2.partialSigSent = root("musig2PartialSigSent").getInteger() != 0;
  if (root.contains("musig2PeerPartialSigVerified"))
    params.musig2.peerPartialSigVerified = root("musig2PeerPartialSigVerified").getInteger() != 0;

  params.escrowFormat = escrowFormatOfLegacyRecord(params.amountProtocolVersion);
  if (serVersion >= 7) {
    if (!root.contains("escrowFormat") || !root("escrowFormat").isInteger())
      throw std::runtime_error("swap record without an escrow format");
    const int64_t format = root("escrowFormat").getInteger();
    if (format < 0 || format > 2)
      throw std::runtime_error("unsupported swap escrow format");
    params.escrowFormat = static_cast<EscrowFormat>(static_cast<uint8_t>(format));
    if (params.escrowFormat == EscrowFormat::NOTE_SPLIT) {
      if (!root.contains("noteCount") || !root("noteCount").isInteger())
        throw std::runtime_error("invalid note escrow record");
      if (root("noteCount").getInteger() != 0 && root.contains("noteEscrow") && root("noteEscrow").isObject() &&
          (!root("noteEscrow").contains("oneClaimPerNote") || !root("noteEscrow").contains("feeNotes")))
        throw RetiredEscrowRecord(params.swapId,
                                  "was saved by a build with another note escrow layout and is refused; "
                                  "that format was never released");
      if (root("noteCount").getInteger() != 0 &&
          (!root.contains("noteEscrow") || !noteEscrowFromJson(root("noteEscrow"), params.noteEscrow)))
        throw std::runtime_error("invalid note escrow record");
    }
  }

  if (params.escrowFormat == EscrowFormat::SWAP_ESCROW_OUTPUT) throw RetiredEscrowRecord(params.swapId);

  SwapStateMachine sm(params);
  sm.m_state = static_cast<SwapState>(static_cast<uint8_t>(root("state").getInteger()));
  // Older records did not persist claim attempts. Both the ordinary
  // CTR_LOCKED path and the SPV waiting path could submit Bob's claim before
  // recording a txid. Hold unilateral XFG recovery for these records until
  // the counterparty outcome is reconciled.
  if (!root.contains("ctrClaimAttempted") && params.role == SwapRole::BOB &&
      (sm.m_state == SwapState::ADAPTOR_CTR_LOCKED ||
       sm.m_state == SwapState::ADAPTOR_WAITING_SPV ||
       sm.m_state == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV)) {
    sm.m_params.ctrClaimAttempted = true;
    if (sm.m_state != SwapState::ADAPTOR_CTR_LOCKED)
      sm.m_params.useSpvVerification = true;
  }
  sm.m_createdAt = static_cast<time_t>(root("createdAt").getInteger());
  sm.m_updatedAt = static_cast<time_t>(root("updatedAt").getInteger());
  if (root.contains("recordVersion")) {
    sm.m_recordVersion = static_cast<uint64_t>(root("recordVersion").getInteger());
  }

  // NOTE: encryption key is NEVER persisted. It is injected at runtime by
  // SwapDatabase::setEncryptionKey() before decryptStoredSecret() is called.
  // Any "encKey" field in legacy records is ignored.

  return sm;
}

void SwapStateMachine::setEncryptionKey(const std::string& key) {
  m_encryptionKey = key;
}

bool SwapStateMachine::hasEncryptionKey() const {
  return !m_encryptionKey.empty();
}

void SwapStateMachine::decryptStoredSecret() {
  if (m_encryptionKey.empty()) return;

  auto unpack = [&](const std::vector<uint8_t>& blob, Crypto::SecretKey& out) -> bool {
    if (blob.size() < CHACHA8_NONCE_SIZE + SALT_SIZE + 32 + TAG_SIZE) return false;
    SwapSecretEncryption::EncryptedSecret encrypted;
    std::memcpy(encrypted.nonce.data(), blob.data(), CHACHA8_NONCE_SIZE);
    std::memcpy(encrypted.salt.data(),  blob.data() + CHACHA8_NONCE_SIZE, SALT_SIZE);
    encrypted.ciphertext.assign(blob.begin() + CHACHA8_NONCE_SIZE + SALT_SIZE,
                                blob.begin() + CHACHA8_NONCE_SIZE + SALT_SIZE + 32);
    std::memcpy(encrypted.tag.data(), blob.data() + CHACHA8_NONCE_SIZE + SALT_SIZE + 32, TAG_SIZE);
    return SwapSecretEncryption::decrypt(encrypted, m_encryptionKey, out);
  };

  restoreNoteEscrowSecrets(m_params.noteEscrow, unpack);

  if (!m_params.encBlob.empty() && unpack(m_params.encBlob, m_params.adaptorSecret)) {
    m_params.encBlob.clear();
  }
  if (!m_params.encSecKeyBlob.empty() && unpack(m_params.encSecKeyBlob, m_params.ourSwapSecKey)) {
    m_params.encSecKeyBlob.clear();
  }
  if (!m_params.encXmrSpendBlob.empty() && unpack(m_params.encXmrSpendBlob, m_params.xmrSpendSec)) {
    m_params.encXmrSpendBlob.clear();
  }
  if (!m_params.encXmrViewBlob.empty() && unpack(m_params.encXmrViewBlob, m_params.xmrViewSec)) {
    m_params.encXmrViewBlob.clear();
  }
  if (!m_params.encPeerXmrShareBlob.empty() && unpack(m_params.encPeerXmrShareBlob, m_params.peerXmrSpendShare)) {
    m_params.encPeerXmrShareBlob.clear();
  }
  if (!m_params.encRingNonceBlob.empty()) {
    Crypto::SecretKey ringNonceAsKey;
    if (unpack(m_params.encRingNonceBlob, ringNonceAsKey)) {
      std::memcpy(&m_params.ringOurRingNonceSec, &ringNonceAsKey, 32);
      m_params.encRingNonceBlob.clear();
    }
  }
  if (!m_params.encMusig2NonceBlob.empty()) {
    constexpr size_t MUSIG2_SEC_NONCE_SIZE = sizeof(Crypto::Musig2SecNonce);
    bool decrypted = false;
    if (m_params.encMusig2NonceBlob.size() >=
        CHACHA8_NONCE_SIZE + SALT_SIZE + MUSIG2_SEC_NONCE_SIZE + TAG_SIZE) {
      SwapSecretEncryption::EncryptedSecret encrypted;
      std::memcpy(encrypted.nonce.data(), m_params.encMusig2NonceBlob.data(), CHACHA8_NONCE_SIZE);
      std::memcpy(encrypted.salt.data(),
                  m_params.encMusig2NonceBlob.data() + CHACHA8_NONCE_SIZE, SALT_SIZE);
      encrypted.ciphertext.assign(
          m_params.encMusig2NonceBlob.begin() + CHACHA8_NONCE_SIZE + SALT_SIZE,
          m_params.encMusig2NonceBlob.begin() + CHACHA8_NONCE_SIZE + SALT_SIZE + MUSIG2_SEC_NONCE_SIZE);
      std::memcpy(encrypted.tag.data(),
                  m_params.encMusig2NonceBlob.data() + CHACHA8_NONCE_SIZE + SALT_SIZE + MUSIG2_SEC_NONCE_SIZE,
                  TAG_SIZE);
      decrypted = SwapSecretEncryption::decrypt(
          encrypted, m_encryptionKey,
          reinterpret_cast<uint8_t*>(&m_params.musig2.ourSecNonce),
          MUSIG2_SEC_NONCE_SIZE);
    }
    if (decrypted) {
      m_params.encMusig2NonceBlob.clear();
    } else {
      // Fail closed: the pre-sig round's secret nonce is unrecoverable.
      // Reset ALL pre-sig progress so the round restarts with a fresh nonce
      // rather than proceeding with a zeroed one (signing with a zero nonce
      // leaks the swap key). The peer will reject any conflicting nonce
      // value, so worst case the swap is stuck until the timelock refund.
      m_params.encMusig2NonceBlob.clear();
      std::memset(&m_params.musig2.ourSecNonce, 0, sizeof(Crypto::Musig2SecNonce));
      std::memset(&m_params.musig2.ourPubNonce, 0, sizeof(Crypto::Musig2PubNonce));
      std::memset(&m_params.musig2.ourPartialSig, 0, sizeof(Crypto::Musig2PartialSig));
      m_params.musig2.nonceGenerated = false;
      m_params.musig2.sessionInitialized = false;
      m_params.musig2.nonceSent = false;
      m_params.musig2.partialSigGenerated = false;
      m_params.musig2.partialSigSent = false;
      m_params.musig2.peerPartialSigVerified = false;
    }
  }
}

} // namespace XfgSwap
