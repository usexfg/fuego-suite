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
constexpr uint32_t FEE_BATCH_DUE_CONFIRMATIONS = NOTE_FUNDING_CONFIRMATIONS - (SWAP_FEE_CONFIRMATIONS + 1);

bool isZeroBytes(const void* data, size_t size) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  uint8_t any = 0;
  for (size_t i = 0; i < size; ++i) any |= bytes[i];
  return any == 0;
}

template <typename T>
bool isZero(const T& value) { return isZeroBytes(&value, sizeof(value)); }

bool fundingRecorded(const NoteEscrowRecord& record) { return !record.fundingBlockHash.empty(); }

std::vector<NoteFundingOutput> fundingOutputsOf(const SwapPayment& payment) {
  std::vector<NoteFundingOutput> outputs;
  for (const SwapPayment::Output& output : payment.outputs) {
    outputs.push_back({output.key, output.amount, output.outputIndex, output.globalIndex});
  }
  return outputs;
}

bool paysNotes(const NoteEscrowRecord& record, const SwapPayment& payment) {
  for (const NoteEscrowNote& entry : record.notes) {
    size_t paid = 0;
    for (const SwapPayment::Output& output : payment.outputs) {
      paid += std::memcmp(&output.key, &entry.note.key, sizeof(output.key)) == 0 &&
              output.amount == entry.note.terms.amount;
    }
    if (paid != 1) return false;
  }
  return !record.notes.empty();
}

