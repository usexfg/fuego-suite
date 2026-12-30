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

#include "DynamicRingSize.h"
#include "crypto/crypto.h"
#include "SwapDaemon/SwapDaemon.h"

#include "SwapDaemon/AdaptorSwap.h"

#include <algorithm>
#include <cstring>

#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "SwapDaemon/NoteSwapSession.h"
#include "SwapDaemon/SwapFee.h"
#include "SwapDaemon/SwapPeerProtocol.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "crypto/crypto.h"

using namespace Logging;

namespace XfgSwap {

namespace {

constexpr uint32_t NOTE_FUNDING_CONFIRMATIONS = 10;
// Blocks between the decision to fund and the latest moment the buyer should
// need to lock: the funding's confirmations and a few for the fee and messages.
constexpr uint32_t NOTE_FUNDING_LEAD_BLOCKS = NOTE_FUNDING_CONFIRMATIONS + 4;
// A ring member may be as young as a wallet can spend. Waiting this long before
// the lock leaves every member as deep as the funding, so no shallower reorg can
// break a presigned claim.
constexpr uint32_t NOTE_CLAIM_RING_AGE =
    NOTE_FUNDING_CONFIRMATIONS - static_cast<uint32_t>(CryptoNote::parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE);
constexpr size_t NOTE_RING_DECOYS = CryptoNote::parameters::MAX_TX_MIXIN_SIZE;
constexpr size_t NOTE_RING_MINIMUM = CryptoNote::parameters::MIN_TX_MIXIN_SIZE;
constexpr uint32_t NOTE_LOCKED_RING_BLOCKS = 3;
// A funding the wallet was asked for after block n can be mined this far below n:
// a reorganisation that deep would also undo a funding the daemon treats as final.
constexpr uint32_t FUNDING_SEARCH_REORG_MARGIN = NOTE_FUNDING_CONFIRMATIONS;
// A transaction still in some pool can be mined until the pool forgets it.
constexpr uint32_t CLEAR_FUNDING_MIN_DEPTH =
    static_cast<uint32_t>(CryptoNote::parameters::CRYPTONOTE_MEMPOOL_TX_LIVETIME / CryptoNote::parameters::DIFFICULTY_TARGET) +
    FUNDING_SEARCH_REORG_MARGIN;

bool isZeroBytes(const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  uint8_t any = 0;
  for (size_t i = 0; i < size; ++i) any |= bytes[i];
  return any == 0;
}

template <typename T>
bool isZero(const T& value) { return isZeroBytes(&value, sizeof(value)); }

uint32_t fundingSearchStart(uint32_t intent) {
  return intent > FUNDING_SEARCH_REORG_MARGIN ? intent - FUNDING_SEARCH_REORG_MARGIN : 1;
}

bool fundingRecorded(const NoteEscrowRecord& record) { return !record.fundingBlockHash.empty(); }

// Whether the wallet was ever asked to send the funding of this group.
bool fundingAttempted(const SwapParams& params, bool feeNotes) {
  const NoteEscrowRecord& record = params.noteEscrow;
  return feeNotes ? record.feeFundingIntentHeight != 0 || !isZero(record.feeFundingTxHash)
                  : record.fundingIntentHeight != 0 || !isZero(params.escrowTxHash);
}

bool anyNoteFunded(const NoteEscrowRecord& record) {
  return std::any_of(record.notes.begin(), record.notes.end(), noteIsFunded);
}

std::vector<NoteFundingOutput> fundingOutputsOf(const SwapPayment& payment) {
  std::vector<NoteFundingOutput> outputs;
  for (const SwapPayment::Output& output : payment.outputs) {
    outputs.push_back({output.key, output.amount, output.outputIndex, output.globalIndex});
  }
  return outputs;
}

bool paysNotes(const NoteEscrowRecord& record, bool feeNotes, const SwapPayment& payment) {
  size_t expected = 0;
  for (const NoteEscrowNote& entry : record.notes) {
    if (entry.fee != feeNotes) continue;
    ++expected;
    size_t paid = 0;
    for (const SwapPayment::Output& output : payment.outputs) {
      paid += std::memcmp(&output.key, &entry.note.key, sizeof(output.key)) == 0 &&
              output.amount == entry.note.terms.amount;
    }
    if (paid != 1) return false;
  }
  return expected != 0;
}

std::vector<NoteFundingOutput> noteOutputsOf(const NoteEscrowRecord& record, bool feeNotes, const SwapPayment& payment) {
  std::vector<NoteFundingOutput> matched;
  for (const NoteFundingOutput& output : fundingOutputsOf(payment)) {
    for (const NoteEscrowNote& entry : record.notes) {
      if (entry.fee == feeNotes && std::memcmp(&output.key, &entry.note.key, sizeof(output.key)) == 0) {
        matched.push_back(output);
        break;
      }
    }
  }
  return matched;
}

void forgetSignatures(NoteEscrowRecord& record) {
  for (NoteEscrowNote& entry : record.notes) {
    restartSigningSession(entry.note, entry);
    entry.ring = SwapNoteRingMembers();
    entry.ringAgreed = false;
    // A saved claim stays as it is. A saved refund is replaced, and its id is
    // kept in case it confirms after all.
    if (record.cooperativeRefundRequested && !entry.spendTxId.empty()) {
      rememberSupersededRefund(record, entry.spendTxId);
      entry.spendTxHex.clear();
      entry.spendTxId.clear();
    }
  }
  record.payoutAddress.clear();
  record.claimFeeFloors.clear();
}

void forgetRefundRound(NoteEscrowRecord& record) {
  for (NoteEscrowNote& entry : record.notes) {
    restartSigningSession(entry.note, entry.refundRound);
    entry.refundRound.ring = SwapNoteRingMembers();
    entry.refundRound.ringAgreed = false;
  }
  record.refundPayoutAddress.clear();
  record.refundFeeFloors.clear();
}

// Saves each note's signed transaction with the height from which it is sent:
// one now, the others within the spread.
void scheduleNoteSpends(NoteEscrowRecord& record, const std::vector<CryptoNote::Transaction>& txs, uint32_t height) {
  const size_t escrow = std::count_if(record.notes.begin(), record.notes.end(),
                                      [](const NoteEscrowNote& entry) { return !entry.fee; });
  const size_t first = Crypto::rand<uint32_t>() % escrow;
  for (size_t i = 0; i < txs.size(); ++i) {
    NoteEscrowNote& entry = record.notes[i];
    entry.spendTxHex = Common::toHex(CryptoNote::toBinaryArray(txs[i]));
    entry.spendTxId = Common::podToHex(CryptoNote::getObjectHash(txs[i]));
    entry.spendDueHeight = i == first ? height : height + Crypto::rand<uint32_t>() % (NOTE_CLAIM_SPREAD_BLOCKS + 1);
  }
}

bool spendsAny(const std::string& txHex, const NoteEscrowRecord& record) {
  std::vector<uint8_t> blob;
  CryptoNote::Transaction tx;
  if (!Common::fromHex(txHex, blob) || !CryptoNote::fromBinaryArray(tx, blob)) return false;
  for (const auto& input : tx.inputs) {
    if (input.type() != typeid(CryptoNote::TransactionInputSwapNoteRefund)) continue;
    const auto& image = boost::get<CryptoNote::TransactionInputSwapNoteRefund>(input).keyImage;
    for (const NoteEscrowNote& entry : record.notes) {
      if (entry.spent && std::memcmp(&image, &entry.note.keyImage, sizeof(image)) == 0) return true;
    }
  }
  return false;
}

bool claimWasStarted(const SwapParams& params) {
  return params.ctrClaimAttempted || !params.ctrClaimTxId.empty() || params.adaptorSecretRevealedToPeer;
}

bool ringsMatch(const NoteEscrowRecord& record, const MsgNoteRings& message, bool refundRound) {
  const std::string& payout = refundRound ? record.refundPayoutAddress : record.payoutAddress;
  if (payout != message.payoutAddress || message.globalIndices.size() != record.notes.size() ||
      message.ringKeys.size() != record.notes.size() || message.realIndices.size() != record.notes.size())
    return false;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    const NoteSigningRound& round = refundRound ? record.notes[i].refundRound : record.notes[i];
    if (!round.ringAgreed || round.ring.globalIndices != message.globalIndices[i] ||
        round.ring.realIndex != message.realIndices[i] || round.ring.keys.size() != message.ringKeys[i].size() ||
        std::memcmp(round.ring.keys.data(), message.ringKeys[i].data(),
                    round.ring.keys.size() * sizeof(Crypto::PublicKey)) != 0)
      return false;
  }
  return true;
}

bool sameTerms(const NoteEscrowRecord& record, const MsgNoteTerms& terms) {
  const size_t escrow = std::count_if(record.notes.begin(), record.notes.end(),
                                      [](const NoteEscrowNote& entry) { return !entry.fee; });
  if (terms.refundHeight != record.refundHeight || terms.noteKeys.size() != escrow) return false;
  for (size_t i = 0; i < escrow; ++i) {
    if (std::memcmp(&terms.noteKeys[i], &record.notes[i].note.key, sizeof(Crypto::PublicKey)) != 0) return false;
  }
  return true;
}

}  // namespace

