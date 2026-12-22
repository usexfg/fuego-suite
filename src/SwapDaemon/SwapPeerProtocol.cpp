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

#include "SwapPeerProtocol.h"
#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "Crypto/CrossCurveDleq.h"
#include "crypto/hash.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>
#include <stdexcept>

namespace XfgSwap {

// ── helpers ──────────────────────────────────────────────────────────

template <typename T>
static std::string podHex(const T& pod) {
  return Common::toHex(&pod, sizeof(pod));
}

template <typename T>
static bool hexPod(const std::string& hex, T& pod) {
  return Common::podFromHex(hex, pod);
}

// Serialize the Musig2PubNonce (2 × EllipticCurvePoint = 64 bytes).
static std::string nonceToHex(const Crypto::Musig2PubNonce& n) {
  return Common::toHex(&n, sizeof(n));
}

static bool hexToNonce(const std::string& hex, Crypto::Musig2PubNonce& n) {
  return Common::podFromHex(hex, n);
}

// Serialize the Musig2PartialSig (EllipticCurveScalar = 32 bytes).
static std::string partialSigToHex(const Crypto::Musig2PartialSig& s) {
  return Common::toHex(&s, sizeof(s));
}

static bool hexToPartialSig(const std::string& hex, Crypto::Musig2PartialSig& s) {
  return Common::podFromHex(hex, s);
}

// Serialize the DLEQProof (2 × EllipticCurveScalar = 64 bytes).
static std::string dleqToHex(const Crypto::DLEQProof& p) {
  return Common::toHex(&p, sizeof(p));
}

static bool hexToDleq(const std::string& hex, Crypto::DLEQProof& p) {
  return Common::podFromHex(hex, p);
}

// Ring descriptor wire encoding: indices as concatenated 8-hex LE values,
// public keys as concatenated 64-hex values. Fixed widths keep the format
// unambiguous for both the binary digest and JSON payloads.
static std::string encodeIndices(const std::vector<uint32_t>& indices) {
  std::string out;
  out.reserve(indices.size() * 8);
  for (uint32_t v : indices) out += Common::toHex(&v, sizeof(v));
  return out;
}

static bool decodeIndices(const std::string& hex, std::vector<uint32_t>& indices) {
  indices.clear();
  if (hex.size() % 8 != 0) return false;
  for (size_t off = 0; off < hex.size(); off += 8) {
    uint32_t v = 0;
    if (!Common::podFromHex(hex.substr(off, 8), v)) return false;
    indices.push_back(v);
  }
  return true;
}

static std::string encodePubKeys(const std::vector<Crypto::PublicKey>& keys) {
  std::string out;
  out.reserve(keys.size() * 64);
  for (const auto& k : keys) out += Common::toHex(&k, sizeof(k));
  return out;
}

static bool decodePubKeys(const std::string& hex, std::vector<Crypto::PublicKey>& keys) {
  keys.clear();
  if (hex.size() % 64 != 0) return false;
  for (size_t off = 0; off < hex.size(); off += 64) {
    Crypto::PublicKey k{};
    if (!Common::podFromHex(hex.substr(off, 64), k)) return false;
    keys.push_back(k);
  }
  return true;
}

template <typename T>
static std::string encodePods(const std::vector<T>& values) {
  std::string out;
  out.reserve(values.size() * sizeof(T) * 2);
  for (const T& v : values) out += Common::toHex(&v, sizeof(T));
  return out;
}

template <typename T>
static bool decodePods(const std::string& hex, std::vector<T>& values) {
  values.clear();
  const size_t width = sizeof(T) * 2;
  if (hex.size() % width != 0 || hex.size() / width > MAX_NOTE_MESSAGE_ENTRIES) return false;
  for (size_t off = 0; off < hex.size(); off += width) {
    T v{};
    if (!Common::podFromHex(hex.substr(off, width), v)) return false;
    values.push_back(v);
  }
  return true;
}

static std::string encodeAmounts(const std::vector<uint64_t>& amounts) {
  std::string out;
  for (size_t i = 0; i < amounts.size(); ++i) out += (i ? "," : "") + std::to_string(amounts[i]);
  return out;
}

static bool decodeAmounts(const std::string& text, std::vector<uint64_t>& amounts) {
  amounts.clear();
  size_t start = 0;
  while (start <= text.size() && !text.empty()) {
    const size_t end = text.find(',', start);
    const std::string token = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (token.empty() || token.size() > 20 || token.find_first_not_of("0123456789") != std::string::npos) return false;
    if (token.size() > 1 && token[0] == '0') return false;
    const unsigned long long value = std::strtoull(token.c_str(), nullptr, 10);
    if (std::to_string(value) != token) return false;
    amounts.push_back(value);
    if (amounts.size() > MAX_NOTE_MESSAGE_ENTRIES) return false;
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return true;
}

static std::string encodeRingTable(const std::vector<std::vector<uint32_t>>& indices,
                                   const std::vector<std::vector<Crypto::PublicKey>>& keys,
                                   const std::vector<uint32_t>& real) {
  std::string out;
  for (size_t i = 0; i < indices.size(); ++i) {
    out += (i ? ";" : "") + std::to_string(real[i]) + ":" + encodeIndices(indices[i]) + ":" + encodePubKeys(keys[i]);
  }
  return out;
}

static bool decodeRingTable(const std::string& text, std::vector<std::vector<uint32_t>>& indices,
                            std::vector<std::vector<Crypto::PublicKey>>& keys, std::vector<uint32_t>& real) {
  indices.clear();
  keys.clear();
  real.clear();
  size_t start = 0;
  while (start <= text.size() && !text.empty()) {
    const size_t end = text.find(';', start);
    const std::string entry = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    const size_t first = entry.find(':');
    const size_t second = first == std::string::npos ? std::string::npos : entry.find(':', first + 1);
    if (second == std::string::npos) return false;
    const std::string realText = entry.substr(0, first);
    if (realText.empty() || realText.size() > 9 || realText.find_first_not_of("0123456789") != std::string::npos) return false;
    std::vector<uint32_t> ringIndices;
    std::vector<Crypto::PublicKey> ringKeys;
    if (!decodeIndices(entry.substr(first + 1, second - first - 1), ringIndices) ||
        !decodePubKeys(entry.substr(second + 1), ringKeys) || ringIndices.size() != ringKeys.size() ||
        ringKeys.empty() || ringKeys.size() > MAX_NOTE_RING_MEMBERS)
      return false;
    const uint32_t realIndex = static_cast<uint32_t>(std::strtoul(realText.c_str(), nullptr, 10));
    if (realIndex >= ringKeys.size()) return false;
    indices.push_back(ringIndices);
    keys.push_back(ringKeys);
    real.push_back(realIndex);
    if (indices.size() > MAX_NOTE_MESSAGE_ENTRIES) return false;
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return true;
}

static bool decodeRound(const Common::JsonValue& payload, uint8_t& round) {
  if (!payload.contains("round") || !payload("round").isInteger()) return false;
  const int64_t value = payload("round").getInteger();
  if (value < 0 || value > 1) return false;
  round = static_cast<uint8_t>(value);
  return true;
}

// ── digest / sign / verify ───────────────────────────────────────────
//
// Canonical layout (length-prefix-free; types are fixed-size or have a
// type-determined order, so concatenation is unambiguous):
//   1 byte    msg.type
//   4 bytes   little-endian length of swapId
//   N bytes   swapId
//   ...       payload fields in struct-declaration order, raw bytes
//
// Anything outside the union for the message's type is excluded.

// Bound into every version-2 key exchange signature. A peer that builds claim
// and refund outputs by another rule (before the v11 note rule) signs a digest
// without it, so its key exchange is refused before either side funds.
static constexpr uint8_t kNoteSettlementMarker = 0x13;

static void appendU32LE(std::vector<uint8_t>& buf, uint32_t v) {
  buf.push_back(static_cast<uint8_t>(v & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

static void appendU64LE(std::vector<uint8_t>& buf, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i)
    buf.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff));
}

template <typename T>
static void appendPod(std::vector<uint8_t>& buf, const T& v) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
  buf.insert(buf.end(), p, p + sizeof(T));
}

Crypto::Hash peerMessageDigest(const PeerMessage& msg) {
  std::vector<uint8_t> buf;
  buf.reserve(1 + 4 + msg.swapId.size() + 128);
  buf.push_back(static_cast<uint8_t>(msg.type));
  appendU32LE(buf, static_cast<uint32_t>(msg.swapId.size()));
  buf.insert(buf.end(), msg.swapId.begin(), msg.swapId.end());

  switch (msg.type) {
    case PeerMessageType::KEY_EXCHANGE:
      appendPod(buf, msg.keyExchange.swapPubKey);
      if (msg.keyExchange.amountProtocolVersion == 2) {
        buf.push_back(2);
        buf.push_back(static_cast<uint8_t>(msg.keyExchange.pair));
        appendU64LE(buf, msg.keyExchange.xfgAmount);
        const auto amountBytes = atomicAmountToBigEndian(msg.keyExchange.ctrAmount);
        buf.insert(buf.end(), amountBytes.begin(), amountBytes.end());
        buf.push_back(kNoteSettlementMarker);
      }
      break;
    case PeerMessageType::ADAPTOR_EXCHANGE:
      appendPod(buf, msg.adaptorExchange.adaptorPoint);
      appendPod(buf, msg.adaptorExchange.adaptorDleqQ);
      appendPod(buf, msg.adaptorExchange.dleqProof);
      appendPod(buf, msg.adaptorExchange.htlcHashLock);
      // PTLC extension — covered by digest when non-default, preserves HTLC compat
      {
        Crypto::PublicKey zero{}; std::memset(&zero, 0, sizeof(zero));
        bool ptlcPointNonZero = std::memcmp(&msg.adaptorExchange.ptlcPoint, &zero, sizeof(zero)) != 0;
        bool usePtlcFields = msg.adaptorExchange.lockType != SwapLockType::HTLC ||
                             ptlcPointNonZero ||
                             msg.adaptorExchange.requirePtlc;
        if (usePtlcFields) {
          uint8_t lt = static_cast<uint8_t>(msg.adaptorExchange.lockType);
          buf.push_back(lt);
          appendPod(buf, msg.adaptorExchange.ptlcPoint);
          buf.push_back(msg.adaptorExchange.requirePtlc ? 1 : 0);
        }
        // Cross-curve extension — length-prefixed string, covered whenever it
        // carries data or the other extension fields are covered. When every
        // field is default/empty the digest matches pre-extension peers.
        const bool hasClaimKey = !msg.adaptorExchange.ctrClaimPubKeyHex.empty();
        const bool hasCrossCurveProof = !msg.adaptorExchange.crossCurveProof.empty();
        if ((hasClaimKey || hasCrossCurveProof) && !usePtlcFields) {
          buf.push_back(static_cast<uint8_t>(msg.adaptorExchange.lockType));
          appendPod(buf, msg.adaptorExchange.ptlcPoint);
          buf.push_back(msg.adaptorExchange.requirePtlc ? 1 : 0);
        }
        if (!msg.adaptorExchange.secpPubHex.empty() || usePtlcFields || hasClaimKey || hasCrossCurveProof) {
          appendU32LE(buf, static_cast<uint32_t>(msg.adaptorExchange.secpPubHex.size()));
          buf.insert(buf.end(), msg.adaptorExchange.secpPubHex.begin(),
                     msg.adaptorExchange.secpPubHex.end());
        }
        // Claim-key extension: every earlier extension field is encoded above
        // whenever it is present, so the tagged segment cannot be re-parsed
        // as one of them.
        if (hasClaimKey) {
          buf.push_back(0xC1);
          appendU32LE(buf, static_cast<uint32_t>(msg.adaptorExchange.ctrClaimPubKeyHex.size()));
          buf.insert(buf.end(), msg.adaptorExchange.ctrClaimPubKeyHex.begin(),
                     msg.adaptorExchange.ctrClaimPubKeyHex.end());
        }
        if (hasCrossCurveProof) {
          buf.push_back(0xC2);
          appendU32LE(buf, static_cast<uint32_t>(msg.adaptorExchange.crossCurveProof.size()));
          buf.insert(buf.end(), msg.adaptorExchange.crossCurveProof.begin(),
                     msg.adaptorExchange.crossCurveProof.end());
        }
      }
      break;
    case PeerMessageType::NONCE_EXCHANGE:
      appendPod(buf, msg.nonceExchange.pubNonce);
      break;
    case PeerMessageType::PARTIAL_SIG:
      appendPod(buf, msg.partialSig.partialSig);
      break;
    case PeerMessageType::ESCROW_FUNDED:
      appendPod(buf, msg.escrowFunded.escrowTxHash);
      break;
    case PeerMessageType::RING_ROUND1:
      appendPod(buf, msg.ringRound1.partialKeyImage);
      appendPod(buf, msg.ringRound1.ringNoncePub);
      appendPod(buf, msg.ringRound1.ringNonceHp);
      appendU32LE(buf, static_cast<uint32_t>(msg.ringRound1.ringGlobalIndices.size()));
      for (uint32_t idx : msg.ringRound1.ringGlobalIndices) appendU32LE(buf, idx);
      for (const auto& key : msg.ringRound1.ringPubKeys) appendPod(buf, key);
      buf.push_back(msg.ringRound1.janusFiller ? 1 : 0);
      break;
    case PeerMessageType::RING_ROUND2:
      appendPod(buf, msg.ringRound2.partialResponse);
      break;
    case PeerMessageType::SECRET_REVEAL:
      appendPod(buf, msg.secretReveal.adaptorSecret);
      if (!msg.secretReveal.claimTxId.empty()) {
        buf.insert(buf.end(), msg.secretReveal.claimTxId.begin(),
                   msg.secretReveal.claimTxId.end());
      }
      break;
    case PeerMessageType::AFK_CLAIM:
      // Length-prefixed strings: prevents cross-field concatenation ambiguity.
      appendU32LE(buf, static_cast<uint32_t>(msg.afkClaim.ctrLockTxId.size()));
      buf.insert(buf.end(), msg.afkClaim.ctrLockTxId.begin(), msg.afkClaim.ctrLockTxId.end());
      appendU32LE(buf, static_cast<uint32_t>(msg.afkClaim.payoutAddress.size()));
      buf.insert(buf.end(), msg.afkClaim.payoutAddress.begin(), msg.afkClaim.payoutAddress.end());
      appendU32LE(buf, static_cast<uint32_t>(msg.afkClaim.finalSigHex.size()));
      buf.insert(buf.end(), msg.afkClaim.finalSigHex.begin(), msg.afkClaim.finalSigHex.end());
      break;
    case PeerMessageType::AFK_CLAIM_ACK:
      break;
    case PeerMessageType::CTR_LOCKED:
      appendU32LE(buf, static_cast<uint32_t>(msg.ctrLocked.lockRef.size()));
      buf.insert(buf.end(), msg.ctrLocked.lockRef.begin(), msg.ctrLocked.lockRef.end());
      appendU32LE(buf, msg.ctrLocked.lockOutputIndex);
      appendU32LE(buf, static_cast<uint32_t>(msg.ctrLocked.lockState.size()));
      buf.insert(buf.end(), msg.ctrLocked.lockState.begin(), msg.ctrLocked.lockState.end());
      break;
    case PeerMessageType::XMR_KEYS:
      appendPod(buf, msg.xmrKeys.spendPub);
      appendPod(buf, msg.xmrKeys.viewPub);
      appendPod(buf, msg.xmrKeys.viewSec);
      break;
    case PeerMessageType::XMR_SHARE_REVEAL:
      appendPod(buf, msg.xmrShareReveal.spendShare);
      break;
    case PeerMessageType::NOTE_TERMS:
      buf.push_back(msg.noteTerms.refundScheme);
      appendPod(buf, msg.noteTerms.refundKey);
      appendU32LE(buf, msg.noteTerms.refundHeight);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteTerms.amounts.size()));
      for (uint64_t amount : msg.noteTerms.amounts) appendU64LE(buf, amount);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteTerms.noteKeys.size()));
      for (const auto& key : msg.noteTerms.noteKeys) appendPod(buf, key);
      break;
    case PeerMessageType::NOTE_KEY_IMAGES:
      appendU32LE(buf, static_cast<uint32_t>(msg.noteKeyImages.images.size()));
      for (const auto& image : msg.noteKeyImages.images) appendPod(buf, image);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteKeyImages.proofs.size()));
      for (const auto& proof : msg.noteKeyImages.proofs) appendPod(buf, proof);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteKeyImages.adaptorHashed.size()));
      for (const auto& point : msg.noteKeyImages.adaptorHashed) appendPod(buf, point);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteKeyImages.adaptorProofs.size()));
      for (const auto& proof : msg.noteKeyImages.adaptorProofs) appendPod(buf, proof);
      break;
    case PeerMessageType::NOTE_RINGS:
      buf.push_back(msg.noteRound);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteRings.globalIndices.size()));
      for (size_t i = 0; i < msg.noteRings.globalIndices.size(); ++i) {
        appendU32LE(buf, i < msg.noteRings.realIndices.size() ? msg.noteRings.realIndices[i] : 0);
        appendU32LE(buf, static_cast<uint32_t>(msg.noteRings.globalIndices[i].size()));
        for (uint32_t index : msg.noteRings.globalIndices[i]) appendU32LE(buf, index);
        appendU32LE(buf, i < msg.noteRings.ringKeys.size() ? static_cast<uint32_t>(msg.noteRings.ringKeys[i].size()) : 0);
        if (i < msg.noteRings.ringKeys.size())
          for (const auto& key : msg.noteRings.ringKeys[i]) appendPod(buf, key);
      }
      appendU32LE(buf, static_cast<uint32_t>(msg.noteRings.payoutAddress.size()));
      buf.insert(buf.end(), msg.noteRings.payoutAddress.begin(), msg.noteRings.payoutAddress.end());
      break;
    case PeerMessageType::NOTE_NONCE_COMMIT:
      buf.push_back(msg.noteRound);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteNonceCommit.commitments.size()));
      for (const auto& commitment : msg.noteNonceCommit.commitments) appendPod(buf, commitment);
      break;
    case PeerMessageType::NOTE_NONCE_REVEAL:
      buf.push_back(msg.noteRound);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteNonceReveal.points.size()));
      for (const auto& point : msg.noteNonceReveal.points) appendPod(buf, point);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteNonceReveal.hashedPoints.size()));
      for (const auto& point : msg.noteNonceReveal.hashedPoints) appendPod(buf, point);
      appendU32LE(buf, static_cast<uint32_t>(msg.noteNonceReveal.proofs.size()));
      for (const auto& proof : msg.noteNonceReveal.proofs) appendPod(buf, proof);
      break;
    case PeerMessageType::FEE_PROOF:
      appendU32LE(buf, static_cast<uint32_t>(msg.feeProof.size()));
      buf.insert(buf.end(), msg.feeProof.begin(), msg.feeProof.end());
      break;
    case PeerMessageType::NOTE_PRESIG:
      buf.push_back(msg.noteRound);
      appendU32LE(buf, static_cast<uint32_t>(msg.notePresig.responses.size()));
      for (const auto& response : msg.notePresig.responses) appendPod(buf, response);
      break;
    case PeerMessageType::ABORT:
      break;
  }

  Crypto::Hash h;
  Crypto::cn_fast_hash(buf.data(), buf.size(), h);
  return h;
}

