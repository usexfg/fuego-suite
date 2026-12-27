// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <boost/multiprecision/cpp_int.hpp>

#include "CryptoNote.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "crypto/SwapNote.h"
#include "crypto/SwapNoteRing.h"
#include "crypto/crypto.h"

namespace XfgSwap {

constexpr size_t MAX_SWAP_NOTES = 32;
constexpr size_t CLAIM_FEE_TABLE_SIZE = 128;

constexpr uint64_t SWAP_FEE_NETWORK_NOTE = 10000;

// At least 1 XFG and at most two significant digits.
bool isRoundSwapSize(uint64_t xfgAmount);

struct SwapFeeQuote {
  uint64_t feeEach = 0;
  uint64_t protocolFee = 0;
  boost::multiprecision::uint256_t counterToLock = 0;
};

// The XFG fee is 1% of each side; the buyer pays theirs as a surcharge on the counterparty lock.
// The agreed price plus the counterparty's side of the swap fee, rounded up.
bool counterToLockFor(const boost::multiprecision::uint256_t& quoted, boost::multiprecision::uint256_t& lock);
bool quoteSwapFees(uint64_t xfgAmount, const boost::multiprecision::uint256_t& counterAmount, SwapFeeQuote& quote);

// The notes of one escrow: the swap notes, then the fee notes, the last of which pays the
// network fee of the fee transaction.
struct SwapNotePlan {
  std::vector<uint64_t> swapNotes;
  std::vector<uint64_t> feeNotes;
  uint64_t protocolFee = 0;

  std::vector<uint64_t> amounts() const;
  // Note indexes of each separately signed transaction: one claim per swap note, then the fee notes.
  std::vector<std::vector<size_t>> spendGroups() const;
};

bool planSwapNotes(uint64_t xfgAmount, SwapNotePlan& plan);

// The single place where swapd decides the protocol fee is settled before Alice locks her side.
// Until the fee design is final it reproduces today's behaviour: no fee transaction is required.

Crypto::Hash swapNoteBinding(const Crypto::Hash& swapId);
Crypto::Hash swapFeeBinding(const Crypto::Hash& swapId);
bool deriveSwapRefundKey(const Crypto::SecretKey& funderSwapSecret, const Crypto::Hash& swapId,
                         Crypto::SecretKey& refundSecret, Crypto::PublicKey& refundPublic);

struct SwapNote {
  Crypto::SwapNoteTerms terms;
  Crypto::PublicKey key;
  Crypto::Hash fundingTxId{};
  uint32_t outputIndex = 0;
  uint32_t globalIndex = 0;
  Crypto::KeyImage partyAImage{};
  Crypto::KeyImage partyBImage{};
  Crypto::KeyImage keyImage{};
  Crypto::DLEQProof partyAProof{};
  Crypto::DLEQProof partyBProof{};
  bool imagesKnown = false;
};

struct SwapNoteKeys {
  Crypto::Hash binding;
  Crypto::PublicKey partyAKey;
  Crypto::PublicKey partyBKey;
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

bool planSwapPayout(uint64_t inputTotal, const MinimumFee& minimumFee, std::vector<uint64_t>& payoutAmounts);
// Each group of one swap gets its own key, so its transactions publish nothing in common.
bool swapClaimTxKey(const Crypto::SecretKey& ourSecret, const Crypto::PublicKey& peerPublic, const Crypto::Hash& binding,
                    uint32_t group, const CryptoNote::AccountPublicAddress& destination, CryptoNote::KeyPair& txKey);

bool buildSwapClaimSkeleton(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                            const SwapPayout& payout, const MinimumFee& minimumFee, CryptoNote::Transaction& tx,
                            Crypto::Hash& prefixHash);
// Spends every fee note into no output: the AuntPoL tag claims `protocolFee` and the rest is the network fee.
bool buildSwapFeeSkeleton(const std::vector<SwapNote>& notes, const std::vector<SwapNoteRingMembers>& rings,
                          uint64_t protocolFee, const Crypto::Hash& feeBinding, CryptoNote::Transaction& tx,
                          Crypto::Hash& prefixHash);
bool attachNoteRingSignatures(CryptoNote::Transaction& tx, const std::vector<SwapNoteRingMembers>& rings,
                              const std::vector<std::vector<Crypto::Signature>>& signatures);
bool swapClaimVerifies(const CryptoNote::Transaction& tx, const std::vector<SwapNoteRingMembers>& rings);

bool makeNoteRingTerms(const Crypto::Hash& prefixHash, const SwapNoteRingMembers& ring, const SwapNote& note,
                       const Crypto::EllipticCurvePoint& sharedPoint, const Crypto::PublicKey& aggregateNonce,
                       const Crypto::PublicKey& aggregateHashedNonce, Crypto::SwapNoteRingTerms& terms);

bool buildSwapRefund(const std::vector<SwapNote>& notes, const Crypto::SecretKey& refundSecret,
                     const SwapPayout& payout, const MinimumFee& minimumFee, CryptoNote::Transaction& tx);

}  // namespace XfgSwap