SwapParams SwapDaemon::counterChainTerms(const SwapParams& params) const {
  SwapParams terms = params;
  AtomicAmount total;
  if (params.escrowFormat == EscrowFormat::NOTE_SPLIT && counterChainLockAmount(params.ctrAmount, total))
    terms.ctrAmount = total;
  return terms;
}

std::string SwapDaemon::upgradeRefusal(uint32_t refundHeight) {
  uint32_t height = 0;
  std::vector<uint32_t> upgrades;
  if (!m_rpc.getHeight(height) || !m_rpc.getUpgradeHeights(upgrades))
    return "the node's upgrade heights are unavailable";
  for (uint32_t upgrade : upgrades) {
    if (upgrade >= height && upgrade <= static_cast<uint64_t>(refundHeight) + MIN_CLAIM_RUNWAY_HEIGHT_TICKS)
      return "a network upgrade at height " + std::to_string(upgrade) + " comes before this swap could end";
  }
  return "";
}

std::string SwapDaemon::noteSwapAmountRefusal(const SwapParams& params) const {
  if (params.pair == SwapPair::XMR) return "Direct XFG-XMR swaps are not offered: they were dropped for now";
  if (!m_makerKeysSet) return "Note-split swaps need the daemon's key to encrypt their signing secrets";
  AtomicAmount total;
  if (!counterChainLockAmount(params.ctrAmount, total)) return "Counterparty amount is too large";
  const std::string refusal = swapAmountRefusal(
      params.xfgAmount, m_currency.minimumFee(CryptoNote::BLOCK_MAJOR_VERSION_11, MAX_SWAP_NOTES));
  return refusal.empty() ? noteClaimRefusal(params.xfgAmount) : refusal;
}

std::string SwapDaemon::noteClaimRefusal(uint64_t xfgAmount) const {
  std::vector<uint64_t> amounts;
  if (!planSwapNotes(xfgAmount, amounts)) return "A swap of " + std::to_string(xfgAmount) + " atomic units has no notes";
  const MinimumFee minimumFee = noteMinimumFee();
  for (uint64_t amount : amounts) {
    if (!noteCanPayItsClaim(amount, minimumFee))
      return "A swap of " + std::to_string(xfgAmount) + " atomic units holds a note of " + std::to_string(amount) +
             ", too small to pay the fee of its own claim";
  }
  return "";
}

uint64_t SwapDaemon::noteSwapFunderCost(uint64_t xfgAmount) const {
  return xfgAmount + swapProtocolFee(xfgAmount) + CryptoNote::parameters::MINIMUM_FEE_8KH + SWAP_NOTE_UNIT +
         2 * m_currency.minimumFee(CryptoNote::BLOCK_MAJOR_VERSION_11, 2 * MAX_SWAP_NOTES);
}

NoteSwapSession SwapDaemon::noteSession(SwapParams& params, bool refundRound) const {
  const CryptoNote::Currency* currency = &m_currency;
  return NoteSwapSession(
      params,
      [currency](const std::string& text, CryptoNote::AccountPublicAddress& address) {
        return currency->parseAccountAddressString(text, address);
      },
      refundRound ? NoteSwapSession::Round::CooperativeRefund : NoteSwapSession::Round::Claim);
}

MinimumFee SwapDaemon::noteMinimumFee() const {
  const CryptoNote::Currency* currency = &m_currency;
  return [currency](size_t outputs) { return currency->minimumFee(CryptoNote::BLOCK_MAJOR_VERSION_11, outputs); };
}

void SwapDaemon::sendNoteMessage(const SwapParams& params, PeerMessage& message) {
  message.swapId = params.swapId;
  if (params.peerEndpoint.empty()) return;
  if (signPeerMessage(message, params.ourSwapPubKey, params.ourSwapSecKey)) deliverPeerMessage(message);
}

bool SwapDaemon::findNotePayment(const SwapParams& params, bool feeNotes, SwapPayment& payment) {
  std::vector<SwapPayment> found;
  const Crypto::Hash& hash = feeNotes ? params.noteEscrow.feeFundingTxHash : params.escrowTxHash;
  const uint32_t from = fundingSearchStart(feeNotes ? params.noteEscrow.feeFundingIntentHeight
                                                    : params.noteEscrow.fundingIntentHeight);
  if (isZero(hash) || !m_rpc.findSwapPayments(Common::podToHex(hash), {}, from, found) || found.empty())
    return false;
  payment = found.front();
  return true;
}

// Both fundings, mined: the depth is that of the shallower one, and the block
// hash changes when either of them moves.
bool SwapDaemon::findNoteFundings(const SwapParams& params, SwapPayment& escrow, SwapPayment& fee) {
  if (!findNotePayment(params, false, escrow) || !findNotePayment(params, true, fee) || escrow.inPool || fee.inPool)
    return false;
  escrow.confirmations = std::min(escrow.confirmations, fee.confirmations);
  escrow.blockHash += fee.blockHash;
  return true;
}

std::string fundingLockTimeRefusal(const SwapPayment& payment) {
  if (!payment.hasUnlockTime) return "the node does not report the funding's unlock time";
  if (payment.unlockTime != 0) return "the funding is time-locked";
  return "";
}

bool drawNoteDecoys(const DecoyDraw& draw, const std::vector<Crypto::PublicKey>& excluded,
                    std::vector<RandomOutputEntry>& decoys) {
  const uint64_t asked = CryptoNote::parameters::MAX_TX_MIXIN_SIZE + 1;
  decoys.clear();
  for (int attempt = 0; attempt < 3 && decoys.size() < NOTE_RING_DECOYS; ++attempt) {
    std::vector<RandomOutputEntry> offered;
    if (!draw(asked, offered)) return false;
    std::sort(offered.begin(), offered.end(), [](const RandomOutputEntry& a, const RandomOutputEntry& b) {
      return a.globalIndex < b.globalIndex;
    });
    for (const RandomOutputEntry& candidate : offered) {
      bool usable = decoys.size() < NOTE_RING_DECOYS;
      for (const Crypto::PublicKey& key : excluded) {
        usable = usable && std::memcmp(&candidate.outKey, &key, sizeof(Crypto::PublicKey)) != 0;
      }
      for (const RandomOutputEntry& taken : decoys) {
        usable = usable && taken.globalIndex != candidate.globalIndex &&
                 std::memcmp(&candidate.outKey, &taken.outKey, sizeof(Crypto::PublicKey)) != 0;
      }
      if (usable) decoys.push_back(candidate);
    }
    if (offered.size() < asked) break;
  }
  std::sort(decoys.begin(), decoys.end(), [](const RandomOutputEntry& a, const RandomOutputEntry& b) {
    return a.globalIndex < b.globalIndex;
  });
  return true;
}

bool SwapDaemon::noteDecoys(const NoteEscrowRecord& record, uint64_t amount, std::vector<RandomOutputEntry>& decoys) {
  std::vector<Crypto::PublicKey> own;
  for (const NoteEscrowNote& entry : record.notes) own.push_back(entry.note.key);
  const DecoyDraw draw = [this, amount](uint64_t count, std::vector<RandomOutputEntry>& offered) {
    return m_rpc.getRandomOutputs(amount, count, offered);
  };
  return drawNoteDecoys(draw, own, decoys) && decoys.size() >= NOTE_RING_MINIMUM;
}

bool SwapDaemon::buildNoteRings(const NoteEscrowRecord& record, std::vector<SwapNoteRingMembers>& rings) {
  rings.clear();
  std::vector<std::vector<RandomOutputEntry>> decoys(record.notes.size());
  size_t available = NOTE_RING_DECOYS;
  for (size_t i = 0; i < record.notes.size(); ++i) {
    if (!noteDecoys(record, record.notes[i].note.terms.amount, decoys[i])) return false;
    available = std::min(available, decoys[i].size());
  }
  size_t size = 0;
  for (size_t target : CryptoNote::DynamicRingSizeCalculator::getTargetRingSizes()) {
    if (size == 0 && target <= available) size = target;
  }
  if (size < NOTE_RING_MINIMUM) return false;
  for (size_t n = 0; n < record.notes.size(); ++n) {
    const NoteEscrowNote& entry = record.notes[n];
    std::vector<RandomOutputEntry> members(decoys[n].begin(), decoys[n].begin() + size);
    members.push_back({entry.note.globalIndex, entry.note.key});
    std::sort(members.begin(), members.end(), [](const RandomOutputEntry& a, const RandomOutputEntry& b) {
      return a.globalIndex < b.globalIndex;
    });
    SwapNoteRingMembers ring;
    for (size_t i = 0; i < members.size(); ++i) {
      if (members[i].globalIndex == entry.note.globalIndex) ring.realIndex = i;
      ring.globalIndices.push_back(static_cast<uint32_t>(members[i].globalIndex));
      ring.keys.push_back(members[i].outKey);
    }
    rings.push_back(ring);
  }
  return true;
}