bool signPeerMessage(PeerMessage& msg,
                     const Crypto::PublicKey& pub,
                     const Crypto::SecretKey& sec) {
  Crypto::Hash digest = peerMessageDigest(msg);
  Crypto::generate_signature(digest, pub, sec, msg.signature);
  return true;
}

bool verifyPeerMessage(const PeerMessage& msg, const Crypto::PublicKey& pub) {
  Crypto::Hash digest = peerMessageDigest(msg);
  return Crypto::check_signature(digest, pub, msg.signature);
}

// ── serialize ────────────────────────────────────────────────────────

std::string serializePeerMessage(const PeerMessage& msg) {
  Common::JsonValue root(Common::JsonValue::OBJECT);
  root.insert("type", static_cast<int64_t>(static_cast<uint8_t>(msg.type)));
  root.insert("swapId", msg.swapId);

  Common::JsonValue payload(Common::JsonValue::OBJECT);

  switch (msg.type) {
    case PeerMessageType::KEY_EXCHANGE:
      payload.insert("swapPubKey", podHex(msg.keyExchange.swapPubKey));
      if (msg.keyExchange.amountProtocolVersion == 2) {
        payload.insert("amountProtocolVersion", static_cast<int64_t>(2));
        payload.insert("swapPeerProtocol", static_cast<int64_t>(msg.keyExchange.peerProtocolVersion));
        payload.insert("pair", static_cast<int64_t>(static_cast<uint8_t>(msg.keyExchange.pair)));
        payload.insert("xfgAmountAtomic", std::to_string(msg.keyExchange.xfgAmount));
        payload.insert("ctrAmountAtomic", atomicAmountToString(msg.keyExchange.ctrAmount));
      }
      break;

    case PeerMessageType::ADAPTOR_EXCHANGE:
      payload.insert("adaptorPoint", podHex(msg.adaptorExchange.adaptorPoint));
      payload.insert("adaptorDleqQ", podHex(msg.adaptorExchange.adaptorDleqQ));
      payload.insert("dleqProof", dleqToHex(msg.adaptorExchange.dleqProof));
      payload.insert("htlcHashLock", podHex(msg.adaptorExchange.htlcHashLock));
      payload.insert("lockType", static_cast<int64_t>(static_cast<uint8_t>(msg.adaptorExchange.lockType)));
      payload.insert("ptlcPoint", podHex(msg.adaptorExchange.ptlcPoint));
      payload.insert("requirePtlc", static_cast<int64_t>(msg.adaptorExchange.requirePtlc ? 1 : 0));
      payload.insert("secpPubHex", msg.adaptorExchange.secpPubHex);
      if (!msg.adaptorExchange.ctrClaimPubKeyHex.empty())
        payload.insert("ctrClaimPubKey", msg.adaptorExchange.ctrClaimPubKeyHex);
      if (!msg.adaptorExchange.crossCurveProof.empty())
        payload.insert("crossCurveProof", Common::toHex(msg.adaptorExchange.crossCurveProof));
      break;

    case PeerMessageType::NONCE_EXCHANGE:
      payload.insert("pubNonce", nonceToHex(msg.nonceExchange.pubNonce));
      break;

    case PeerMessageType::PARTIAL_SIG:
      payload.insert("partialSig", partialSigToHex(msg.partialSig.partialSig));
      break;

    case PeerMessageType::ESCROW_FUNDED:
      payload.insert("escrowTxHash", podHex(msg.escrowFunded.escrowTxHash));
      break;

    case PeerMessageType::RING_ROUND1:
      payload.insert("partialKeyImage", podHex(msg.ringRound1.partialKeyImage));
      payload.insert("ringNoncePub", podHex(msg.ringRound1.ringNoncePub));
      payload.insert("ringNonceHp", podHex(msg.ringRound1.ringNonceHp));
      payload.insert("ringGlobalIndices", encodeIndices(msg.ringRound1.ringGlobalIndices));
      payload.insert("ringPubKeys", encodePubKeys(msg.ringRound1.ringPubKeys));
      payload.insert("janusFiller", Common::JsonValue(msg.ringRound1.janusFiller));
      break;

    case PeerMessageType::RING_ROUND2:
      payload.insert("partialResponse", podHex(msg.ringRound2.partialResponse));
      break;

    case PeerMessageType::SECRET_REVEAL:
      payload.insert("adaptorSecret", podHex(msg.secretReveal.adaptorSecret));
      if (!msg.secretReveal.claimTxId.empty())
        payload.insert("claimTxId", msg.secretReveal.claimTxId);
      break;

    case PeerMessageType::AFK_CLAIM:
      payload.insert("ctrLockTxId", msg.afkClaim.ctrLockTxId);
      payload.insert("payoutAddress", msg.afkClaim.payoutAddress);
      payload.insert("finalSigHex", msg.afkClaim.finalSigHex);
      break;

    case PeerMessageType::AFK_CLAIM_ACK:
      break;

    case PeerMessageType::CTR_LOCKED:
      payload.insert("lockRef", msg.ctrLocked.lockRef);
      payload.insert("lockOutputIndex", static_cast<int64_t>(msg.ctrLocked.lockOutputIndex));
      payload.insert("lockState", msg.ctrLocked.lockState);
      break;

    case PeerMessageType::XMR_KEYS:
      payload.insert("spendPub", podHex(msg.xmrKeys.spendPub));
      payload.insert("viewPub", podHex(msg.xmrKeys.viewPub));
      payload.insert("viewSec", podHex(msg.xmrKeys.viewSec));
      break;

    case PeerMessageType::XMR_SHARE_REVEAL:
      payload.insert("spendShare", podHex(msg.xmrShareReveal.spendShare));
      break;

    case PeerMessageType::NOTE_TERMS:
      payload.insert("refundScheme", static_cast<int64_t>(msg.noteTerms.refundScheme));
      payload.insert("refundKey", podHex(msg.noteTerms.refundKey));
      payload.insert("refundHeight", static_cast<int64_t>(msg.noteTerms.refundHeight));
      payload.insert("amounts", encodeAmounts(msg.noteTerms.amounts));
      payload.insert("noteKeys", encodePods(msg.noteTerms.noteKeys));
      break;

    case PeerMessageType::NOTE_KEY_IMAGES:
      payload.insert("images", encodePods(msg.noteKeyImages.images));
      payload.insert("proofs", encodePods(msg.noteKeyImages.proofs));
      payload.insert("adaptorHashed", encodePods(msg.noteKeyImages.adaptorHashed));
      payload.insert("adaptorProofs", encodePods(msg.noteKeyImages.adaptorProofs));
      break;

    case PeerMessageType::NOTE_RINGS:
      payload.insert("round", static_cast<int64_t>(msg.noteRound));
      payload.insert("rings", encodeRingTable(msg.noteRings.globalIndices, msg.noteRings.ringKeys, msg.noteRings.realIndices));
      payload.insert("payoutAddress", msg.noteRings.payoutAddress);
      break;

    case PeerMessageType::NOTE_NONCE_COMMIT:
      payload.insert("round", static_cast<int64_t>(msg.noteRound));
      payload.insert("commitments", encodePods(msg.noteNonceCommit.commitments));
      break;

    case PeerMessageType::NOTE_NONCE_REVEAL:
      payload.insert("round", static_cast<int64_t>(msg.noteRound));
      payload.insert("points", encodePods(msg.noteNonceReveal.points));
      payload.insert("hashedPoints", encodePods(msg.noteNonceReveal.hashedPoints));
      payload.insert("proofs", encodePods(msg.noteNonceReveal.proofs));
      break;

    case PeerMessageType::FEE_PROOF:
      payload.insert("proof", msg.feeProof);
      break;

    case PeerMessageType::NOTE_PRESIG:
      payload.insert("round", static_cast<int64_t>(msg.noteRound));
      payload.insert("responses", encodePods(msg.notePresig.responses));
      break;

    case PeerMessageType::ABORT:
      break;
  }

  root.insert("payload", payload);
  root.insert("signature", podHex(msg.signature));
  return root.toString();
}

