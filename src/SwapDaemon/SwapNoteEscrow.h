// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "CryptoNote.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "crypto/SwapNote.h"
#include "crypto/SwapNoteRing.h"
#include "crypto/crypto.h"

namespace XfgSwap {

constexpr size_t MAX_SWAP_NOTES = 32;
// Escrow notes and fee notes together.
constexpr size_t MAX_ESCROW_RECORD_NOTES = 2 * MAX_SWAP_NOTES;
constexpr size_t CLAIM_FEE_TABLE_SIZE = 128;
constexpr uint64_t SWAP_NOTE_UNIT = 1000;

uint64_t maxSwapAmount();
bool planSwapNotes(uint64_t xfgAmount, std::vector<uint64_t>& amounts);

Crypto::Hash swapNoteBinding(const Crypto::Hash& swapId);
bool deriveSwapRefundKey(const Crypto::SecretKey& funderSwapSecret, const Crypto::Hash& swapId,
                         Crypto::SecretKey& refundSecret, Crypto::PublicKey& refundPublic);

struct SwapNote {
  Crypto::SwapNoteTerms terms;
  Crypto::PublicKey key;
  Crypto::Hash fundingTxId{};
  uint32_t outputIndex = 0;
  uint32_t globalIndex = 0;
  Crypto::KeyImage partyAImage;
  Crypto::KeyImage partyBImage;
  Crypto::KeyImage keyImage;
  Crypto::DLEQProof partyAProof;
  Crypto::DLEQProof partyBProof;
  bool imagesKnown = false;
};

struct SwapNoteKeys {
  Crypto::Hash binding;
  Crypto::PublicKey partyAKey;
  Crypto::PublicKey partyBKey;
  uint8_t refundScheme = Crypto::SIGNATURE_SCHEME_ED25519;
  Crypto::PublicKey refundKey;
  uint32_t refundHeight = 0;
};

bool deriveSwapNotes(const SwapNoteKeys& keys, const std::vector<uint64_t>& amounts, std::vector<SwapNote>& notes);

struct SwapNoteOffer {
  SwapNoteKeys keys;
  std::vector<uint64_t> amounts;
  std::vector<Crypto::PublicKey> noteKeys;
};

struct SwapNoteAgreement {
  Crypto::Hash binding;
  Crypto::PublicKey partyAKey;
  Crypto::PublicKey partyBKey;
  uint64_t xfgAmount = 0;
  uint32_t earliestRefundHeight = 0;
  uint32_t currentHeight = 0;
};

std::string swapNoteOfferRefusal(const SwapNoteOffer& offer, const SwapNoteAgreement& agreement);

// Party A signs with its swap secret plus the note tweak; party B with its swap secret alone.
bool ourPartialSecretOfNote(Crypto::SwapNoteRole role, const Crypto::SecretKey& swapSecret, const SwapNote& note,
                            Crypto::SecretKey& partialSecret);

bool computeOurNoteImage(SwapNote& note, Crypto::SwapNoteRole role, const Crypto::SecretKey& partialSecret);
bool partialPublicOfNote(const SwapNote& note, Crypto::SwapNoteRole role, Crypto::PublicKey& partialPublic);
bool checkPeerNoteImage(const SwapNote& note, Crypto::SwapNoteRole role);
bool joinNoteKeyImage(SwapNote& note);

struct SwapNoteSignerState {
  Crypto::Hash binding;
  uint32_t noteIndex = 0;
  Crypto::PublicKey noteKey;
  Crypto::SwapNoteNonce ourNonce;
  Crypto::Hash ourCommitment;
  Crypto::Hash peerCommitment;
  Crypto::SwapNoteNonce peerNonce;
  Crypto::DLEQProof ourProof;
  bool prepared = false;
  bool peerCommitmentKnown = false;
  bool nonceRevealed = false;
  bool peerNonceAccepted = false;
  bool nonceConsumed = false;
};

class SwapNoteSigner {
public:
  SwapNoteSigner(const Crypto::Hash& binding, uint32_t noteIndex, const Crypto::PublicKey& noteKey);
  explicit SwapNoteSigner(const SwapNoteSignerState& restored);