// Every member of every agreed ring, as the node will judge it when the spend is
// sent. Unusable can never be spent as signed.
SwapDaemon::RingState SwapDaemon::checkNoteRings(const NoteEscrowRecord& record, bool refundRound,
                                                 RingMember* locked) {
  bool differs = false;
  bool unspendable = false;
  bool checked = false;
  for (const NoteEscrowNote& entry : record.notes) {
    const NoteSigningRound& round = refundRound ? entry.refundRound : static_cast<const NoteSigningRound&>(entry);
    if (!round.ringAgreed) continue;
    checked = true;
    if (!ringMembersAreSound(round.ring, entry.note, NOTE_RING_MINIMUM)) return RingState::Unusable;
    std::vector<uint64_t> indexes(round.ring.globalIndices.begin(), round.ring.globalIndices.end());
    std::vector<RandomOutputEntry> found;
    if (!m_rpc.getOutputsAt(entry.note.terms.amount, indexes, found) || found.size() != indexes.size())
      return RingState::Unknown;
    for (size_t i = 0; i < indexes.size(); ++i) {
      if (!found[i].unlockKnown) return RingState::Unknown;
      const bool absent = isZeroBytes(&found[i].outKey, sizeof(Crypto::PublicKey));
      if (!absent && std::memcmp(&found[i].outKey, &round.ring.keys[i], sizeof(Crypto::PublicKey)) != 0)
        differs = true;
      else if ((absent || !found[i].unlocked) && !unspendable) {
        unspendable = true;
        if (locked) *locked = RingMember(entry.note.terms.amount, round.ring.globalIndices[i]);
      }
    }
  }
  if (!checked) return RingState::Unknown;
  if (differs) return RingState::Differs;
  return unspendable ? RingState::Locked : RingState::Sound;
}

// A node that is a block behind reports a member that has just matured as locked,
// or one it does not have yet as a zero key, so that answer ends a swap only once
// it has stood for some blocks.
bool SwapDaemon::ringFaultIsFinal(const std::string& swapId, RingState rings, const RingMember& locked) {
  if (rings == RingState::Unusable || rings == RingState::Differs) return true;
  if (rings == RingState::Sound) m_lockedRingMembers.erase(swapId);
  uint32_t height = 0;
  if (rings != RingState::Locked || !m_rpc.getHeight(height)) return false;
  LockedSince& since = m_lockedRingMembers[swapId];
  if (since.height == 0 || since.member != locked || height < since.height) {
    since.member = locked;
    since.height = height;
  }
  return height - since.height >= NOTE_LOCKED_RING_BLOCKS;
}

// Before the counterparty lock only: the funder asks for the notes back, the
// buyer locks nothing and signs what the funder proposes.
bool SwapDaemon::giveUpNoteSwap(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (params.role == SwapRole::BOB) {
    if (record.cooperativeRefundRequested || claimWasStarted(params)) return true;
    record.cooperativeRefundRequested = true;
  } else {
    if (record.abandoned || record.ctrLockIntended || !params.ctrLockTxId.empty()) return true;
    record.abandoned = true;
  }
  m_logger(ERROR) << "Swap " << params.swapId
                  << ": a ring member of the other side's proposal cannot be spent; the swap is given up";
  return m_db.saveSwap(sm);
}

bool SwapDaemon::waitingForFeeFunding(const SwapParams& params) {
  if (claimWasStarted(params) || !fundingAttempted(params, true)) return false;
  // A search that fails says nothing about where the funding is.
  std::vector<SwapPayment> found;
  if (!m_rpc.findSwapPayments(Common::podToHex(params.noteEscrow.feeFundingTxHash), {},
                              fundingSearchStart(params.noteEscrow.feeFundingIntentHeight), found) ||
      (!found.empty() && !found.front().inPool))
    return false;
  bool escrowRefunded = false;
  for (const NoteEscrowNote& entry : params.noteEscrow.notes) {
    if (entry.fee) continue;
    if (m_rpc.keyImageSpentState(entry.note.keyImage) != SpentState::Spent) return false;
    escrowRefunded = true;
  }
  return escrowRefunded;
}

bool SwapDaemon::noteRefundRingMoved(const NoteEscrowRecord& record) {
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.refundRound.ringAgreed) continue;
    const SwapNoteRingMembers& ring = entry.refundRound.ring;
    std::vector<uint64_t> indexes(ring.globalIndices.begin(), ring.globalIndices.end());
    std::vector<RandomOutputEntry> found;
    if (!m_rpc.getOutputsAt(entry.note.terms.amount, indexes, found) || found.size() != indexes.size()) continue;
    for (size_t i = 0; i < indexes.size(); ++i) {
      if (std::memcmp(&found[i].outKey, &ring.keys[i], sizeof(Crypto::PublicKey)) != 0) return true;
    }
  }
  return false;
}

void SwapDaemon::followNoteRefund(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  uint32_t confirmations = 0;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.spendTxId.empty() && m_rpc.getTransactionConfirmations(entry.spendTxId, confirmations) &&
        confirmations > 0)
      return;
  }
  if (!params.escrowRefundTxHex.empty() &&
      m_rpc.getTransactionConfirmations(params.escrowRefundTxId, confirmations) && confirmations > 0)
    return;
  const std::string before = record.fundingBlockHash;
  SwapPayment payment;
  if (!trackNoteFunding(sm, payment)) return;
  if (record.fundingBlockHash == before && !noteRefundRingMoved(record)) return;
  m_logger(WARNING) << "Swap " << params.swapId << ": the notes moved; the refund is signed again";
  for (NoteEscrowNote& entry : record.notes) {
    rememberSupersededRefund(record, entry.spendTxId);
    entry.spendTxHex.clear();
    entry.spendTxId.clear();
  }
  forgetRefundRound(record);
  supersedeSavedRefund(params);
  params.escrowRefundBroadcast = false;
  m_db.saveSwap(sm);
}

void SwapDaemon::supersedeSavedRefund(SwapParams& params) {
  rememberSupersededRefund(params.noteEscrow, params.escrowRefundTxId);
  params.escrowRefundTxHex.clear();
  params.escrowRefundTxId.clear();
}

// Every note is spent and each of the funder's refunds that reached the chain,
// with at least one among them, is deep enough.
bool SwapDaemon::noteRefundSettled(const SwapParams& params) {
  const NoteEscrowRecord& record = params.noteEscrow;
  std::vector<std::string> refunds = record.supersededRefundTxIds;
  if (!params.escrowRefundTxId.empty()) refunds.push_back(params.escrowRefundTxId);
  for (const NoteEscrowNote& entry : record.notes) {
    if (record.cooperativeRefundRequested && !entry.spendTxId.empty()) refunds.push_back(entry.spendTxId);
  }
  bool deep = false;
  for (const std::string& txId : refunds) {
    uint32_t confirmations = 0;
    if (!m_rpc.getTransactionConfirmations(txId, confirmations) || confirmations == 0) continue;
    if (confirmations < NOTE_FUNDING_CONFIRMATIONS) return false;
    deep = true;
  }
  bool known = false;
  return deep && allNotesSpent(params, known);
}

bool SwapDaemon::allNotesSpent(const SwapParams& params, bool& known) {
  const NoteEscrowRecord& record = params.noteEscrow;
  known = true;
  bool all = anyNoteFunded(record);
  for (const NoteEscrowNote& entry : record.notes) {
    if (!noteIsFunded(entry) && !fundingAttempted(params, entry.fee)) continue;
    const SpentState state =
        entry.note.imagesKnown ? m_rpc.keyImageSpentState(entry.note.keyImage) : SpentState::Unspent;
    known = known && state != SpentState::Unknown;
    all = all && state == SpentState::Spent;
  }
  return all;
}

bool SwapDaemon::anyNoteSpent(const NoteEscrowRecord& record, bool& known) {
  known = true;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.note.imagesKnown) continue;
    const SpentState state = m_rpc.keyImageSpentState(entry.note.keyImage);
    if (state == SpentState::Spent) return true;
    known = known && state == SpentState::Unspent;
  }
  return false;
}

