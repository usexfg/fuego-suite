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
  NoteSwapSession(SwapParams& params, AddressParser parseAddress);

  // Funder (Bob): fixes the notes and the refund height.
  bool planAsFunder(uint32_t refundHeight, MsgNoteTerms& terms);
  std::vector<std::pair<std::string, uint64_t>> fundingDestinations() const;

  // Claimer (Alice): returns "" when the terms are acceptable, else the reason.
  std::string acceptTerms(const MsgNoteTerms& terms, uint64_t earliestRefundHeight, uint32_t currentHeight);

  // The messages the stored record already answers for, rebuilt without touching a secret.
  bool storedTerms(MsgNoteTerms& message) const;
  bool storedKeyImages(MsgNoteKeyImages& message) const;
  bool storedRings(MsgNoteRings& message) const;

  // Both: matches the mined funding transaction's outputs to the notes.
  bool recordFunding(const Crypto::Hash& fundingTxHash, const std::vector<NoteFundingOutput>& outputs);

  bool makeKeyImages(MsgNoteKeyImages& message);
  std::string acceptKeyImages(const MsgNoteKeyImages& message);

  bool proposeRings(const std::vector<SwapNoteRingMembers>& rings, const std::string& payoutAddress,
                    size_t minimumRingSize, MsgNoteRings& message);
  std::string acceptRings(const MsgNoteRings& message, size_t minimumRingSize);

  bool makeNonceCommit(MsgNoteNonceCommit& message);
  // A commitment of an older session is ignored; one of the current session must match
  // what is held. A newer session number means the peer started over: unless its
  // presignatures are already held, our session restarts under that number with fresh
  // nonces, and `restarted` is set so the caller commits again.
  std::string acceptNonceCommit(const MsgNoteNonceCommit& message, bool& restarted);
  bool makeNonceReveal(MsgNoteNonceReveal& message);
  std::string acceptNonceReveal(const MsgNoteNonceReveal& message);

  // Signs once per nonce; every later call returns the stored responses.
  bool makePresig(const MinimumFee& minimumFee, MsgNotePresig& message);
  std::string acceptPresig(const MsgNotePresig& message, const MinimumFee& minimumFee);

  // Claims of the swap notes, one group each, then the group of the fee notes.
  size_t claimCount() const;
  size_t groupCount() const;

  // The transaction of one group with adaptor-incomplete signatures, or complete ones once
  // `adaptorSecret` is known.
  bool spendTransaction(size_t group, const Crypto::SecretKey* adaptorSecret, CryptoNote::Transaction& tx);

  // Funder only: one transaction refunding every unspent note to `payoutAddress`.
  bool refundTransaction(const CryptoNote::AccountPublicAddress& payoutAddress, const MinimumFee& minimumFee,
                         CryptoNote::Transaction& tx);

  bool allImagesKnown() const;
  bool allPeerImagesAccepted() const;
  bool allCommitmentsAccepted() const;
  bool committed() const;
  bool nonceRevealed() const;
  bool ringsAgreed() const;
  bool allNoncesAccepted() const;
  bool allPeerPresigsAccepted() const;
  bool signedOurPresig() const;

private:
  struct SpendContext;

  Crypto::SwapNoteRole ourRole() const;
  Crypto::Hash binding() const;
  std::vector<std::vector<size_t>> spendGroups() const;
  bool buildSpendContext(const std::vector<size_t>& group, uint32_t groupIndex, bool feeGroup,
                         SpendContext& context) const;
  bool anyCommitmentExists() const;
  bool everyNote(bool (*holds)(const NoteEscrowNote&)) const;
  enum class SessionAge { Older, Current, Newer };
  SessionAge ageOf(uint32_t sessionNumber) const;
  MinimumFee fixedMinimumFee() const;
  void fixMinimumFee(const MinimumFee& minimumFee);
  bool noteChallenge(const SpendContext& context, size_t position, Crypto::SwapNoteRingChallenge& challenge) const;
  bool everyChallenge(std::vector<Crypto::SwapNoteRingChallenge>& challenges) const;
  void adoptNotes(const std::vector<SwapNote>& notes, const SwapNoteKeys& keys);

  SwapParams& m_params;
  AddressParser m_parseAddress;
};

}  // namespace XfgSwap