  bool prepare();
  Crypto::Hash commitment() const { return m_state.ourCommitment; }
  bool acceptPeerCommitment(const Crypto::Hash& commitment);
  bool revealNonce(Crypto::SwapNoteRole ourRole, Crypto::SwapNoteNonce& revealed, Crypto::DLEQProof& knowledgeProof);
  bool acceptPeerNonce(Crypto::SwapNoteRole peerRole, const Crypto::PublicKey& point, const Crypto::PublicKey& hashedPoint,
                       const Crypto::DLEQProof& knowledgeProof);
  bool partialResponse(const Crypto::EllipticCurveScalar& challenge, const Crypto::SecretKey& partialSecret,
                       Crypto::EllipticCurveScalar& response);
  bool readyForChallenge() const { return m_state.peerNonceAccepted && !m_state.nonceConsumed; }
  const SwapNoteSignerState& state() const { return m_state; }
  Crypto::SwapNoteNonce ourPublicNonce() const;
  Crypto::SwapNoteNonce peerPublicNonce() const;

private:
  SwapNoteSignerState m_state;
};

bool aggregateNoteNonces(const Crypto::SwapNoteNonce& ours, const Crypto::SwapNoteNonce& peers,
                         const Crypto::PublicKey& adaptorPoint, const Crypto::PublicKey& hashedAdaptor,
                         Crypto::PublicKey& aggregate, Crypto::PublicKey& aggregateHashed);

bool sumNoteNonces(const Crypto::SwapNoteNonce& ours, const Crypto::SwapNoteNonce& peers, Crypto::PublicKey& aggregate,
                   Crypto::PublicKey& aggregateHashed);

struct SwapNoteRingMembers {
  std::vector<uint32_t> globalIndices;
  std::vector<Crypto::PublicKey> keys;
  size_t realIndex = 0;
};

bool ringMembersAreSound(const SwapNoteRingMembers& ring, const SwapNote& note, size_t minimumRingSize);

struct SwapPayout {
  CryptoNote::AccountPublicAddress address;
  CryptoNote::KeyPair txKey;
  bool janusFiller = true;
};

using MinimumFee = std::function<uint64_t(size_t outputCount)>;

bool planSwapPayout(uint64_t inputTotal, const MinimumFee& minimumFee, std::vector<uint64_t>& payoutAmounts,
                    size_t otherOutputs = 0);
// A note is claimed by its own transaction, so it must cover that transaction's
// fee and still pay the smallest note.
bool noteCanPayItsClaim(uint64_t amount, const MinimumFee& minimumFee);

// Payout of one note cut into two unequal parts, each split into notes, the way
// a payment and its change are. The same seed always gives the same cut. A note
// too small to cut pays one part.
bool planSwapCut(uint64_t inputTotal, const MinimumFee& minimumFee, const Crypto::SecretKey& seed,
                 std::vector<uint64_t>& payoutAmounts);

bool swapClaimTxKey(const Crypto::SecretKey& ourSecret, const Crypto::PublicKey& peerPublic, const Crypto::Hash& binding,
                    const CryptoNote::AccountPublicAddress& destination, uint32_t noteIndex,
                    const std::vector<SwapNote>& spent, const std::vector<SwapNoteRingMembers>& rings,
                    CryptoNote::KeyPair& txKey);

bool buildSwapClaimSkeleton(const SwapNote& note, const SwapNoteRingMembers& ring, const SwapPayout& payout,
                            const MinimumFee& minimumFee, CryptoNote::Transaction& tx, Crypto::Hash& prefixHash);
bool attachNoteRingSignature(CryptoNote::Transaction& tx, const SwapNoteRingMembers& ring,
                             const std::vector<Crypto::Signature>& signature);
bool swapClaimVerifies(const CryptoNote::Transaction& tx, const SwapNoteRingMembers& ring);

bool makeNoteRingTerms(const Crypto::Hash& prefixHash, const SwapNoteRingMembers& ring, const SwapNote& note,
                       const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::PublicKey& aggregateNonce,
                       const Crypto::PublicKey& aggregateHashedNonce, Crypto::SwapNoteRingTerms& terms);

bool buildSwapRefund(const std::vector<SwapNote>& notes, const Crypto::SecretKey& refundSecret,
                     const SwapPayout& payout, const MinimumFee& minimumFee, CryptoNote::Transaction& tx);

constexpr uint32_t SWAP_FEE_SEND_WINDOW_BLOCKS = 24;
constexpr uint32_t SWAP_FEE_SEND_MARGIN_BLOCKS = 60;

bool planSwapFeeNotes(uint64_t protocolFee, uint64_t networkFee, std::vector<uint64_t>& amounts);
Crypto::Hash swapFeeNoteBinding(const Crypto::Hash& binding);
Crypto::Hash swapFeeTagBinding(const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::Hash& binding);
uint32_t swapFeeSendHeight(const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::Hash& binding,
                           uint32_t secretHeight, uint32_t refundHeight);
// Spends every fee note and pays `protocolFee` through tag 0x1D; no outputs.
bool buildSwapFeeSkeleton(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                          uint64_t protocolFee, uint64_t networkFee, const Crypto::Hash& tagBinding,
                          CryptoNote::Transaction& tx, Crypto::Hash& prefixHash);
bool buildSwapFeeReturnSkeleton(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                                const SwapPayout& payout, const MinimumFee& minimumFee, CryptoNote::Transaction& tx,
                                Crypto::Hash& prefixHash);
bool swapFeeNotesVerify(const CryptoNote::Transaction& tx, const std::vector<SwapNoteRingMembers>& rings);

}  // namespace XfgSwap