bool SwapDaemon::trackNoteFunding(SwapStateMachine& sm, SwapPayment& payment) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  SwapPayment fee;
  if (record.notes.empty() || !findNoteFundings(params, payment, fee)) return false;
  if (params.role == SwapRole::ALICE) {
    for (const SwapPayment* funding : {&payment, &fee}) {
      const std::string locked = fundingLockTimeRefusal(*funding);
      if (!locked.empty()) {
        m_logger(ERROR) << "Swap " << params.swapId << ": " << locked;
        return false;
      }
    }
  }
  if (record.fundingBlockHash == payment.blockHash) return true;
  if (fundingRecorded(record) && record.ctrLockIntended) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the funding moved to another block after the counterparty lock";
    return true;
  }
  NoteSwapSession session = noteSession(params, false);
  if (!session.recordFunding(params.escrowTxHash, noteOutputsOf(record, false, payment), false) ||
      !session.recordFunding(record.feeFundingTxHash, noteOutputsOf(record, true, fee), true)) {
    m_logger(ERROR) << "Swap " << params.swapId << ": a funding transaction does not pay the agreed notes";
    return false;
  }
  if (fundingRecorded(record)) {
    forgetSignatures(record);
    if (sm.currentState() == SwapState::ADAPTOR_PRESIGS_READY) sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  }
  record.fundingBlockHash = payment.blockHash;
  if (sm.currentState() == SwapState::ADAPTOR_KEYS_EXCHANGED) sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  return m_db.saveSwap(sm);
}

// The funder's refund also covers a swap of which only one funding was sent.
void SwapDaemon::recordPartialFunding(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  bool recorded = false;
  for (const bool feeNotes : {true, false}) {
    SwapPayment payment;
    if (!findNotePayment(params, feeNotes, payment) || payment.inPool) continue;
    NoteSwapSession session = noteSession(params, false);
    recorded = session.recordFunding(feeNotes ? params.noteEscrow.feeFundingTxHash : params.escrowTxHash,
                                     noteOutputsOf(params.noteEscrow, feeNotes, payment), feeNotes) ||
               recorded;
  }
  if (recorded) m_db.saveSwap(sm);
}

bool SwapDaemon::fundNoteSwap(SwapStateMachine& sm) {
  return fundNotes(sm, true) && fundNotes(sm, false);
}

bool SwapDaemon::findRequestedFunding(const NoteEscrowRecord& record, bool feeNotes,
                                      std::optional<Crypto::Hash>& funding, std::optional<Crypto::Hash>* paying) {
  std::vector<std::string> keys;
  for (const NoteEscrowNote& entry : record.notes) {
    if (entry.fee == feeNotes) keys.push_back(Common::podToHex(entry.note.key));
  }
  std::vector<SwapPayment> found;
  if (!m_rpc.findSwapPayments(
          "", keys, fundingSearchStart(feeNotes ? record.feeFundingIntentHeight : record.fundingIntentHeight), found))
    return false;
  funding.reset();
  for (const SwapPayment& payment : found) {
    if (!funding && paysNotes(record, feeNotes, payment)) funding = payment.txHash;
    if (paying && !*paying) *paying = payment.txHash;
  }
  return true;
}

bool SwapDaemon::requestedFundingWasNeverSent(const SwapParams& params, bool feeNotes) {
  const NoteEscrowRecord& record = params.noteEscrow;
  const uint32_t intent = feeNotes ? record.feeFundingIntentHeight : record.fundingIntentHeight;
  std::optional<Crypto::Hash> funding;
  std::optional<Crypto::Hash> paying;
  if (!m_rpc.nodeHasCaughtUpPast(intent) || !findRequestedFunding(record, feeNotes, funding, &paying)) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the node cannot show that no funding was sent; not clearing. "
                    << "Try again once it is reachable, connected to peers and synchronized. A peer that claims a "
                    << "greater height keeps it refused";
    return false;
  }
  if (funding) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the funding was sent in " << Common::podToHex(*funding)
                    << "; not clearing. The daemon records it by itself";
    return false;
  }
  if (paying) {
    m_logger(ERROR) << "Swap " << params.swapId << ": transaction " << Common::podToHex(*paying)
                    << " pays some of the notes; not clearing";
    return false;
  }
  if (!m_rpc.nodeHasCaughtUpPast(intent + CLEAR_FUNDING_MIN_DEPTH)) {
    m_logger(ERROR) << "Swap " << params.swapId << ": a funding sent at block " << intent << " can still be mined; not "
                    << "clearing before block " << intent + CLEAR_FUNDING_MIN_DEPTH + 1;
    return false;
  }
  std::vector<std::string> keys;
  for (const NoteEscrowNote& entry : record.notes) {
    if (entry.fee == feeNotes) keys.push_back(Common::podToHex(entry.note.key));
  }
  std::vector<std::string> held;
  if (!m_rpc.walletSendsPaying(keys, held)) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the wallet did not say whether it holds a funding; not clearing. "
                    << "Try again once it answers";
    return false;
  }
  if (!held.empty()) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the wallet holds transaction " << held.front()
                    << " paying the notes, sent, waiting or failed; not clearing";
    return false;
  }
  return true;
}

bool SwapDaemon::fundNotes(SwapStateMachine& sm, bool feeNotes) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  const std::string swapId = params.swapId;
  Crypto::Hash& txHash = feeNotes ? record.feeFundingTxHash : params.escrowTxHash;
  uint32_t& intent = feeNotes ? record.feeFundingIntentHeight : record.fundingIntentHeight;
  if (!isZero(txHash)) return true;
  NoteSwapSession session = noteSession(params, false);
  const std::vector<std::pair<std::string, uint64_t>> destinations = session.fundingDestinations(feeNotes);

  if (record.cooperativeRefundRequested && intent == 0) return true;

  if (intent != 0) {
    std::optional<Crypto::Hash> funding;
    if (!findRequestedFunding(record, feeNotes, funding)) return false;
    if (!funding) {
      m_logger(ERROR) << "Swap " << swapId << ": the wallet was asked to fund it and no funding is on the chain or in "
                      << "the pool. Check the wallet's history; if nothing was sent, run clear-payment-intent";
      return false;
    }
    txHash = *funding;
    return m_db.saveSwap(sm);
  }

  const std::string timing = noteTimingRefusal(params, NOTE_FUNDING_LEAD_BLOCKS);
  if (!timing.empty()) {
    m_logger(ERROR) << "Swap " << swapId << ": not funding: " << timing;
    return false;
  }
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) return false;
  for (const NoteEscrowNote& entry : record.notes) {
    std::vector<RandomOutputEntry> decoys;
    if (!noteDecoys(record, entry.note.terms.amount, decoys)) {
      m_logger(ERROR) << "Swap " << swapId << ": the chain has too few outputs of " << entry.note.terms.amount
                      << " for a full ring; not funding";
      return false;
    }
  }
  intent = height > 1 ? height - 1 : 1;
  if (record.abandoned || !saveIntent(sm)) return false;
  TransferResult sent;
  Crypto::Hash fundingHash;
  // The fee funding goes first and has to leave the escrow funding its inputs.
  uint64_t reserve = 0;
  if (feeNotes && isZero(params.escrowTxHash)) {
    std::vector<uint64_t> escrowNotes;
    for (const auto& escrow : session.fundingDestinations(false)) escrowNotes.push_back(escrow.second);
    reserve = CryptoNote::swapFundingTarget(m_currency, escrowNotes);
  }
  const PaymentResult result =
      m_rpc.fundSwapNotes(destinations, CryptoNote::parameters::MIN_TX_MIXIN_SIZE, sent, reserve);
  if (result == PaymentResult::NOTHING_SENT) {
    saveSwapMerged(sm, [feeNotes](SwapStateMachine& latest) {
      NoteEscrowRecord& saved = latest.params().noteEscrow;
      (feeNotes ? saved.feeFundingIntentHeight : saved.fundingIntentHeight) = 0;
    });
    reportFundingStall(sm.params());
    return false;
  }
  m_fundingStalls.erase(swapId);
  if (result != PaymentResult::SENT || !Common::podFromHex(sent.txHash, fundingHash)) {
    m_logger(ERROR) << "Swap " << swapId << ": the wallet did not confirm the funding; it will be looked for";
    return false;
  }
  return saveSwapMerged(sm, [fundingHash, feeNotes](SwapStateMachine& latest) {
    (feeNotes ? latest.params().noteEscrow.feeFundingTxHash : latest.params().escrowTxHash) = fundingHash;
  });
}

