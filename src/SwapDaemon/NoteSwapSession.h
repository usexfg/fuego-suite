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

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "SwapDaemon/SwapPeerProtocol.h"
#include "SwapDaemon/SwapTypes.h"

namespace XfgSwap {

using AddressParser = std::function<bool(const std::string& text, CryptoNote::AccountPublicAddress& address)>;

struct NoteFundingOutput {
  Crypto::PublicKey key;
  uint64_t amount = 0;
  uint32_t outputIndex = 0;
  uint32_t globalIndex = 0;
};

// One party's side of a note-split escrow, driven by peer messages. Every
// method that changes the record returns without sending anything: the caller
// persists the swap first and sends the returned message afterwards, so a crash
// can lose a message but never repeat a signature.
class NoteSwapSession {
public:
  enum class Round : uint8_t { Claim = 0, CooperativeRefund = 1 };

  NoteSwapSession(SwapParams& params, AddressParser parseAddress, Round round = Round::Claim);

  // Funder (Bob): fixes the notes and the refund height.
  bool planAsFunder(uint32_t refundHeight, MsgNoteTerms& terms);
  std::vector<std::pair<std::string, uint64_t>> fundingDestinations(bool feeNotes) const;

  // Claimer (Alice): returns "" when the terms are acceptable, else the reason.
  std::string acceptTerms(const MsgNoteTerms& terms, uint64_t earliestRefundHeight, uint32_t currentHeight);

  // Both: matches the mined funding transaction's outputs to the notes.
  bool recordFunding(const Crypto::Hash& fundingTxHash, const std::vector<NoteFundingOutput>& outputs, bool feeNotes);

  bool makeKeyImages(MsgNoteKeyImages& message);
  std::string acceptKeyImages(const MsgNoteKeyImages& message);

  bool proposeRings(const std::vector<SwapNoteRingMembers>& rings, const std::string& payoutAddress,
                    size_t minimumRingSize, MsgNoteRings& message);
  std::string acceptRings(const MsgNoteRings& message, size_t minimumRingSize);

  bool makeNonceCommit(MsgNoteNonceCommit& message);
  // A commitment that differs from the one already held means the peer lost its
  // session and started over; unless a full presignature is already held, our session
  // restarts too, with fresh nonces, and `restarted` is set so the caller commits again.
  std::string acceptNonceCommit(const MsgNoteNonceCommit& message, bool& restarted);
  bool makeNonceReveal(MsgNoteNonceReveal& message);
  std::string acceptNonceReveal(const MsgNoteNonceReveal& message);

  bool makePresig(const MinimumFee& minimumFee, MsgNotePresig& message);
  std::string acceptPresig(const MsgNotePresig& message, const MinimumFee& minimumFee);

  // One transaction for each note, in note order. An escrow note has its own claim
  // or refund; every fee note carries the one transaction that spends them all.
  // Claim round without `adaptorSecret`: the signatures are adaptor-incomplete.
  bool claimTransactions(const Crypto::SecretKey* adaptorSecret, std::vector<CryptoNote::Transaction>& txs);

  // Funder only: one transaction refunding every unspent note to `payoutAddress`.
  bool refundTransaction(const CryptoNote::AccountPublicAddress& payoutAddress, const MinimumFee& minimumFee,
                         CryptoNote::Transaction& tx);

  // The height from which the fee transaction is sent by a side that learned the
  // adaptor secret at `secretHeight`; both sides draw the same delay.
  bool feeSendHeight(uint32_t secretHeight, uint32_t& height) const;

  bool allImagesKnown() const;
  bool ringsAgreed() const;
  bool allNoncesAccepted() const;
  bool allPeerPresigsAccepted() const;
  bool signedOurPresig() const;

private:
  struct ClaimContext;

  Crypto::SwapNoteRole ourRole() const;
  Crypto::Hash binding() const;
  std::vector<SwapNote> feeNotesOfSwap(const SwapNoteKeys& keys) const;
  bool buildClaimContext(ClaimContext& context) const;
  bool anyCommitmentExists() const;
  void restartAllSessions();
  MinimumFee fixedMinimumFee() const;
  NoteSigningRound& roundOf(NoteEscrowNote& entry) const;
  const NoteSigningRound& roundOf(const NoteEscrowNote& entry) const;
  std::string& payoutAddressOfRound() const;
  std::vector<uint64_t>& feeFloorsOfRound() const;
  bool proposesRings() const;
  void fixMinimumFee(const MinimumFee& minimumFee);
  bool noteChallenge(const ClaimContext& context, size_t index, Crypto::SwapNoteRingChallenge& challenge) const;
  void adoptNotes(const std::vector<SwapNote>& notes, const SwapNoteKeys& keys);

  SwapParams& m_params;
  AddressParser m_parseAddress;
  Round m_round;
};

}  // namespace XfgSwap