// ── deserialize ──────────────────────────────────────────────────────

bool deserializePeerMessage(const std::string& json, PeerMessage& msg) {
  try {
    Common::JsonValue root = Common::JsonValue::fromString(json);
    if (!root.isObject()) return false;

    msg.type = static_cast<PeerMessageType>(
        static_cast<uint8_t>(root("type").getInteger()));
    msg.swapId = root("swapId").getString();

    if (!root.contains("payload")) return false;
    const auto& p = root("payload");

    switch (msg.type) {
      case PeerMessageType::KEY_EXCHANGE:
        if (!hexPod(p("swapPubKey").getString(), msg.keyExchange.swapPubKey))
          return false;
        if (p.contains("amountProtocolVersion")) {
          if (!p("amountProtocolVersion").isInteger() ||
              p("amountProtocolVersion").getInteger() != 2 ||
              !p.contains("pair") || !p("pair").isInteger() ||
              !p.contains("xfgAmountAtomic") || !p.contains("ctrAmountAtomic"))
            return false;
          if (!p.contains("swapPeerProtocol") || !p("swapPeerProtocol").isInteger() ||
              p("swapPeerProtocol").getInteger() != SWAP_PEER_PROTOCOL_VERSION)
            return false;
          msg.keyExchange.peerProtocolVersion = SWAP_PEER_PROTOCOL_VERSION;
          const int64_t pairId = p("pair").getInteger();
          if (pairId < 0 || pairId > 255 || !isKnownSwapPair(static_cast<uint8_t>(pairId)))
            return false;
          msg.keyExchange.amountProtocolVersion = 2;
          msg.keyExchange.pair = static_cast<SwapPair>(pairId);
          const std::string xfgText = p("xfgAmountAtomic").getString();
          AtomicAmount xfgWide = 0;
          if (!parseAtomicAmount(xfgText, xfgWide) ||
              !atomicAmountToUint64(xfgWide, msg.keyExchange.xfgAmount) ||
              !parseAtomicAmount(p("ctrAmountAtomic").getString(), msg.keyExchange.ctrAmount))
            return false;
        }
        break;

      case PeerMessageType::ADAPTOR_EXCHANGE:
        if (!hexPod(p("adaptorPoint").getString(), msg.adaptorExchange.adaptorPoint))
          return false;
        if (!hexPod(p("adaptorDleqQ").getString(), msg.adaptorExchange.adaptorDleqQ))
          return false;
        if (!hexToDleq(p("dleqProof").getString(), msg.adaptorExchange.dleqProof))
          return false;
        if (p.contains("htlcHashLock") && !p("htlcHashLock").getString().empty()) {
          if (!hexPod(p("htlcHashLock").getString(), msg.adaptorExchange.htlcHashLock))
            return false;
        }
        if (p.contains("lockType") && p("lockType").isInteger()) {
          int64_t lt = p("lockType").getInteger();
          if (lt >= 0 && lt <= 2) msg.adaptorExchange.lockType = static_cast<SwapLockType>(static_cast<uint8_t>(lt));
        }
        if (p.contains("ptlcPoint") && !p("ptlcPoint").getString().empty()) {
          if (!hexPod(p("ptlcPoint").getString(), msg.adaptorExchange.ptlcPoint))
            return false;
        }
        if (p.contains("requirePtlc") && p("requirePtlc").isInteger()) {
          msg.adaptorExchange.requirePtlc = p("requirePtlc").getInteger() != 0;
        }
        if (p.contains("secpPubHex") && p("secpPubHex").isString()) {
          msg.adaptorExchange.secpPubHex = p("secpPubHex").getString();
        }
        if (p.contains("ctrClaimPubKey") && p("ctrClaimPubKey").isString()) {
          msg.adaptorExchange.ctrClaimPubKeyHex = p("ctrClaimPubKey").getString();
          if (msg.adaptorExchange.ctrClaimPubKeyHex.size() != 66) return false;
        }
        if (p.contains("crossCurveProof") && p("crossCurveProof").isString()) {
          const std::string& proofHex = p("crossCurveProof").getString();
          if (proofHex.empty() || proofHex.size() > 2 * CrossCurveDleq::MAX_PROOF_BYTES ||
              !Common::fromHex(proofHex, msg.adaptorExchange.crossCurveProof))
            return false;
        }
        // For pure PTLC, ptlcPoint duplicates adaptorPoint if not explicitly set
        {
          Crypto::PublicKey zero{}; std::memset(&zero, 0, sizeof(zero));
          if (std::memcmp(&msg.adaptorExchange.ptlcPoint, &zero, sizeof(zero)) == 0 &&
              msg.adaptorExchange.lockType == SwapLockType::PTLC) {
            msg.adaptorExchange.ptlcPoint = msg.adaptorExchange.adaptorPoint;
          }
        }
        break;

      case PeerMessageType::NONCE_EXCHANGE:
        if (!hexToNonce(p("pubNonce").getString(), msg.nonceExchange.pubNonce))
          return false;
        break;

      case PeerMessageType::PARTIAL_SIG:
        if (!hexToPartialSig(p("partialSig").getString(), msg.partialSig.partialSig))
          return false;
        break;

      case PeerMessageType::ESCROW_FUNDED:
        if (!hexPod(p("escrowTxHash").getString(), msg.escrowFunded.escrowTxHash))
          return false;
        break;

      case PeerMessageType::RING_ROUND1:
        if (!hexPod(p("partialKeyImage").getString(), msg.ringRound1.partialKeyImage))
          return false;
        if (!hexPod(p("ringNoncePub").getString(), msg.ringRound1.ringNoncePub))
          return false;
        if (!hexPod(p("ringNonceHp").getString(), msg.ringRound1.ringNonceHp))
          return false;
        if (!p.contains("ringGlobalIndices") || !p.contains("ringPubKeys"))
          return false;
        if (!decodeIndices(p("ringGlobalIndices").getString(), msg.ringRound1.ringGlobalIndices))
          return false;
        if (!decodePubKeys(p("ringPubKeys").getString(), msg.ringRound1.ringPubKeys))
          return false;
        if (msg.ringRound1.ringGlobalIndices.size() != msg.ringRound1.ringPubKeys.size())
          return false;
        if (!p.contains("janusFiller") || !p("janusFiller").isBool())
          return false;
        msg.ringRound1.janusFiller = p("janusFiller").getBool();
        break;

      case PeerMessageType::RING_ROUND2:
        if (!hexPod(p("partialResponse").getString(), msg.ringRound2.partialResponse))
          return false;
        break;

      case PeerMessageType::SECRET_REVEAL:
        if (!hexPod(p("adaptorSecret").getString(), msg.secretReveal.adaptorSecret))
          return false;
        if (p.contains("claimTxId") && p("claimTxId").isString())
          msg.secretReveal.claimTxId = p("claimTxId").getString();
        break;

      case PeerMessageType::AFK_CLAIM:
        if (p.contains("ctrLockTxId") && p("ctrLockTxId").isString())
          msg.afkClaim.ctrLockTxId = p("ctrLockTxId").getString();
        if (p.contains("payoutAddress") && p("payoutAddress").isString())
          msg.afkClaim.payoutAddress = p("payoutAddress").getString();
        if (p.contains("finalSigHex") && p("finalSigHex").isString())
          msg.afkClaim.finalSigHex = p("finalSigHex").getString();
        break;

      case PeerMessageType::AFK_CLAIM_ACK:
        break;

      case PeerMessageType::CTR_LOCKED: {
        constexpr size_t MAX_LOCK_REF = 128;
        constexpr size_t MAX_LOCK_STATE = 1024;
        if (!p.contains("lockRef") || !p("lockRef").isString() ||
            !p.contains("lockOutputIndex") || !p("lockOutputIndex").isInteger())
          return false;
        const int64_t outputIndex = p("lockOutputIndex").getInteger();
        if (outputIndex < 0 || outputIndex > static_cast<int64_t>(std::numeric_limits<uint32_t>::max()))
          return false;
        msg.ctrLocked.lockRef = p("lockRef").getString();
        msg.ctrLocked.lockOutputIndex = static_cast<uint32_t>(outputIndex);
        if (p.contains("lockState") && p("lockState").isString())
          msg.ctrLocked.lockState = p("lockState").getString();
        if (msg.ctrLocked.lockRef.empty() || msg.ctrLocked.lockRef.size() > MAX_LOCK_REF ||
            msg.ctrLocked.lockState.size() > MAX_LOCK_STATE)
          return false;
        break;
      }

      case PeerMessageType::XMR_KEYS:
        if (!hexPod(p("spendPub").getString(), msg.xmrKeys.spendPub)) return false;
        if (!hexPod(p("viewPub").getString(), msg.xmrKeys.viewPub)) return false;
        if (!hexPod(p("viewSec").getString(), msg.xmrKeys.viewSec)) return false;
        break;

      case PeerMessageType::XMR_SHARE_REVEAL:
        if (!hexPod(p("spendShare").getString(), msg.xmrShareReveal.spendShare)) return false;
        break;

      case PeerMessageType::NOTE_TERMS: {
        if (!p.contains("refundScheme") || !p("refundScheme").isInteger() || !p.contains("refundKey") ||
            !p("refundKey").isString() || !p.contains("refundHeight") ||
            !p("refundHeight").isInteger() || !p.contains("amounts") || !p("amounts").isString() ||
            !p.contains("noteKeys") || !p("noteKeys").isString())
          return false;
        const int64_t refundHeight = p("refundHeight").getInteger();
        if (refundHeight < 0 || refundHeight > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) return false;
        msg.noteTerms.refundHeight = static_cast<uint32_t>(refundHeight);
        const int64_t refundScheme = p("refundScheme").getInteger();
        if (refundScheme < 0 || refundScheme > UINT8_MAX ||
            !Crypto::isKnownSignatureScheme(static_cast<uint8_t>(refundScheme)))
          return false;
        msg.noteTerms.refundScheme = static_cast<uint8_t>(refundScheme);
        if (!hexPod(p("refundKey").getString(), msg.noteTerms.refundKey) ||
            !decodeAmounts(p("amounts").getString(), msg.noteTerms.amounts) ||
            !decodePods(p("noteKeys").getString(), msg.noteTerms.noteKeys) ||
            msg.noteTerms.amounts.size() != msg.noteTerms.noteKeys.size() || msg.noteTerms.amounts.empty())
          return false;
        break;
      }

      case PeerMessageType::NOTE_KEY_IMAGES:
        if (!p.contains("images") || !p("images").isString() || !p.contains("proofs") || !p("proofs").isString() ||
            !decodePods(p("images").getString(), msg.noteKeyImages.images) ||
            !decodePods(p("proofs").getString(), msg.noteKeyImages.proofs) ||
            msg.noteKeyImages.images.size() != msg.noteKeyImages.proofs.size() || msg.noteKeyImages.images.empty())
          return false;
        if (p.contains("adaptorHashed") || p.contains("adaptorProofs")) {
          if (!p.contains("adaptorHashed") || !p("adaptorHashed").isString() || !p.contains("adaptorProofs") ||
              !p("adaptorProofs").isString() ||
              !decodePods(p("adaptorHashed").getString(), msg.noteKeyImages.adaptorHashed) ||
              !decodePods(p("adaptorProofs").getString(), msg.noteKeyImages.adaptorProofs))
            return false;
        }
        if ((!msg.noteKeyImages.adaptorHashed.empty() || !msg.noteKeyImages.adaptorProofs.empty()) &&
            (msg.noteKeyImages.adaptorHashed.size() != msg.noteKeyImages.images.size() ||
             msg.noteKeyImages.adaptorProofs.size() != msg.noteKeyImages.images.size()))
          return false;
        break;

      case PeerMessageType::NOTE_RINGS:
        if (!decodeRound(p, msg.noteRound)) return false;
        if (!p.contains("rings") || !p("rings").isString() ||
            !decodeRingTable(p("rings").getString(), msg.noteRings.globalIndices, msg.noteRings.ringKeys,
                             msg.noteRings.realIndices) ||
            msg.noteRings.globalIndices.empty())
          return false;
        if (p.contains("payoutAddress") && p("payoutAddress").isString()) {
          msg.noteRings.payoutAddress = p("payoutAddress").getString();
          if (msg.noteRings.payoutAddress.size() > MAX_NOTE_PAYOUT_ADDRESS) return false;
        }
        break;

      case PeerMessageType::NOTE_NONCE_COMMIT:
        if (!decodeRound(p, msg.noteRound)) return false;
        if (!p.contains("commitments") || !p("commitments").isString() ||
            !decodePods(p("commitments").getString(), msg.noteNonceCommit.commitments) ||
            msg.noteNonceCommit.commitments.empty())
          return false;
        break;

      case PeerMessageType::NOTE_NONCE_REVEAL:
        if (!decodeRound(p, msg.noteRound)) return false;
        if (!p.contains("points") || !p("points").isString() || !p.contains("hashedPoints") ||
            !p("hashedPoints").isString() || !p.contains("proofs") || !p("proofs").isString() ||
            !decodePods(p("points").getString(), msg.noteNonceReveal.points) ||
            !decodePods(p("hashedPoints").getString(), msg.noteNonceReveal.hashedPoints) ||
            !decodePods(p("proofs").getString(), msg.noteNonceReveal.proofs) ||
            msg.noteNonceReveal.points.size() != msg.noteNonceReveal.hashedPoints.size() ||
            msg.noteNonceReveal.points.size() != msg.noteNonceReveal.proofs.size() ||
            msg.noteNonceReveal.points.empty())
          return false;
        break;

      case PeerMessageType::FEE_PROOF:
        if (!p.contains("proof") || !p("proof").isString() || p("proof").getString().size() > MAX_FEE_PROOF_TEXT)
          return false;
        msg.feeProof = p("proof").getString();
        break;

      case PeerMessageType::NOTE_PRESIG:
        if (!decodeRound(p, msg.noteRound)) return false;
        if (!p.contains("responses") || !p("responses").isString() ||
            !decodePods(p("responses").getString(), msg.notePresig.responses) || msg.notePresig.responses.empty())
          return false;
        break;

      case PeerMessageType::ABORT:
        break;

      default:
        return false;
    }

    if (!root.contains("signature")) {
      // Pre-auth wire format from before M2 — reject (no swaps were live on
      // mainnet so there are no legitimate unsigned messages in existence).
      return false;
    }
    if (!hexPod(root("signature").getString(), msg.signature)) return false;

    return true;
  } catch (const std::exception&) {
    return false;
  }
}

} // namespace XfgSwap