bool SwapDaemon::setUpNoteSwap(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  NoteSwapSession session = noteSession(params, false);
  const bool funder = params.role == SwapRole::BOB;
  if (isZero(params.peerSwapPubKey)) return true;

  bool peerHasImages = !record.notes.empty() && record.notes[0].peerImagesAccepted;
  if (!peerHasImages) sendKeyExchange(params);
  if (funder) {
    if (isZero(params.adaptorPoint)) {
      if (!adaptor_generate_adaptor(params, params.escrowPubKey)) return false;
      if (!m_db.saveSwap(sm)) return false;
    }
    if (!peerHasImages) sendAdaptorExchange(params);
    if (record.notes.empty()) {
      MsgNoteTerms unused;
      if (!session.planAsFunder(params.xfgTimeoutHeight, unused)) return false;
      if (!m_db.saveSwap(sm)) return false;
    }
    PeerMessage terms;
    terms.type = PeerMessageType::NOTE_TERMS;
    terms.noteTerms.refundScheme = record.refundScheme;
    terms.noteTerms.refundKey = record.refundKey;
    terms.noteTerms.refundHeight = record.refundHeight;
    for (const NoteEscrowNote& entry : record.notes) {
      if (entry.fee) continue;
      terms.noteTerms.amounts.push_back(entry.note.terms.amount);
      terms.noteTerms.noteKeys.push_back(entry.note.key);
    }
    if (isZero(params.escrowTxHash)) sendNoteMessage(params, terms);
  }
  if (record.notes.empty() || isZero(params.adaptorPoint)) return true;

  PeerMessage images;
  images.type = PeerMessageType::NOTE_KEY_IMAGES;
  if (!session.makeKeyImages(images.noteKeyImages) || !m_db.saveSwap(sm)) return false;
  sendNoteMessage(params, images);

  if (funder) {
    if (!session.allImagesKnown()) return true;
    if (isZero(params.escrowTxHash) && !fundNoteSwap(sm)) return false;
    announceNoteFunding(sm.params());
  }
  SwapPayment payment;
  trackNoteFunding(sm, payment);
  return true;
}

void SwapDaemon::announceNoteFunding(const SwapParams& params) {
  PeerMessage funded;
  funded.type = PeerMessageType::ESCROW_FUNDED;
  funded.escrowFunded.escrowTxHash = params.escrowTxHash;
  funded.escrowFunded.feeTxHash = params.noteEscrow.feeFundingTxHash;
  sendNoteMessage(params, funded);
}

bool SwapDaemon::advanceNoteRound(SwapStateMachine& sm, bool refundRound) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  NoteSwapSession session = noteSession(params, refundRound);
  const bool proposer = (params.role == SwapRole::ALICE) != refundRound;
  const bool signsFirst = params.role == SwapRole::ALICE;
  const uint8_t wireRound = refundRound ? 1 : 0;
  const auto roundOf = [refundRound](const NoteEscrowNote& entry) -> const NoteSigningRound& {
    return refundRound ? entry.refundRound : static_cast<const NoteSigningRound&>(entry);
  };

  if (!session.allImagesKnown()) return true;
  const std::string& payout = refundRound ? record.refundPayoutAddress : record.payoutAddress;
  if (proposer) {
    PeerMessage proposal;
    proposal.type = PeerMessageType::NOTE_RINGS;
    proposal.noteRound = wireRound;
    if (!session.ringsAgreed()) {
      std::vector<SwapNoteRingMembers> rings;
      std::string address;
      if (!m_rpc.getWalletAddress(address) || !buildNoteRings(record, rings) ||
          !session.proposeRings(rings, address, NOTE_RING_MINIMUM, proposal.noteRings)) {
        m_logger(WARNING) << "Swap " << params.swapId << ": the rings cannot be built yet";
        return false;
      }
      if (!refundRound && !m_rpc.getHeight(record.claimRingHeight)) return false;
      if (!m_db.saveSwap(sm)) return false;
    }
    proposal.noteRings = MsgNoteRings();
    for (const NoteEscrowNote& entry : record.notes) {
      proposal.noteRings.globalIndices.push_back(roundOf(entry).ring.globalIndices);
      proposal.noteRings.ringKeys.push_back(roundOf(entry).ring.keys);
      proposal.noteRings.realIndices.push_back(static_cast<uint32_t>(roundOf(entry).ring.realIndex));
    }
    proposal.noteRings.payoutAddress = payout;
    sendNoteMessage(params, proposal);
  }
  if (!session.ringsAgreed()) return true;

  PeerMessage commit;
  commit.type = PeerMessageType::NOTE_NONCE_COMMIT;
  commit.noteRound = wireRound;
  if (!session.makeNonceCommit(commit.noteNonceCommit) || !m_db.saveSwap(sm)) return false;
  sendNoteMessage(params, commit);

  for (const NoteEscrowNote& entry : record.notes) {
    if (!roundOf(entry).signer.peerCommitmentKnown) return true;
  }
  PeerMessage reveal;
  reveal.type = PeerMessageType::NOTE_NONCE_REVEAL;
  reveal.noteRound = wireRound;
  if (!session.makeNonceReveal(reveal.noteNonceReveal) || !m_db.saveSwap(sm)) return false;
  sendNoteMessage(params, reveal);
  if (!session.allNoncesAccepted()) return true;

  if (!session.signedOurPresig()) {
    if (!signsFirst && !session.allPeerPresigsAccepted()) return true;
    RingMember locked;
    const RingState rings = checkNoteRings(record, refundRound, &locked);
    if (!refundRound && ringFaultIsFinal(params.swapId, rings, locked)) return giveUpNoteSwap(sm);
    if (rings != RingState::Sound) return true;
    MsgNotePresig unused;
    if (!session.makePresig(noteMinimumFee(), unused)) return false;
    if (!m_db.saveSwap(sm)) return false;
  }
  PeerMessage presig;
  presig.type = PeerMessageType::NOTE_PRESIG;
  presig.noteRound = wireRound;
  for (const NoteEscrowNote& entry : record.notes) {
    if (isZero(roundOf(entry).ourResponse)) return true;
    presig.notePresig.responses.push_back(roundOf(entry).ourResponse);
  }
  if (!refundRound || signsFirst) sendNoteMessage(params, presig);
  return true;
}

std::string SwapDaemon::noteTimingRefusal(const SwapParams& params, uint32_t leadBlocks) {
  const NoteEscrowRecord& record = params.noteEscrow;
  if (record.abandoned) return "this swap was given up";
  if (!m_rpc.reportsUnlockState()) return "the node does not report whether outputs are locked";
  if (record.cooperativeRefundRequested || !params.escrowRefundTxHex.empty() || !record.supersededRefundTxIds.empty())
    return "this swap is being refunded";
  const std::string upgrade = upgradeRefusal(record.refundHeight);
  if (!upgrade.empty()) return upgrade;
  uint32_t height = 0;
  uint64_t ctrNow = 0;
  IChainClient* client = m_chainRegistry.getClient(params.pair);
  if (!client || !m_rpc.getHeight(height) || !client->getDeadlineClockNow(ctrNow))
    return "the XFG height or the counterparty clock is unknown";
  if (record.refundHeight <= height) return "the refund height has passed";
  return noteTimelockRefusal(params.pair, params.requiredConfirmations, height, record.refundHeight, ctrNow,
                             params.ctrDeadline, leadBlocks);
}

std::string SwapDaemon::noteFundedRefusal(const SwapParams& params, const SwapPayment& payment) {
  const NoteEscrowRecord& record = params.noteEscrow;
  const std::string locked = fundingLockTimeRefusal(payment);
  if (!locked.empty()) return locked;
  SwapParams copy = params;
  NoteSwapSession session = noteSession(copy, false);
  if (!session.allPeerPresigsAccepted() || !session.signedOurPresig()) return "the presignatures are not complete";
  switch (checkNoteRings(record, false)) {
    case RingState::Sound: break;
    case RingState::Unknown: return "the ring members cannot be checked";
    case RingState::Differs: return "a ring member is no longer on the chain";
    case RingState::Locked:
    case RingState::Unusable: return "a ring member cannot be spent";
  }
  bool known = false;
  if (anyNoteSpent(record, known) || !known) return "a note is spent or its state is unknown";
  return "";
}

std::string SwapDaemon::noteLockRefusal(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  const std::string timing = noteTimingRefusal(params, 0);
  if (!timing.empty()) return timing;
  SwapPayment payment;
  if (findNotePayment(params, false, payment)) {
    const std::string locked = fundingLockTimeRefusal(payment);
    if (!locked.empty()) return locked;
  }
  if (!trackNoteFunding(sm, payment) || sm.currentState() != SwapState::ADAPTOR_PRESIGS_READY)
    return "the funding is not in a block";
  if (payment.confirmations < NOTE_FUNDING_CONFIRMATIONS) return "the funding is not confirmed deeply enough";
  const std::string funded = noteFundedRefusal(params, payment);
  if (!funded.empty()) return funded;
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) return "the chain heights are unknown";
  if (params.noteEscrow.claimRingHeight == 0 || height < params.noteEscrow.claimRingHeight + NOTE_CLAIM_RING_AGE)
    return "the claim rings were drawn too recently";
  return "";
}