std::vector<NoteFundingOutput> noteOutputsOf(const NoteEscrowRecord& record, const SwapPayment& payment) {
  std::vector<NoteFundingOutput> matched;
  for (const NoteFundingOutput& output : fundingOutputsOf(payment)) {
    for (const NoteEscrowNote& entry : record.notes) {
      if (std::memcmp(&output.key, &entry.note.key, sizeof(output.key)) == 0) {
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
      record.supersededRefundTxIds.push_back(entry.spendTxId);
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
  const size_t first = Crypto::rand<uint32_t>() % txs.size();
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
  if (terms.refundHeight != record.refundHeight || terms.noteKeys.size() != record.notes.size()) return false;
  for (size_t i = 0; i < record.notes.size(); ++i) {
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
    if (upgrade >= height && upgrade <= static_cast<uint64_t>(refundHeight) + MIN_CLAIM_RUNWAY_BLOCKS)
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
  return xfgAmount + swapProtocolFee(xfgAmount) +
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

bool SwapDaemon::findNotePayment(const SwapParams& params, SwapPayment& payment) {
  std::vector<SwapPayment> found;
  if (isZero(params.escrowTxHash) ||
      !m_rpc.findSwapPayments(Common::podToHex(params.escrowTxHash), {}, "", params.noteEscrow.fundingIntentHeight,
                              found) ||
      found.empty())
    return false;
  payment = found.front();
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

bool SwapDaemon::noteRingsStillOnChain(const NoteEscrowRecord& record) {
  for (const NoteEscrowNote& entry : record.notes) {
    std::vector<uint64_t> indexes(entry.ring.globalIndices.begin(), entry.ring.globalIndices.end());
    std::vector<RandomOutputEntry> found;
    if (indexes.empty() || !m_rpc.getOutputsAt(entry.note.terms.amount, indexes, found) ||
        found.size() != indexes.size())
      return false;
    for (size_t i = 0; i < indexes.size(); ++i) {
      if (std::memcmp(&found[i].outKey, &entry.ring.keys[i], sizeof(Crypto::PublicKey)) != 0) return false;
    }
  }
  return true;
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
    if (!entry.spendTxId.empty()) record.supersededRefundTxIds.push_back(entry.spendTxId);
    entry.spendTxHex.clear();
    entry.spendTxId.clear();
  }
  forgetRefundRound(record);
  supersedeSavedRefund(params);
  params.escrowRefundBroadcast = false;
  m_db.saveSwap(sm);
}

void SwapDaemon::supersedeSavedRefund(SwapParams& params) {
  if (!params.escrowRefundTxId.empty()) params.noteEscrow.supersededRefundTxIds.push_back(params.escrowRefundTxId);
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
    if (!entry.spendTxId.empty()) refunds.push_back(entry.spendTxId);
  }
  bool deep = false;
  for (const std::string& txId : refunds) {
    uint32_t confirmations = 0;
    if (!m_rpc.getTransactionConfirmations(txId, confirmations) || confirmations == 0) continue;
    if (confirmations < NOTE_FUNDING_CONFIRMATIONS) return false;
    deep = true;
  }
  bool known = false;
  return deep && allNotesSpent(record, known);
}

bool SwapDaemon::allNotesSpent(const NoteEscrowRecord& record, bool& known) {
  known = true;
  bool all = !record.notes.empty();
  for (const NoteEscrowNote& entry : record.notes) {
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
  if (record.notes.empty() || !findNotePayment(params, payment) || payment.inPool) return false;
  if (params.role == SwapRole::ALICE) {
    const std::string locked = fundingLockTimeRefusal(payment);
    if (!locked.empty()) {
      m_logger(ERROR) << "Swap " << params.swapId << ": " << locked;
      return false;
    }
  }
  if (record.fundingBlockHash == payment.blockHash) return true;
  if (fundingRecorded(record) && record.ctrLockIntended) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the funding moved to another block after the counterparty lock";
    return true;
  }
  NoteSwapSession session = noteSession(params, false);
  if (!session.recordFunding(params.escrowTxHash, noteOutputsOf(record, payment))) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the funding transaction does not pay the agreed notes";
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

bool SwapDaemon::fundNoteSwap(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  const std::string swapId = params.swapId;
  NoteSwapSession session = noteSession(params, false);
  const std::vector<std::pair<std::string, uint64_t>> destinations = session.fundingDestinations();

  if (record.cooperativeRefundRequested && record.fundingIntentHeight == 0) return true;

  if (record.fundingIntentHeight != 0) {
    std::vector<std::string> keys;
    for (const auto& destination : destinations) keys.push_back(destination.first);
    std::vector<SwapPayment> found;
    if (!m_rpc.findSwapPayments("", keys, "", record.fundingIntentHeight, found)) return false;
    const auto funding = std::find_if(found.begin(), found.end(),
                                      [&](const SwapPayment& payment) { return paysNotes(record, payment); });
    if (funding == found.end()) {
      m_logger(ERROR) << "Swap " << swapId << ": the wallet was asked to fund it and no funding is on the chain or in "
                      << "the pool. Check the wallet's history; if nothing was sent, run clear-payment-intent";
      return false;
    }
    params.escrowTxHash = funding->txHash;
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
  record.fundingIntentHeight = height > 1 ? height - 1 : 1;
  if (!m_db.saveSwap(sm)) return false;
  TransferResult sent;
  Crypto::Hash fundingHash;
  const PaymentResult result = m_rpc.fundSwapNotes(destinations, CryptoNote::parameters::MIN_TX_MIXIN_SIZE, sent);
  if (result == PaymentResult::NOTHING_SENT) {
    m_logger(ERROR) << "Swap " << swapId << ": the wallet sent no funding; trying again";
    saveSwapMerged(sm, [](SwapStateMachine& latest) { latest.params().noteEscrow.fundingIntentHeight = 0; });
    return false;
  }
  if (result != PaymentResult::SENT || !Common::podFromHex(sent.txHash, fundingHash)) {
    m_logger(ERROR) << "Swap " << swapId << ": the wallet did not confirm the funding; it will be looked for";
    return false;
  }
  return saveSwapMerged(sm, [fundingHash](SwapStateMachine& latest) { latest.params().escrowTxHash = fundingHash; });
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
    announceNoteFunding(params);
  }
  SwapPayment payment;
  trackNoteFunding(sm, payment);
  return true;
}

void SwapDaemon::announceNoteFunding(const SwapParams& params) {
  PeerMessage funded;
  funded.type = PeerMessageType::ESCROW_FUNDED;
  funded.escrowFunded.escrowTxHash = params.escrowTxHash;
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

std::string SwapDaemon::noteFeeRefusal(const SwapParams& params) {
  SwapFeeProof proof;
  std::vector<SwapPayment> found;
  if (!decodeSwapFeeProof(params.noteEscrow.feeProof, proof)) return "no fee proof has arrived";
  if (!m_rpc.findSwapPayments(Common::podToHex(proof.feeTxHash), {}, "", params.noteEscrow.fundingIntentHeight,
                              found) ||
      found.empty() || found.front().inPool)
    return "the fee transaction is not in a block";
  return noteFeePaymentRefusal(params, proof, found.front());
}

std::string SwapDaemon::noteFeePaymentRefusal(const SwapParams& params, SwapFeeProof proof,
                                              const SwapPayment& payment) {
  proof.feeTxHash = payment.txHash;
  SwapFeeTransaction transaction;
  transaction.confirmations = payment.confirmations;
  transaction.blockMajorVersion = payment.blockMajorVersion;
  transaction.hasFee = payment.hasFee;
  transaction.amount = payment.feeAmount;
  transaction.binding = payment.feeBinding;
  return swapFeeProofRefusal(proof, params.swapId, params.xfgAmount, m_currency.genesisBlockHash(), transaction);
}
std::string SwapDaemon::noteTimingRefusal(const SwapParams& params, uint32_t leadBlocks) {
  const NoteEscrowRecord& record = params.noteEscrow;
  if (record.abandoned) return "this swap was given up";
  if (record.cooperativeRefundRequested || !params.escrowRefundTxHex.empty() || !record.supersededRefundTxIds.empty())
    return "this swap is being refunded";
  const std::string upgrade = upgradeRefusal(record.refundHeight);
  if (!upgrade.empty()) return upgrade;
  uint32_t height = 0;
  uint64_t ctrHeight = 0;
  IChainClient* client = m_chainRegistry.getClient(params.pair);
  if (!client || !m_rpc.getHeight(height) || !client->getCurrentHeight(ctrHeight))
    return "the chain heights are unknown";
  if (record.refundHeight <= height) return "the refund height has passed";
  return noteTimelockRefusal(params.pair, params.requiredConfirmations, height, record.refundHeight, ctrHeight,
                             params.ctrTimeoutBlock, leadBlocks);
}

std::string SwapDaemon::noteFundedRefusal(const SwapParams& params, const SwapPayment& payment) {
  const NoteEscrowRecord& record = params.noteEscrow;
  const std::string locked = fundingLockTimeRefusal(payment);
  if (!locked.empty()) return locked;
  SwapParams copy = params;
  NoteSwapSession session = noteSession(copy, false);
  if (!session.allPeerPresigsAccepted() || !session.signedOurPresig()) return "the presignatures are not complete";
  if (!noteRingsStillOnChain(record)) return "a ring member is no longer on the chain";
  bool known = false;
  if (anyNoteSpent(record, known) || !known) return "a note is spent or its state is unknown";
  return "";
}

std::string SwapDaemon::noteLockRefusal(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  const std::string timing = noteTimingRefusal(params, 0);
  if (!timing.empty()) return timing;
  SwapPayment payment;
  if (findNotePayment(params, payment)) {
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
  return noteFeeRefusal(params);
}

bool SwapDaemon::lockNoteCounterChain(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  if (record.ctrLockIntended) {
    m_logger(ERROR) << "Swap " << params.swapId << ": a counterparty lock was being sent when the daemon stopped. "
                    << "Check that chain; if nothing was sent, run clear-payment-intent";
    return false;
  }
  const std::string refusal = noteLockRefusal(sm);
  if (!refusal.empty()) {
    m_logger(INFO) << "Swap " << params.swapId << " is not locking yet: " << refusal;
    return false;
  }
  return handlePreSigsReady(sm);
}

bool SwapDaemon::payNoteSwapFees() {
  struct Due {
    std::string swapId;
    SwapFeeMember member;
  };
  std::vector<Due> due;
  bool pressing = false;
  for (const std::string& swapId : m_db.listSwaps()) {
    SwapStateMachine sm;
    if (!m_db.loadSwap(swapId, sm) || sm.isTerminal()) continue;
    SwapParams& params = sm.params();
    if (params.role != SwapRole::BOB || params.escrowFormat != EscrowFormat::NOTE_SPLIT ||
        !params.noteEscrow.feeProof.empty() || params.noteEscrow.cooperativeRefundRequested ||
        (sm.currentState() != SwapState::ADAPTOR_ESCROW_FUNDED &&
         sm.currentState() != SwapState::ADAPTOR_PRESIGS_READY))
      continue;
    SwapPayment payment;
    if (!findNotePayment(params, payment) || payment.inPool || !noteFundedRefusal(params, payment).empty()) continue;
    const uint32_t lead = NOTE_FUNDING_LEAD_BLOCKS - std::min(payment.confirmations, NOTE_FUNDING_CONFIRMATIONS);
    if (!noteTimingRefusal(params, lead).empty()) continue;
    pressing = pressing || payment.confirmations >= FEE_BATCH_DUE_CONFIRMATIONS;
    due.push_back({swapId, {swapFeeId(swapId), swapProtocolFee(params.xfgAmount)}});
    if (due.size() == SWAP_FEE_BATCH_CAPACITY) {
      pressing = true;
      break;
    }
  }
  if (!pressing) return true;

  std::vector<SwapFeeMember> members;
  for (const Due& entry : due) members.push_back(entry.member);
  SwapFeeBatch batch;
  if (!buildSwapFeeBatch(members, batch)) return false;
  const Crypto::Hash binding = swapFeeBinding(m_currency.genesisBlockHash(), batch.rootHash, batch.total);
  for (size_t i = 0; i < due.size(); ++i) {
    SwapStateMachine sm;
    if (!m_db.loadSwap(due[i].swapId, sm)) return false;
    batch.proofs[i].feeTxHash = Crypto::Hash{};
    sm.params().noteEscrow.feeProof = encodeSwapFeeProof(batch.proofs[i]);
    if (!m_db.saveSwap(sm)) return false;
  }
  std::string txHashHex;
  Crypto::Hash txHash;
  const PaymentResult result = m_rpc.payAuntPolFee(batch.total, Common::podToHex(binding), txHashHex);
  if (result == PaymentResult::NOTHING_SENT) {
    m_logger(ERROR) << "The wallet sent no swap fee payment; trying again";
    for (const Due& entry : due) {
      SwapStateMachine sm;
      if (!m_db.loadSwap(entry.swapId, sm)) continue;
      saveSwapMerged(sm, [](SwapStateMachine& latest) { latest.params().noteEscrow.feeProof.clear(); });
    }
    return false;
  }
  if (result != PaymentResult::SENT || !Common::podFromHex(txHashHex, txHash)) {
    m_logger(ERROR) << "The wallet did not confirm the swap fee payment; it will be looked for";
    return false;
  }
  for (const Due& entry : due) recordNoteFeeTransaction(entry.swapId, txHash);
  return true;
}

bool SwapDaemon::recordNoteFeeTransaction(const std::string& swapId, const Crypto::Hash& txHash) {
  SwapStateMachine sm;
  SwapFeeProof proof;
  if (!m_db.loadSwap(swapId, sm) || !decodeSwapFeeProof(sm.params().noteEscrow.feeProof, proof)) return false;
  proof.feeTxHash = txHash;
  const std::string encoded = encodeSwapFeeProof(proof);
  return saveSwapMerged(sm, [encoded](SwapStateMachine& latest) { latest.params().noteEscrow.feeProof = encoded; });
}

bool SwapDaemon::settleNoteFee(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  SwapFeeProof proof;
  if (!decodeSwapFeeProof(params.noteEscrow.feeProof, proof)) return true;
  if (isZero(proof.feeTxHash)) {
    SwapFeeNode root;
    std::vector<SwapPayment> found;
    if (!swapFeeRoot(proof, swapFeeId(params.swapId), swapProtocolFee(params.xfgAmount), root)) return false;
    const Crypto::Hash binding = swapFeeBinding(m_currency.genesisBlockHash(), root.hash, root.sum);
    if (!m_rpc.findSwapPayments("", {}, Common::podToHex(binding), params.noteEscrow.fundingIntentHeight, found))
      return false;
    const auto paid = std::find_if(found.begin(), found.end(), [&](const SwapPayment& payment) {
      return !payment.inPool && noteFeePaymentRefusal(params, proof, payment).empty();
    });
    if (paid == found.end()) {
      m_logger(ERROR) << "Swap " << params.swapId << ": the swap fee was being paid and no confirmed payment of it is "
                      << "known. Check the wallet's history; if nothing was sent, run clear-payment-intent";
      return false;
    }
    proof.feeTxHash = paid->txHash;
    params.noteEscrow.feeProof = encodeSwapFeeProof(proof);
    if (!m_db.saveSwap(sm)) return false;
  }
  PeerMessage message;
  message.type = PeerMessageType::FEE_PROOF;
  message.feeProof = params.noteEscrow.feeProof;
  sendNoteMessage(params, message);
  return true;
}

bool SwapDaemon::resendNoteClaim(SwapStateMachine& sm, IChainClient* client) {
  SwapParams& params = sm.params();
  const SwapParams terms = counterChainTerms(params);
  if (client->hasConfirmedClaim(terms))
    return sm.transition(SwapState::ADAPTOR_SECRET_REVEALED) && m_db.saveSwap(sm);
  uint32_t height = 0;
  if (!m_rpc.getHeight(height) || params.noteEscrow.refundHeight <= height ||
      params.noteEscrow.refundHeight - height <= NOTE_LOCK_MARGIN_BLOCKS)
    return false;
  const std::string late = client->claimDeadlineError(terms);
  if (!late.empty()) {
    m_logger(ERROR) << "Swap " << params.swapId << ": not claiming again: " << late;
    return false;
  }
  if (!noteClaimBackedByTheChain(params)) return false;
  const ChainClientResult result = client->claim(terms);
  if (!result.success || result.txId.empty()) {
    m_logger(ERROR) << "Swap " << params.swapId << ": the claim is still unconfirmed: " << result.error;
    return false;
  }
  const std::string claimTxId = result.txId;
  return saveSwapMerged(sm, [claimTxId](SwapStateMachine& latest) { latest.params().ctrClaimTxId = claimTxId; });
}

bool SwapDaemon::sendNoteSpends(SwapStateMachine& sm, SwapState settled) {
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) return false;
  const bool allAtOnce = m_claimAllAtOnce || record.refundHeight <= height ||
                         record.refundHeight - height < NOTE_LOCK_MARGIN_BLOCKS + NOTE_CLAIM_SPREAD_BLOCKS;
  bool confirmed = true;
  for (const NoteEscrowNote& entry : record.notes) {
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
  if (record.notes.front().spendTxHex.empty()) {
    std::vector<CryptoNote::Transaction> claims;
    uint32_t height = 0;
    if (!m_rpc.getHeight(height)) return false;
    if (!noteSession(params, false).claimTransactions(&params.adaptorSecret, claims)) {
      m_logger(ERROR) << "Swap " << params.swapId << ": the claims cannot be completed";
      return false;
    }
    scheduleNoteSpends(record, claims, height);
    if (!m_db.saveSwap(sm)) return false;
  }
  return sendNoteSpends(sm, SwapState::ADAPTOR_XFG_SPENT);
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
  if (findNotePayment(params, payment) && !payment.inPool &&
      payment.blockHash == params.noteEscrow.fundingBlockHash && noteRingsStillOnChain(params.noteEscrow))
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
  if (height < params.noteEscrow.refundHeight || allNotesSpent(params.noteEscrow, known) || !known) return false;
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
  if (claimWasStarted(params)) {
    uint32_t tip = 0;
    if (!m_rpc.getHeight(tip) || !noteRefundOpenAfterClaim(params, tip)) {
      m_logger(ERROR) << "Swap " << params.swapId << ": the counterparty leg was claimed; the notes are the claimer's "
                      << "unless that lock is shown to have gone back to the buyer";
      return false;
    }
  }
  if (record.notes.empty() || (isZero(params.escrowTxHash) && record.fundingIntentHeight == 0)) return false;
  SwapPayment funding;
  if (!fundingRecorded(record)) trackNoteFunding(sm, funding);
  if (!fundingRecorded(record)) {
    record.cooperativeRefundRequested = true;
    return m_db.saveSwap(sm);
  }
  uint32_t height = 0;
  if (!m_rpc.getHeight(height)) return false;
  if (height < record.refundHeight) {
    record.cooperativeRefundRequested = true;
    return m_db.saveSwap(sm);
  }
  bool anyLeft = false;
  for (NoteEscrowNote& entry : record.notes) {
    const SpentState spent = m_rpc.keyImageSpentState(entry.note.keyImage);
    if (spent == SpentState::Unknown) return false;
    entry.spent = spent == SpentState::Spent;
    anyLeft = anyLeft || !entry.spent;
  }
  uint32_t confirmations = 0;
  if (!params.escrowRefundTxHex.empty() &&
      !(m_rpc.getTransactionConfirmations(params.escrowRefundTxId, confirmations) && confirmations > 0) &&
      spendsAny(params.escrowRefundTxHex, record)) {
    supersedeSavedRefund(params);
  }
  if (params.escrowRefundTxHex.empty()) {
    if (!anyLeft) return true;
    std::string address;
    CryptoNote::AccountPublicAddress payout;
    CryptoNote::Transaction refund;
    if (!m_rpc.getWalletAddress(address) || !m_currency.parseAccountAddressString(address, payout) ||
        !noteSession(params, false).refundTransaction(payout, noteMinimumFee(), refund))
      return false;
    params.escrowRefundTxHex = Common::toHex(CryptoNote::toBinaryArray(refund));
    params.escrowRefundTxId = Common::podToHex(CryptoNote::getObjectHash(refund));
    params.escrowRefundBroadcast = true;
    if (!m_db.saveSwap(sm)) return false;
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
  if (funder && noteRefundSettled(params)) {
    record.cooperativeRefundSettled = record.cooperativeRefundRequested;
    if (sm.transition(SwapState::ADAPTOR_REFUNDED, height)) return m_db.saveSwap(sm);
  }
  SwapPayment placed;
  if (!fundingRecorded(record)) trackNoteFunding(sm, placed);
  const bool funding = fundingRecorded(record);
  if (funding && (funder ? record.cooperativeRefundRequested || !params.escrowRefundTxHex.empty() : record.abandoned))
    followNoteRefund(sm);
  const SwapState state = sm.currentState();
  const bool beforeLock = state == SwapState::ADAPTOR_ESCROW_FUNDED || state == SwapState::ADAPTOR_PRESIGS_READY ||
                          state == SwapState::ADAPTOR_CTR_LOCKED;

  if (funder && funding && !record.notes.empty() && height >= record.refundHeight) {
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
      return funder ? (payNoteSwapFees(), true) : true;
    }

    case SwapState::ADAPTOR_PRESIGS_READY: {
      SwapPayment payment;
      if (!trackNoteFunding(sm, payment) || sm.currentState() != SwapState::ADAPTOR_PRESIGS_READY) return true;
      if (!advanceNoteRound(sm, false)) return false;
      if (!funder) return lockNoteCounterChain(sm);
      payNoteSwapFees();
      SwapStateMachine latest;
      if (!m_db.loadSwap(params.swapId, latest) || !settleNoteFee(latest)) return false;
      sm = std::move(latest);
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
      if (!funder) return claimNotes(sm);
      bool known = false;
      if (allNotesSpent(record, known) && sm.transition(SwapState::ADAPTOR_XFG_SPENT, height)) return m_db.saveSwap(sm);
      return true;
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
    case PeerMessageType::FEE_PROOF: {
      SwapFeeProof proof;
      if (funder || record.ctrLockIntended || !decodeSwapFeeProof(msg.feeProof, proof))
        return refused("not a usable fee proof");
      record.feeProof = msg.feeProof;
      return true;
    }
    default:
      return false;
  }
}

std::string SwapDaemon::recordLock(const std::string& swapId, const std::string& reference) {
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm) || sm.params().escrowFormat != EscrowFormat::NOTE_SPLIT)
    return "no such note-split swap";
  SwapParams& params = sm.params();
  if (params.role != SwapRole::ALICE || !params.noteEscrow.ctrLockIntended || !params.ctrLockTxId.empty())
    return "that swap has no lock waiting for its reference";
  IChainClient* client = m_chainRegistry.getClient(params.pair);
  if (!client) return "the counterparty chain is not configured";
  SwapParams terms = counterChainTerms(params);
  terms.ctrLockTxId = reference;
  const ChainClientResult match = client->matchOwnLock(terms);
  if (!match.success) return "not this swap's lock: " + match.error;
  params.ctrLockTxId = reference;
  if (!sm.transition(SwapState::ADAPTOR_CTR_LOCKED) || !m_db.saveSwap(sm)) return "the record could not be saved";
  announceCounterpartyLock(params);
  return "";
}

bool SwapDaemon::clearPaymentIntent(const std::string& swapId) {
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm) || sm.params().escrowFormat != EscrowFormat::NOTE_SPLIT) return false;
  SwapParams& params = sm.params();
  NoteEscrowRecord& record = params.noteEscrow;
  SwapFeeProof proof;
  if (decodeSwapFeeProof(record.feeProof, proof) && isZero(proof.feeTxHash)) {
    record.feeProof.clear();
  } else if (params.role == SwapRole::BOB && record.fundingIntentHeight != 0 && isZero(params.escrowTxHash)) {
    record.fundingIntentHeight = 0;
  } else if (params.role == SwapRole::ALICE && record.ctrLockIntended && params.ctrLockTxId.empty()) {
    IChainClient* client = m_chainRegistry.getClient(params.pair);
    std::string reference;
    const IChainClient::LockSearch search =
        client ? client->findLock(counterChainTerms(params), reference) : IChainClient::LockSearch::UNKNOWN;
    if (search == IChainClient::LockSearch::FOUND) {
      m_logger(ERROR) << "Swap " << swapId << ": the lock was sent. Run record-lock " << swapId << " " << reference;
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