// A lock that may have been sent is recorded as soon as the chain shows it,
// whether or not the seller has spent it since. Nothing is sent again.
bool SwapDaemon::adoptSentLock(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  IChainClient* client = m_chainRegistry.getClient(params.pair);
  ChainClientResult lock;
  if (client && client->findLock(counterChainTerms(params), lock) == IChainClient::LockSearch::FOUND)
    return saveCounterpartyLock(sm, lock);
  const std::string message =
      "Swap " + params.swapId + ": a counterparty lock was asked for and is not found yet" +
      (lock.error.empty() ? std::string() : " (" + lock.error + ")") +
      ". The daemon keeps looking by itself and records it once that chain shows it; nothing is sent again meanwhile." +
      " To record it by hand: record-lock " + params.swapId + " " +
      (lock.txId.empty() ? std::string("<txid of your wallet's payment to the lock>") : lock.txId) +
      " ; only if nothing was sent: clear-payment-intent " + params.swapId + " ; settle this before XFG height " +
      std::to_string(params.xfgTimeoutHeight) + ", when the seller can take the XFG back";
  if (sayNow("lock " + params.swapId, message)) m_logger(ERROR) << message;
  return false;
}

bool SwapDaemon::lockNoteCounterChain(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  // adoptSentLock has already had its turn with it on this check.
  if (record.ctrLockIntended) return false;
  const std::string refusal = noteLockRefusal(sm);
  if (!refusal.empty()) {
    RingMember locked;
    const RingState rings = checkNoteRings(record, false, &locked);
    if (ringFaultIsFinal(params.swapId, rings, locked)) return giveUpNoteSwap(sm);
    m_logger(INFO) << "Swap " << params.swapId << " is not locking yet: " << refusal;
    return false;
  }
  return handlePreSigsReady(sm);
}

bool SwapDaemon::resendNoteClaim(SwapStateMachine& sm, IChainClient* client) {
  SwapParams& params = sm.params();
  // Whether the earlier claim arrived is unknown, so t counts as public and only
  // the counterparty lock's own deadline stops sending it again.
  const SwapParams terms = claimTerms(sm, params.ctrClaimAttempted);
  if (client->hasConfirmedClaim(terms))
    return sm.transition(SwapState::ADAPTOR_SECRET_REVEALED) && m_db.saveSwap(sm);
  const std::string late = client->claimDeadlineError(terms);
  if (!late.empty()) {
    m_logger(ERROR) << "Swap " << params.swapId << ": not claiming again: " << late;
    return false;
  }
  if (!(terms.claimSecretIsPublic ? maySendPublicClaim(sm) : saveIntent(sm))) return false;
  const ChainClientResult result = client->claim(terms);
  keepClaimSlot(sm, result);
  if (!result.success || result.txId.empty()) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the claim is still unconfirmed: " << result.error;
    return false;
  }
  SentClaim sent = sentFrom(sm);
  sent.txId = result.txId;
  return saveSentClaim(sm, sent);
}

// The fee transaction goes out at its own height, and counts once it is deep.
// Past the refund height the funder may have taken the fee notes back instead.
bool SwapDaemon::sendNoteFee(const SwapParams& params, uint32_t height) {
  const NoteEscrowRecord& record = params.noteEscrow;
  for (const NoteEscrowNote& entry : record.notes) {
    if (!entry.fee) continue;
    uint32_t confirmations = 0;
    if (m_rpc.getTransactionConfirmations(entry.spendTxId, confirmations) && confirmations > 0)
      return confirmations >= NOTE_FUNDING_CONFIRMATIONS;
    if (height >= record.refundHeight + NOTE_FUNDING_CONFIRMATIONS &&
        m_rpc.keyImageSpentState(entry.note.keyImage) == SpentState::Spent)
      return true;
    if (m_claimAllAtOnce || height >= entry.spendDueHeight) m_rpc.sendRawTransaction(entry.spendTxHex);
    return false;
  }
  return false;
}

// Completes the claim round with the adaptor secret and saves what is this side's
// to send: the claimer its claims and the fee transaction, the funder the latter.
bool SwapDaemon::completeNoteSpends(SwapStateMachine& sm, uint32_t height) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  std::vector<CryptoNote::Transaction> txs;
  NoteSwapSession session = noteSession(params, false);
  uint32_t feeHeight = 0;
  if (!session.claimTransactions(&params.adaptorSecret, txs) || !session.feeSendHeight(height, feeHeight)) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the claims and the fee transaction cannot be completed";
    return false;
  }
  if (params.role == SwapRole::ALICE) scheduleNoteSpends(record, txs, height);
  for (size_t i = 0; i < record.notes.size(); ++i) {
    NoteEscrowNote& entry = record.notes[i];
    if (!entry.fee) continue;
    entry.spendTxHex = Common::toHex(CryptoNote::toBinaryArray(txs[i]));
    entry.spendTxId = Common::podToHex(CryptoNote::getObjectHash(txs[i]));
    entry.spendDueHeight = feeHeight;
  }
  return m_db.saveSwap(sm);
}

bool SwapDaemon::sendNoteSpends(SwapStateMachine& sm, SwapState settled) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) return false;
  const bool allAtOnce = m_claimAllAtOnce || record.refundHeight <= height ||
                         record.refundHeight - height < NOTE_LOCK_MARGIN_BLOCKS + NOTE_CLAIM_SPREAD_BLOCKS;
  const bool claiming = settled == SwapState::ADAPTOR_XFG_SPENT;
  bool confirmed = !claiming || sendNoteFee(params, height);
  for (const NoteEscrowNote& entry : record.notes) {
    if (claiming && entry.fee) continue;
    uint32_t confirmations = 0;
    const bool mined = m_rpc.getTransactionConfirmations(entry.spendTxId, confirmations) && confirmations > 0;
    if (mined && confirmations >= NOTE_FUNDING_CONFIRMATIONS) continue;
    confirmed = false;
    if (!mined && (allAtOnce || height >= entry.spendDueHeight)) m_rpc.sendRawTransaction(entry.spendTxHex);
  }
  if (!confirmed) return true;
  if (settled == SwapState::ADAPTOR_REFUNDED) record.cooperativeRefundSettled = record.cooperativeRefundRequested;
  if (!sm.transition(settled, height)) return false;
  return m_db.saveSwap(sm);
}

bool SwapDaemon::claimNotes(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (record.notes.empty()) return false;
  uint32_t height = 0;
  if (record.notes.front().spendTxHex.empty() && (!m_rpc.getHeight(height) || !completeNoteSpends(sm, height)))
    return false;
  return sendNoteSpends(sm, SwapState::ADAPTOR_XFG_SPENT);
}

// The funder's side after its counterparty claim: it sends the fee transaction
// too, and stays open until that is confirmed and the notes are claimed.
bool SwapDaemon::settleFunderFee(SwapStateMachine& sm, uint32_t height) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  const auto fee = std::find_if(record.notes.begin(), record.notes.end(),
                                [](const NoteEscrowNote& entry) { return entry.fee; });
  if (fee == record.notes.end() || (fee->spendTxHex.empty() && !completeNoteSpends(sm, height))) return false;
  const bool paid = sendNoteFee(params, height);
  bool known = false;
  if (paid && allNotesSpent(params, known) && sm.transition(SwapState::ADAPTOR_XFG_SPENT, height))
    return m_db.saveSwap(sm);
  return true;
}

bool SwapDaemon::settleNoteSpend(SwapStateMachine& sm, const std::string& txId, const std::string& txHex,
                                 SwapState settled) {
  uint32_t confirmations = 0;
  if (m_rpc.getTransactionConfirmations(txId, confirmations) && confirmations >= NOTE_FUNDING_CONFIRMATIONS) {
    uint32_t height = 0;
    if (!m_rpc.getHeight(height)) return false;
    if (settled == SwapState::ADAPTOR_REFUNDED) sm.params().noteEscrow.cooperativeRefundSettled =
        sm.params().noteEscrow.cooperativeRefundRequested;
    if (!sm.transition(settled, height)) return false;
    return m_db.saveSwap(sm);
  }
  if (confirmations == 0) m_rpc.sendRawTransaction(txHex);
  return true;
}

bool SwapDaemon::noteClaimBackedByTheChain(const SwapParams& params) {
  if (params.escrowFormat != EscrowFormat::NOTE_SPLIT) return true;
  SwapPayment payment;
  SwapPayment fee;
  if (findNoteFundings(params, payment, fee) &&
      payment.blockHash == params.noteEscrow.fundingBlockHash &&
      checkNoteRings(params.noteEscrow, false) == RingState::Sound)
    return true;
  m_logger(ERROR) << "Swap " << params.swapId << ": the funding or a claim ring is not on the chain as it was "
                  << "signed; not claiming the counterparty lock. Both sides refund at their timeouts";
  return false;
}

bool SwapDaemon::counterLockWentBack(const SwapParams& params) {
  IChainClient* client = m_chainRegistry.getClient(params.pair);
  if (!client) return false;
  const SwapParams terms = counterChainTerms(params);
  return !client->hasConfirmedClaim(terms) && !hasConfirmedCounterpartyClaim(params, client) &&
         client->lockRefunded(terms) == LockRefund::REFUNDED;
}

bool SwapDaemon::noteRefundOpenAfterClaim(const SwapParams& params, uint32_t height) {
  uint32_t confirmations = 0;
  if (!params.escrowRefundTxHex.empty() &&
      m_rpc.getTransactionConfirmations(params.escrowRefundTxId, confirmations) && confirmations > 0)
    return true;
  bool known = false;
  if (height < params.noteEscrow.refundHeight || allNotesSpent(params, known) || !known) return false;
  return counterLockWentBack(params);
}

bool SwapDaemon::refundNoteEscrow(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (params.role == SwapRole::ALICE) {
    if (!params.ctrLockTxId.empty()) {
      uint32_t height = 0;
      return m_rpc.getHeight(height) && refundFundedLeg(sm, height);
    }
    if (record.ctrLockIntended) return false;
    record.abandoned = true;
    return m_db.saveSwap(sm);
  }
  // A sale for which no funding was ever asked of the wallet ends here, with
  // nothing to take back.
  if (!fundingAttempted(params, false) && !fundingAttempted(params, true)) {
    record.abandoned = true;
    if (!sm.transition(SwapState::FAILED) || !m_db.saveSwap(sm)) return false;
    m_fundingStalls.erase(params.swapId);
    {
      std::lock_guard<std::mutex> lock(m_readinessMutex);
      m_offerFunding.clear();
    }
    m_logger(INFO) << "Swap " << params.swapId << ": given up; nothing had been sent for it";
    return true;
  }
  if (claimWasStarted(params)) {
    uint32_t tip = 0;
    if (!m_rpc.getHeight(tip) || !noteRefundOpenAfterClaim(params, tip)) {
      m_logger(ERROR) << "Swap " << params.swapId << ": the counterparty leg was claimed; the notes are the claimer's "
                      << "unless that lock is shown to have gone back to the buyer";
      return false;
    }
  }
  if (record.notes.empty()) return false;
  SwapPayment funding;
  if (!fundingRecorded(record)) trackNoteFunding(sm, funding);
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) return false;
  if (!fundingRecorded(record) && height >= record.refundHeight) recordPartialFunding(sm);
  if (height < record.refundHeight || !anyNoteFunded(record)) {
    record.cooperativeRefundRequested = true;
    return m_db.saveSwap(sm);
  }
  // A funding that a reorganisation took off the chain cannot be refunded, and one
  // that moved has new output indexes.
  bool gone[2] = {false, false};
  for (const bool feeNotes : {false, true}) {
    if (!fundingAttempted(params, feeNotes)) continue;
    SwapPayment payment;
    gone[feeNotes] = !findNotePayment(params, feeNotes, payment) || payment.inPool;
    if (!gone[feeNotes])
      noteSession(params, false).recordFunding(feeNotes ? record.feeFundingTxHash : params.escrowTxHash,
                                               noteOutputsOf(record, feeNotes, payment), feeNotes);
  }
  NoteEscrowRecord unrefundable = record;
  for (NoteEscrowNote& entry : unrefundable.notes) entry.spent = gone[entry.fee];
  bool anyLeft = false;
  bool pending = false;
  for (NoteEscrowNote& entry : record.notes) {
    if (!noteIsFunded(entry) || gone[entry.fee]) {
      pending = pending || fundingAttempted(params, entry.fee);
      continue;
    }
    const SpentState spent = m_rpc.keyImageSpentState(entry.note.keyImage);
    if (spent == SpentState::Unknown) return false;
    entry.spent = spent == SpentState::Spent;
    anyLeft = anyLeft || !entry.spent;
  }
  uint32_t confirmations = 0;
  if (!params.escrowRefundTxHex.empty() &&
      (m_rpc.getTransactionConfirmations(params.escrowRefundTxId, confirmations) && confirmations > 0
           ? anyLeft
           : spendsAny(params.escrowRefundTxHex, record) || spendsAny(params.escrowRefundTxHex, unrefundable))) {
    supersedeSavedRefund(params);
  }
  if (params.escrowRefundTxHex.empty()) {
    if (!anyLeft) return true;
    std::string address;
    CryptoNote::AccountPublicAddress payout;
    CryptoNote::Transaction refund;
    SwapParams refundable = params;
    for (NoteEscrowNote& entry : refundable.noteEscrow.notes) {
      if (gone[entry.fee]) entry.note.fundingTxId = Crypto::Hash{};
    }
    if (!m_rpc.getWalletAddress(address) || !m_currency.parseAccountAddressString(address, payout) ||
        !noteSession(refundable, false).refundTransaction(payout, noteMinimumFee(), refund))
      return false;
    params.escrowRefundTxHex = Common::toHex(CryptoNote::toBinaryArray(refund));
    params.escrowRefundTxId = Common::podToHex(CryptoNote::getObjectHash(refund));
    params.escrowRefundBroadcast = true;
    if (!m_db.saveSwap(sm)) return false;
  }
  if (pending) {
    m_rpc.sendRawTransaction(params.escrowRefundTxHex);
    return true;
  }
  return settleNoteSpend(sm, params.escrowRefundTxId, params.escrowRefundTxHex, SwapState::ADAPTOR_REFUNDED);
}

bool SwapDaemon::advanceCooperativeNoteRefund(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (!params.escrowRefundTxHex.empty())
    return settleNoteSpend(sm, params.escrowRefundTxId, params.escrowRefundTxHex, SwapState::ADAPTOR_REFUNDED);
  if (record.notes.empty()) return false;
  if (record.notes.front().spendTxHex.empty()) {
    if (!advanceNoteRound(sm, true)) return false;
    if (params.role != SwapRole::BOB) return true;
    std::vector<CryptoNote::Transaction> refunds;
    NoteSwapSession session = noteSession(params, true);
    uint32_t height = 0;
    if (!session.allPeerPresigsAccepted() || !session.signedOurPresig() ||
        !session.claimTransactions(nullptr, refunds) || !m_rpc.getHeight(height))
      return true;
    scheduleNoteSpends(record, refunds, height);
    params.escrowRefundBroadcast = true;
    if (!m_db.saveSwap(sm)) return false;
  }
  return sendNoteSpends(sm, SwapState::ADAPTOR_REFUNDED);
}

bool SwapDaemon::processNoteSwap(SwapStateMachine& sm, uint32_t height) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (!m_makerKeysSet) {
    m_logger(ERROR) << "Swap " << params.swapId << " needs the daemon's key";
    return false;
  }
  const bool funder = params.role == SwapRole::BOB;
  if (!funder && record.ctrLockIntended && params.ctrLockTxId.empty() && !sm.isTerminal() && adoptSentLock(sm))
    return true;
  if (funder && noteRefundSettled(params)) {
    record.cooperativeRefundSettled = record.cooperativeRefundRequested;
    if (sm.transition(SwapState::ADAPTOR_REFUNDED, height)) return m_db.saveSwap(sm);
  }
  SwapPayment placed;
  if (!fundingRecorded(record)) trackNoteFunding(sm, placed);
  if (funder && !fundingRecorded(record) && record.refundHeight != 0 && height >= record.refundHeight)
    recordPartialFunding(sm);
  const bool funding = fundingRecorded(record);
  if (funding && (funder ? record.cooperativeRefundRequested || !params.escrowRefundTxHex.empty() : record.abandoned))
    followNoteRefund(sm);
  const SwapState state = sm.currentState();
  const bool beforeLock = state == SwapState::ADAPTOR_ESCROW_FUNDED || state == SwapState::ADAPTOR_PRESIGS_READY ||
                          state == SwapState::ADAPTOR_CTR_LOCKED;

  if (funder && anyNoteFunded(record) && height >= record.refundHeight) {
    const bool revealed = state == SwapState::ADAPTOR_SECRET_REVEALED ||
                          state == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV;
    if (claimWasStarted(params) ? noteRefundOpenAfterClaim(params, height) : !revealed) return refundNoteEscrow(sm);
  }
  if (funder && funding && record.cooperativeRefundRequested) {
    announceNoteFunding(params);
    return advanceCooperativeNoteRefund(sm);
  }
  if (!funder && record.abandoned) {
    bool known = false;
    if (anyNoteSpent(record, known)) {
      record.cooperativeRefundSettled = true;
      if (sm.transition(SwapState::ADAPTOR_REFUNDED, height)) return m_db.saveSwap(sm);
    }
    bool refundProposed = false;
    for (const NoteEscrowNote& entry : record.notes) refundProposed = refundProposed || entry.refundRound.ringAgreed;
    return funding && refundProposed ? advanceNoteRound(sm, true) : true;
  }
  if (!funder && beforeLock && !record.ctrLockIntended) {
    bool known = false;
    if (anyNoteSpent(record, known) && sm.transition(SwapState::ADAPTOR_REFUNDED, height)) return m_db.saveSwap(sm);
  }

  switch (state) {
    case SwapState::INITIATED:
      sendKeyExchange(params);
      return true;

    case SwapState::ADAPTOR_KEYS_EXCHANGED:
      return setUpNoteSwap(sm);

    case SwapState::ADAPTOR_ESCROW_FUNDED: {
      SwapPayment payment;
      if (!trackNoteFunding(sm, payment)) return true;
      if (funder) announceNoteFunding(params);
      if (!advanceNoteRound(sm, false)) return false;
      NoteSwapSession session = noteSession(params, false);
      if (session.allPeerPresigsAccepted() && session.signedOurPresig()) {
        if (!sm.transition(SwapState::ADAPTOR_PRESIGS_READY) || !m_db.saveSwap(sm)) return false;
      }
      return true;
    }

    case SwapState::ADAPTOR_PRESIGS_READY: {
      SwapPayment payment;
      if (!trackNoteFunding(sm, payment) || sm.currentState() != SwapState::ADAPTOR_PRESIGS_READY) return true;
      if (!advanceNoteRound(sm, false)) return false;
      if (!funder) return lockNoteCounterChain(sm);
      return handlePreSigsReady(sm);
    }

    case SwapState::ADAPTOR_CTR_LOCKED:
    case SwapState::ADAPTOR_WAITING_SPV: {
      if (funder && !params.ctrClaimAttempted &&
          (record.refundHeight <= height || record.refundHeight - height <= NOTE_LOCK_MARGIN_BLOCKS)) {
        m_logger(ERROR) << "Swap " << params.swapId
                        << ": too close to the refund height to claim the counterparty leg";
        return true;
      }
      return state == SwapState::ADAPTOR_CTR_LOCKED ? handleCtrLocked(sm) : handleWaitingSpv(sm);
    }

    case SwapState::ADAPTOR_SECRET_REVEALED:
    case SwapState::ADAPTOR_SECRET_CONFIRMED_SPV: {
      return funder ? settleFunderFee(sm, height) : claimNotes(sm);
    }

    default:
      return true;
  }
}

bool SwapDaemon::handleNoteMessage(SwapStateMachine& sm, const PeerMessage& msg) {
  SwapParams& params = sm.params();
  if (params.escrowFormat != EscrowFormat::NOTE_SPLIT || sm.isTerminal()) return false;
  NoteEscrowRecord& record = params.noteEscrow;
  const bool funder = params.role == SwapRole::BOB;
  const bool refundRound = msg.noteRound == 1;
  NoteSwapSession session = noteSession(params, refundRound);
  const auto refused = [&](const std::string& reason) {
    m_logger(WARNING) << "Swap " << params.swapId << ": message " << static_cast<int>(msg.type)
                      << " refused: " << reason;
    return false;
  };

  if (refundRound && !funder && !record.abandoned) {
    if (msg.type != PeerMessageType::NOTE_RINGS) return refused("no refund was proposed");
    if (record.ctrLockIntended || !params.ctrLockTxId.empty()) return refused("the counterparty leg is locked");
  }
  if (refundRound && funder && !record.cooperativeRefundRequested) return refused("no refund was requested");

  switch (msg.type) {
    case PeerMessageType::NOTE_TERMS: {
      if (!record.notes.empty()) return sameTerms(record, msg.noteTerms);
      uint32_t height = 0;
      if (!m_rpc.getHeight(height)) return false;
      const std::string refusal = session.acceptTerms(msg.noteTerms, params.xfgTimeoutHeight, height);
      return refusal.empty() ? true : refused(refusal);
    }
    case PeerMessageType::NOTE_KEY_IMAGES: {
      if (record.notes.empty()) return refused("no note terms yet");
      if (record.notes[0].peerImagesAccepted) return true;
      const std::string refusal = session.acceptKeyImages(msg.noteKeyImages);
      return refusal.empty() ? true : refused(refusal);
    }
    case PeerMessageType::NOTE_RINGS: {
      if (record.notes.empty()) return refused("no note terms yet");
      if (ringsMatch(record, msg.noteRings, refundRound)) return true;
      const std::string refusal = session.acceptRings(msg.noteRings, NOTE_RING_MINIMUM);
      if (!refusal.empty()) return refused(refusal);
      if (refundRound && !funder) record.abandoned = true;
      return true;
    }
    case PeerMessageType::NOTE_NONCE_COMMIT: {
      bool restarted = false;
      const std::string refusal = session.acceptNonceCommit(msg.noteNonceCommit, restarted);
      return refusal.empty() ? true : refused(refusal);
    }
    case PeerMessageType::NOTE_NONCE_REVEAL: {
      if (session.allNoncesAccepted()) return true;
      const std::string refusal = session.acceptNonceReveal(msg.noteNonceReveal);
      return refusal.empty() ? true : refused(refusal);
    }
    case PeerMessageType::NOTE_PRESIG: {
      if (session.allPeerPresigsAccepted()) return true;
      const std::string refusal = session.acceptPresig(msg.notePresig, noteMinimumFee());
      return refusal.empty() ? true : refused(refusal);
    }
    default:
      return false;
  }
}

std::string SwapDaemon::recordLock(const std::string& swapId, const std::string& reference) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm) || sm.params().escrowFormat != EscrowFormat::NOTE_SPLIT)
    return "no such note-split swap";
  SwapParams& params = sm.params();
  if (params.role != SwapRole::ALICE || !params.noteEscrow.ctrLockIntended || !params.ctrLockTxId.empty())
    return "that swap has no lock waiting for its reference";
  IChainClient* client = m_chainRegistry.getClient(params.pair);
  if (!client) return "the counterparty chain is not configured";
  return takeOwnLock(sm, *client, reference);
}

std::string SwapDaemon::takeOwnLock(SwapStateMachine& sm, IChainClient& client, const std::string& reference) {
  SwapParams& params = sm.params();
  SwapParams terms = counterChainTerms(params);
  terms.ctrLockTxId = reference;
  const ChainClientResult match = client.matchOwnLock(terms);
  if (!match.success) return "not this swap's lock: " + match.error;
  params.ctrLockTxId = reference;
  // What the chain's client rebuilt of the lock, for the seller's notice.
  if (!match.chainState.empty()) {
    params.chainState = match.chainState;
    params.ctrLockVout = match.outputIndex;
  }
  if (!sm.transition(SwapState::ADAPTOR_CTR_LOCKED) || !m_db.saveSwap(sm)) return "the record could not be saved";
  announceCounterpartyLock(params);
  return "";
}

bool SwapDaemon::clearPaymentIntent(const std::string& swapId) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm) || sm.params().escrowFormat != EscrowFormat::NOTE_SPLIT) return false;
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (params.role == SwapRole::BOB && record.feeFundingIntentHeight != 0 && isZero(record.feeFundingTxHash)) {
    if (!requestedFundingWasNeverSent(params, true)) return false;
    record.feeFundingIntentHeight = 0;
  } else if (params.role == SwapRole::BOB && record.fundingIntentHeight != 0 && isZero(params.escrowTxHash)) {
    if (!requestedFundingWasNeverSent(params, false)) return false;
    record.fundingIntentHeight = 0;
  } else if (params.role == SwapRole::ALICE && record.ctrLockIntended && params.ctrLockTxId.empty()) {
    IChainClient* client = m_chainRegistry.getClient(params.pair);
    ChainClientResult lock;
    const IChainClient::LockSearch search =
        client ? client->findLock(counterChainTerms(params), lock) : IChainClient::LockSearch::UNKNOWN;
    if (search == IChainClient::LockSearch::FOUND) {
      m_logger(ERROR) << "Swap " << swapId << ": the lock was sent, ref " << lock.txId
                      << "; not clearing. The daemon records it by itself";
      return false;
    }
    if (search != IChainClient::LockSearch::ABSENT) {
      m_logger(ERROR) << "Swap " << swapId << ": the counterparty chain cannot show that no lock was sent; not "
                      << "clearing. If it was sent, run record-lock with its reference";
      return false;
    }
    record.ctrLockIntended = false;
  } else {
    return false;
  }
  return m_db.saveSwap(sm);
}

}  // namespace XfgSwap
