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

#include "SwapDaemon/NoteEscrowDriver.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <limits>
#include <numeric>
#include <set>
#include <tuple>

#include "Common/StringTools.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "crypto/crypto.h"

namespace XfgSwap {

namespace {

constexpr size_t RING_SIZE = SwapTxBuilder::MIN_RING_SIZE;
constexpr size_t RING_DECOYS = RING_SIZE - 1;
constexpr size_t SPARE_DECOYS = 4;
constexpr uint32_t SPEND_CONFIRMATIONS = 6;
constexpr uint32_t CLAIM_SPREAD_BLOCKS = 5;
constexpr uint32_t DEFAULT_COUNTERPARTY_CONFIRMATIONS = 6;
constexpr uint64_t FUNDING_SEARCH_MARGIN_BLOCKS = 100;
constexpr std::chrono::minutes HEIGHT_SNAPSHOT_LIFETIME{10};

template <typename T>
bool isZero(const T& value) {
  static const T zero{};
  return std::memcmp(&value, &zero, sizeof(T)) == 0;
}

template <typename T>
bool same(const T& a, const T& b) {
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

bool opens(const Crypto::SecretKey& secret, const Crypto::PublicKey& expected) {
  Crypto::PublicKey derived;
  return !isZero(secret) && Crypto::secret_key_to_public_key(secret, derived) && same(derived, expected);
}

uint32_t counterpartyConfirmations(const SwapParams& params) {
  return params.requiredConfirmations ? params.requiredConfirmations : DEFAULT_COUNTERPARTY_CONFIRMATIONS;
}

bool serializeWithId(const CryptoNote::Transaction& tx, std::string& txHex, std::string& txId) {
  Crypto::Hash hash;
  txHex = SwapTxBuilder::serializeToHex(tx);
  if (txHex.empty() || !CryptoNote::getObjectHash(tx, hash)) return false;
  txId = Common::podToHex(hash);
  return true;
}

// Every part of the record a peer message can change.
auto progressOf(const SwapParams& params) {
  const NoteEscrowRecord& record = params.noteEscrow;
  size_t images = 0, commitments = 0, nonces = 0, responses = 0;
  std::vector<std::vector<uint32_t>> rings;
  for (const NoteEscrowNote& entry : record.notes) {
    images += entry.peerImagesAccepted;
    commitments += entry.signer.peerCommitmentKnown;
    nonces += entry.signer.peerNonceAccepted;
    responses += entry.peerResponseReceived;
    rings.push_back(entry.ringAgreed ? entry.ring.globalIndices : std::vector<uint32_t>());
  }
  return std::make_tuple(record.notes.size(), images, commitments, nonces, responses, record.sessionNumber, rings,
                         record.payoutAddress, Common::podToHex(params.escrowTxHash));
}

size_t noteOccurrences(const std::vector<TxOutputInfo>& outputs, const SwapNote& note, size_t& position) {
  size_t count = 0;
  for (size_t i = 0; i < outputs.size(); ++i) {
    if (outputs[i].isSwapEscrow || !same(outputs[i].targetKey, note.key)) continue;
    position = i;
    ++count;
  }
  return count;
}

bool paysEveryNote(const std::vector<TxOutputInfo>& outputs, const NoteEscrowRecord& record) {
  return std::all_of(record.notes.begin(), record.notes.end(), [&outputs](const NoteEscrowNote& entry) {
    size_t position = 0;
    return noteOccurrences(outputs, entry.note, position) > 0 && outputs[position].amount == entry.note.terms.amount;
  });
}

std::vector<Crypto::PublicKey> keysOf(const NoteEscrowRecord& record) {
  std::vector<Crypto::PublicKey> keys;
  for (const NoteEscrowNote& entry : record.notes) keys.push_back(entry.note.key);
  return keys;
}

std::string tipRefusal(const NoteChainTip& tip) {
  if (tip.majorVersion < CryptoNote::BLOCK_MAJOR_VERSION_11) return "the node is not at v11 yet";
  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  if (tip.blockTime < now && now - tip.blockTime > MAX_TIP_AGE_SEC)
    return "the node's newest block is too old; it is stalled or still syncing";
  return "";
}

bool refundStarted(const SwapParams& params) { return !params.escrowRefundTxHex.empty(); }

// A transaction that spends escrow notes is on record.
bool claimSigned(const SwapParams& params) {
  return !params.escrowClaimTxHex.empty() || !params.noteEscrow.spends.empty();
}

bool nearRefundHeight(const SwapParams& params, uint32_t currentHeight) {
  return uint64_t(currentHeight) + XFG_URGENT_CLAIM_BLOCKS >= params.noteEscrow.refundHeight;
}

// A refund spends its notes together, so one of them spent elsewhere means it can never be mined.
bool savedRefundIsOvertaken(const SwapParams& params, const std::vector<size_t>& unspentNotes) {
  CryptoNote::BinaryArray blob;
  CryptoNote::Transaction refund;
  if (!Common::fromHex(params.escrowRefundTxHex, blob) || !CryptoNote::fromBinaryArray(refund, blob)) return false;
  std::set<std::string> spendable;
  for (size_t index : unspentNotes)
    spendable.insert(Common::podToHex(params.noteEscrow.notes[index].note.keyImage));
  return std::any_of(refund.inputs.begin(), refund.inputs.end(), [&spendable](const CryptoNote::TransactionInput& input) {
    const auto* note = boost::get<CryptoNote::TransactionInputSwapNoteRefund>(&input);
    return note && spendable.count(Common::podToHex(note->keyImage)) == 0;
  });
}

std::vector<size_t> shuffledIndexes(size_t count) {
  std::vector<size_t> indexes(count);
  for (size_t i = 0; i < count; ++i) {
    indexes[i] = i;
    std::swap(indexes[i], indexes[Crypto::rand<uint32_t>() % (i + 1)]);
  }
  return indexes;
}

bool counterpartyClaimMayBeOut(const SwapParams& params) {
  return params.ctrClaimAttempted || !params.ctrClaimTxId.empty() || params.adaptorSecretRevealedToPeer;
}

}  // namespace

NoteEscrowDriver::NoteEscrowDriver(NoteEscrowNode& node, NoteEscrowWallet& wallet,
                                   NoteEscrowCounterparty& counterparty, NoteEscrowHost& host,
                                   Logging::ILogger& logger)
    : m_node(node), m_wallet(wallet), m_counterparty(counterparty), m_host(host), m_logger(logger, "NoteEscrow") {}

bool NoteEscrowDriver::usesNotes(const SwapParams& params) { return params.escrowFormat == EscrowFormat::NOTE_SPLIT; }

bool NoteEscrowDriver::canStartWithNotes(const SwapParams& params) {
  return !usesNotes(params) && params.amountProtocolVersion == 2 && params.pair != SwapPair::XMR &&
         isZero(params.escrowTxHash);
}

bool NoteEscrowDriver::claimIsUrgent(const SwapParams& params, uint32_t currentHeight) {
  return params.role == SwapRole::ALICE && usesNotes(params) && opens(params.adaptorSecret, params.adaptorPoint) &&
         nearRefundHeight(params, currentHeight);
}

NoteSwapSession NoteEscrowDriver::session(SwapParams& params) const {
  return NoteSwapSession(params, [this](const std::string& text, CryptoNote::AccountPublicAddress& address) {
    return m_host.parseAddress(text, address);
  });
}

MinimumFee NoteEscrowDriver::feeRule() const {
  return [this](size_t outputCount) { return m_host.minimumFee(outputCount); };
}

bool NoteEscrowDriver::commit(SwapStateMachine& sm, SwapStateMachine& next) {
  if (!m_host.save(next)) {
    m_logger(Logging::WARNING) << "Swap " << sm.params().swapId << ": the record changed or was not saved; retrying";
    return false;
  }
  sm = next;
  return true;
}

// For what must reach the disk even while the peer keeps writing: when the record changed since it
// was read, `change` is applied to the stored one. `change` returns false when it no longer applies.
template <typename Change>
bool NoteEscrowDriver::saveMerged(SwapStateMachine& sm, Change&& change) {
  SwapStateMachine next = sm;
  if (!change(next)) return false;
  if (!m_host.save(next)) return m_host.update(sm, change);
  sm = next;
  return true;
}

void NoteEscrowDriver::observeHeights(const SwapParams& params) {
  NoteChainTip tip;
  HeightSnapshot snapshot;
  if (!m_node.tip(tip) || !m_counterparty.height(params.pair, snapshot.counterpartyHeight)) return;
  snapshot.xfgHeight = tip.height;
  snapshot.takenAt = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(m_heightsMutex);
  m_heights[params.pair] = snapshot;
}

void NoteEscrowDriver::tick(SwapStateMachine& sm) {
  const SwapState state = sm.currentState();
  const bool awaitingFunding = state == SwapState::ADAPTOR_KEYS_EXCHANGED;
  if (awaitingFunding && !usesNotes(sm.params()) && !canStartWithNotes(sm.params())) return;
  if (refundStarted(sm.params())) return;
  if (awaitingFunding && sm.params().role == SwapRole::ALICE) observeHeights(sm.params());

  SwapStateMachine next = sm;
  bool changed = false;
  if (awaitingFunding) changed = agreeOnNotes(next) || settleFunding(next);
  if (state == SwapState::ADAPTOR_ESCROW_FUNDED) changed = advanceSigning(next);
  if (changed && !commit(sm, next)) return;
  if (awaitingFunding && sm.params().role == SwapRole::BOB) fundOnce(sm);
  sendOwed(sm.params());
}

bool NoteEscrowDriver::planNotes(SwapParams& params) {
  if (isZero(params.adaptorPoint) || isZero(params.peerSwapPubKey)) return false;
  NoteSwapSession funder = session(params);
  MsgNoteTerms terms;
  MsgNoteKeyImages images;
  if (funder.planAsFunder(params.xfgTimeoutHeight, terms) && funder.makeKeyImages(images)) return true;
  m_logger(Logging::ERROR) << "Swap " << params.swapId << ": the notes cannot be planned";
  return false;
}

bool NoteEscrowDriver::agreeOnNotes(SwapStateMachine& next) {
  SwapParams& params = next.params();
  const SwapParams untouched = params;
  bool changed = false;
  if (params.role == SwapRole::BOB) {
    changed = params.noteEscrow.notes.empty() && planNotes(params);
  } else {
    NoteSwapSession claimer = session(params);
    MsgNoteKeyImages images;
    changed = claimer.allPeerImagesAccepted() && !claimer.allImagesKnown() && claimer.makeKeyImages(images);
  }
  if (!changed) params = untouched;
  return changed;
}

// ── Funding ──────────────────────────────────────────────────────────────

std::string NoteEscrowDriver::timelockRefusal(const SwapParams& params, uint32_t xfgHeight) {
  uint64_t counterpartyHeight = 0;
  if (!m_counterparty.height(params.pair, counterpartyHeight)) return "the counterparty chain height is unavailable";
  const uint32_t confirmations = counterpartyConfirmations(params);
  if (!counterpartyWindowSufficient(params.pair, confirmations, counterpartyHeight, params.ctrTimeoutBlock))
    return "the counterparty window is too short to claim in";
  if (!timelockOrderingOk(params.pair, xfgHeight, params.noteEscrow.refundHeight, counterpartyHeight,
                          params.ctrTimeoutBlock, timelockMarginSec(params.pair, confirmations)))
    return "the XFG refund does not outlast the counterparty timeout by the margin";
  return "";
}

std::string NoteEscrowDriver::fundingRefusal(const SwapParams& params, const NoteChainTip& tip) {
  const NoteEscrowRecord& record = params.noteEscrow;
  SwapParams scratch = params;
  NoteSwapSession funder = session(scratch);
  if (record.fundingAttemptHeight != 0 || !isZero(params.escrowTxHash)) return "funding was already attempted";
  if (!funder.allImagesKnown() || !funder.allPeerImagesAccepted()) return "the key images are not exchanged";
  if (!opens(params.ourSwapSecKey, params.ourSwapPubKey)) return "our swap key cannot sign a refund";
  if (!opens(params.adaptorSecret, params.adaptorPoint)) return "the adaptor secret does not open T";
  if (record.refundHeight != params.xfgTimeoutHeight) return "the notes carry another refund height";
  const std::string tipProblem = tipRefusal(tip);
  if (!tipProblem.empty()) return tipProblem;
  const std::string timelocks = timelockRefusal(params, tip.height);
  if (!timelocks.empty()) return timelocks;
  if (imagesState(record) != SpentState::Unspent) return "a note key image is not known to be unspent";
  std::set<uint64_t> amounts;
  uint64_t escrowed = 0;
  for (const NoteEscrowNote& entry : record.notes) {
    amounts.insert(entry.note.terms.amount);
    escrowed += entry.note.terms.amount;
  }
  for (uint64_t amount : amounts) {
    std::vector<RandomOutputEntry> decoys;
    if (!chooseDecoys(amount, keysOf(record), decoys))
      return "fewer than " + std::to_string(RING_DECOYS) + " decoys exist for amount " + std::to_string(amount);
  }
  std::string ownAddress;
  CryptoNote::AccountPublicAddress refundAddress;
  CryptoNote::Transaction refundTx;
  if (!m_wallet.address(ownAddress) || !m_host.parseAddress(ownAddress, refundAddress) ||
      !funder.refundTransaction(refundAddress, feeRule(), refundTx))
    return "the refund transaction does not build";
  uint64_t balance = 0;
  const uint64_t fee = m_host.minimumFee(record.notes.size() + MAX_SWAP_NOTES);
  if (!m_wallet.spendableBalance(balance)) return "the wallet balance is unavailable";
  if (balance < fee || balance - fee < escrowed) return "the wallet balance does not cover the notes and the fee";
  return m_host.fundingRefusal(params);
}

void NoteEscrowDriver::fundOnce(SwapStateMachine& sm) {
  if (!usesNotes(sm.params()) || !isZero(sm.params().escrowTxHash)) return;
  Crypto::Hash hash;
  if (sm.params().noteEscrow.fundingAttemptHeight != 0) {
    if (findFunding(sm.params(), false, hash) == FundingSearch::Found) recordFundingHash(sm, hash);
    return;
  }
  NoteChainTip tip;
  if (!session(sm.params()).allImagesKnown() || !m_node.tip(tip)) return;
  const std::string refusal = fundingRefusal(sm.params(), tip);
  if (!refusal.empty()) {
    m_logger(Logging::WARNING) << "Swap " << sm.params().swapId << " not funded: " << refusal;
    return;
  }
  SwapStateMachine next = sm;
  next.params().noteEscrow.fundingAttemptHeight = tip.height;
  if (!commit(sm, next)) return;

  std::string txHashHex;
  const bool sent = m_wallet.fundNotes(session(sm.params()).fundingDestinations(), RING_DECOYS, txHashHex);
  if (sent && Common::podFromHex(txHashHex, hash) && !isZero(hash)) {
    recordFundingHash(sm, hash);
    return;
  }
  m_logger(Logging::ERROR) << "Swap " << sm.params().swapId
                           << ": the funding outcome is unknown; it is searched for in the wallet and never repeated";
}

bool NoteEscrowDriver::recordFundingHash(SwapStateMachine& sm, const Crypto::Hash& hash) {
  const bool saved = saveMerged(sm, [&hash](SwapStateMachine& latest) {
    if (isZero(latest.params().escrowTxHash)) latest.params().escrowTxHash = hash;
    return true;
  });
  m_logger(saved ? Logging::INFO : Logging::ERROR)
      << "Swap " << sm.params().swapId << " funding transaction " << Common::podToHex(hash)
      << (saved ? " recorded" : " not recorded; it is searched for in the wallet");
  return saved;
}

NoteEscrowDriver::FundingSearch NoteEscrowDriver::findFunding(const SwapParams& params, bool wholeHistory,
                                                              Crypto::Hash& found) {
  std::vector<FuegoRpcWire::WalletTransferRef> transfers;
  if (!m_wallet.confirmedOutgoing(transfers)) return FundingSearch::Unknown;
  bool everyLookupAnswered = true;
  for (const FuegoRpcWire::WalletTransferRef& transfer : transfers) {
    if (!wholeHistory && transfer.blockHeight + FUNDING_SEARCH_MARGIN_BLOCKS < params.noteEscrow.fundingAttemptHeight)
      continue;
    TransactionLookup tx;
    if (m_node.transaction(transfer.txHashHex, tx) != NodeLookup::Found) {
      everyLookupAnswered = false;
      continue;
    }
    if (paysEveryNote(tx.outputs, params.noteEscrow) && Common::podFromHex(transfer.txHashHex, found))
      return FundingSearch::Found;
  }
  return everyLookupAnswered ? FundingSearch::Nothing : FundingSearch::Unknown;
}

bool NoteEscrowDriver::abandonFunding(SwapStateMachine& sm) {
  const SwapParams& params = sm.params();
  const auto refuse = [&](const std::string& reason) {
    m_logger(Logging::ERROR) << "Swap " << params.swapId << " not abandoned: " << reason;
    return false;
  };
  const uint32_t attemptHeight = params.noteEscrow.fundingAttemptHeight;
  NoteChainTip tip;
  if (params.role != SwapRole::BOB || !usesNotes(params) || sm.currentState() != SwapState::ADAPTOR_KEYS_EXCHANGED ||
      attemptHeight == 0)
    return refuse("no funding attempt is pending");
  if (!m_node.tip(tip)) return refuse("the node does not answer");
  if (tip.height < uint64_t(attemptHeight) + FUNDING_ATTEMPT_EXPIRY_BLOCKS)
    return refuse("the attempt at height " + std::to_string(attemptHeight) + " can still confirm until height " +
                  std::to_string(uint64_t(attemptHeight) + FUNDING_ATTEMPT_EXPIRY_BLOCKS));
  TransactionLookup recorded;
  if (!isZero(params.escrowTxHash) &&
      m_node.transaction(Common::podToHex(params.escrowTxHash), recorded) != NodeLookup::Missing)
    return refuse("the node has the funding transaction or does not answer");
  Crypto::Hash hash;
  switch (findFunding(params, true, hash)) {
    case FundingSearch::Found:
      recordFundingHash(sm, hash);
      return refuse("the funding transaction exists");
    case FundingSearch::Unknown:
      return refuse("the wallet history could not be checked in full");
    case FundingSearch::Nothing:
      break;
  }
  if (imagesState(params.noteEscrow) != SpentState::Unspent) return refuse("a note key image is not known to be unspent");
  SwapStateMachine next = sm;
  return next.transition(SwapState::FAILED) && commit(sm, next);
}

NoteEscrowDriver::FundingCheck NoteEscrowDriver::checkFunding(const SwapParams& params) {
  const auto notReady = [](const std::string& problem) {
    FundingCheck check;
    check.problem = problem;
    return check;
  };
  if (params.noteEscrow.notes.empty() || isZero(params.escrowTxHash)) return notReady("no funding transaction is known");
  const std::string txHashHex = Common::podToHex(params.escrowTxHash);
  TransactionLookup tx;
  uint32_t confirmations = 0;
  std::vector<uint64_t> indexes;
  if (m_node.transaction(txHashHex, tx) != NodeLookup::Found) return notReady("the funding transaction is not found");
  if (tx.unlockTime != 0) return notReady("the funding transaction is time-locked");
  if (!m_node.confirmations(txHashHex, confirmations) || confirmations < XFG_ESCROW_LOCK_CONFIRMATIONS)
    return notReady("the funding transaction has " + std::to_string(confirmations) + " of " +
                    std::to_string(XFG_ESCROW_LOCK_CONFIRMATIONS) + " confirmations");
  if (!m_node.globalIndexes(txHashHex, indexes) || indexes.size() != tx.outputs.size())
    return notReady("the output indexes are unavailable");
  FundingCheck check;
  for (const NoteEscrowNote& entry : params.noteEscrow.notes) {
    size_t position = 0;
    if (noteOccurrences(tx.outputs, entry.note, position) != 1) return notReady("a note key is not paid exactly once");
    if (tx.outputs[position].amount != entry.note.terms.amount) return notReady("a note is paid with another amount");
    if (indexes[position] > std::numeric_limits<uint32_t>::max()) return notReady("an output index is out of range");
    NoteFundingOutput output;
    output.key = entry.note.key;
    output.amount = entry.note.terms.amount;
    output.outputIndex = static_cast<uint32_t>(position);
    output.globalIndex = static_cast<uint32_t>(indexes[position]);
    check.outputs.push_back(output);
  }
  return check;
}

bool NoteEscrowDriver::settleFunding(SwapStateMachine& next) {
  SwapParams& params = next.params();
  if (!usesNotes(params) || isZero(params.escrowTxHash) || !session(params).allImagesKnown()) return false;
  const FundingCheck funding = checkFunding(params);
  if (!funding.problem.empty()) {
    m_logger(Logging::INFO) << "Swap " << params.swapId << " waits: " << funding.problem;
    return false;
  }
  return session(params).recordFunding(params.escrowTxHash, funding.outputs) &&
         next.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
}

SpentState NoteEscrowDriver::imagesState(const NoteEscrowRecord& record) {
  bool everyoneUnspent = !record.notes.empty();
  for (const NoteEscrowNote& entry : record.notes) {
    const SpentState state = entry.note.imagesKnown ? m_node.imageState(entry.note.keyImage) : SpentState::Unknown;
    if (state == SpentState::Spent) return SpentState::Spent;
    everyoneUnspent = everyoneUnspent && state == SpentState::Unspent;
  }
  return everyoneUnspent ? SpentState::Unspent : SpentState::Unknown;
}

// False while the node leaves any note in doubt. The notes seen unspent are asked for again once
// another is seen spent, so a transaction mined between two answers is not taken for half of itself.
bool NoteEscrowDriver::findUnspentNotes(const NoteEscrowRecord& record, std::vector<size_t>& unspent) {
  const auto keepUnspent = [&](const std::vector<size_t>& candidates) {
    std::vector<size_t> kept;
    for (size_t index : candidates) {
      const SwapNote& note = record.notes[index].note;
      const SpentState state = note.imagesKnown ? m_node.imageState(note.keyImage) : SpentState::Unknown;
      if (state == SpentState::Unknown) return false;
      if (state == SpentState::Unspent) kept.push_back(index);
    }
    unspent = kept;
    return true;
  };
  std::vector<size_t> everyNote(record.notes.size());
  std::iota(everyNote.begin(), everyNote.end(), size_t(0));
  return keepUnspent(everyNote) && (unspent.size() == everyNote.size() || keepUnspent(std::vector<size_t>(unspent)));
}

// ── Rings and signatures ─────────────────────────────────────────────────

bool NoteEscrowDriver::chooseDecoys(uint64_t amount, const std::vector<Crypto::PublicKey>& excluded,
                                    std::vector<RandomOutputEntry>& decoys) {
  std::vector<RandomOutputEntry> offered;
  decoys.clear();
  if (!m_node.randomOutputs(amount, RING_DECOYS + excluded.size() + SPARE_DECOYS, offered)) return false;
  std::shuffle(offered.begin(), offered.end(), Crypto::random_engine<uint64_t>());
  std::set<uint64_t> takenIndexes;
  std::vector<Crypto::PublicKey> takenKeys = excluded;
  for (const RandomOutputEntry& entry : offered) {
    const bool keyTaken = std::any_of(takenKeys.begin(), takenKeys.end(),
                                      [&entry](const Crypto::PublicKey& key) { return same(key, entry.outKey); });
    if (keyTaken || entry.globalIndex > std::numeric_limits<uint32_t>::max() || isZero(entry.outKey) ||
        !Crypto::check_key(entry.outKey) || !takenIndexes.insert(entry.globalIndex).second)
      continue;
    takenKeys.push_back(entry.outKey);
    decoys.push_back(entry);
    if (decoys.size() == RING_DECOYS) return true;
  }
  return false;
}

bool NoteEscrowDriver::buildRing(const NoteEscrowRecord& record, const SwapNote& note, SwapNoteRingMembers& ring) {
  std::vector<RandomOutputEntry> members;
  if (!chooseDecoys(note.terms.amount, keysOf(record), members)) return false;
  members.push_back({note.globalIndex, note.key});
  std::sort(members.begin(), members.end(), [](const RandomOutputEntry& a, const RandomOutputEntry& b) {
    return a.globalIndex < b.globalIndex;
  });
  ring = SwapNoteRingMembers();
  for (const RandomOutputEntry& member : members) {
    if (same(member.outKey, note.key)) ring.realIndex = ring.keys.size();
    ring.globalIndices.push_back(static_cast<uint32_t>(member.globalIndex));
    ring.keys.push_back(member.outKey);
  }
  return ringMembersAreSound(ring, note, RING_SIZE);
}

NoteEscrowDriver::RingComparison NoteEscrowDriver::compareRings(const NoteEscrowRecord& record) {
  for (const NoteEscrowNote& entry : record.notes) {
    const SwapNoteRingMembers& ring = entry.ring;
    if (!entry.ringAgreed || !ringMembersAreSound(ring, entry.note, RING_SIZE)) return RingComparison::Different;
    std::vector<RandomOutputEntry> onChain;
    if (!m_node.outputsAt(entry.note.terms.amount, {ring.globalIndices.begin(), ring.globalIndices.end()}, onChain) ||
        onChain.size() != ring.globalIndices.size())
      return RingComparison::Unknown;
    for (size_t i = 0; i < ring.globalIndices.size(); ++i) {
      const auto held = std::find_if(onChain.begin(), onChain.end(), [&](const RandomOutputEntry& output) {
        return output.globalIndex == ring.globalIndices[i];
      });
      if (held == onChain.end()) return RingComparison::Unknown;
      if (!same(held->outKey, ring.keys[i])) return RingComparison::Different;
    }
  }
  return record.notes.empty() ? RingComparison::Unknown : RingComparison::Same;
}

bool NoteEscrowDriver::adoptFundingIndexes(SwapParams& params, const FundingCheck& funding, bool& changed) {
  const NoteEscrowRecord& record = params.noteEscrow;
  bool moved = false;
  for (size_t i = 0; i < record.notes.size(); ++i)
    moved = moved || record.notes[i].note.globalIndex != funding.outputs[i].globalIndex;
  if (!moved) return true;
  if (session(params).allPeerPresigsAccepted()) {
    m_logger(Logging::ERROR) << "Swap " << params.swapId << ": a reorganization moved the signed notes; only a refund is left";
    return false;
  }
  changed = true;
  return session(params).recordFunding(params.escrowTxHash, funding.outputs);
}

bool NoteEscrowDriver::proposeRingsIfNeeded(SwapParams& params, bool& changed) {
  NoteSwapSession claimer = session(params);
  if (claimer.allPeerPresigsAccepted()) return true;
  if (claimer.ringsAgreed()) {
    const RingComparison comparison = compareRings(params.noteEscrow);
    if (comparison == RingComparison::Same) return true;
    if (comparison == RingComparison::Unknown) return false;
  }
  std::vector<SwapNoteRingMembers> rings(params.noteEscrow.notes.size());
  for (size_t i = 0; i < rings.size(); ++i) {
    if (!buildRing(params.noteEscrow, params.noteEscrow.notes[i].note, rings[i])) {
      m_logger(Logging::WARNING) << "Swap " << params.swapId << ": not enough decoys for a ring";
      return false;
    }
  }
  std::string payoutAddress = params.noteEscrow.payoutAddress;
  MsgNoteRings message;
  if (payoutAddress.empty() && !m_wallet.address(payoutAddress)) return false;
  if (!claimer.proposeRings(rings, payoutAddress, RING_SIZE, message)) return false;
  changed = true;
  return true;
}

bool NoteEscrowDriver::advanceSigning(SwapStateMachine& next) {
  SwapParams& params = next.params();
  if (!usesNotes(params)) return false;
  const FundingCheck funding = checkFunding(params);
  if (!funding.problem.empty()) {
    m_logger(Logging::WARNING) << "Swap " << params.swapId << " signing waits: " << funding.problem;
    return false;
  }
  const bool weAreClaimer = params.role == SwapRole::ALICE;
  bool changed = false;
  if (!adoptFundingIndexes(params, funding, changed)) return false;
  if (weAreClaimer && !proposeRingsIfNeeded(params, changed)) return changed;

  NoteSwapSession signer = session(params);
  MsgNoteNonceCommit commitment;
  MsgNoteNonceReveal reveal;
  MsgNotePresig presig;
  if (signer.ringsAgreed() && !signer.committed()) changed = signer.makeNonceCommit(commitment) || changed;
  if (signer.committed() && signer.allCommitmentsAccepted() && !signer.nonceRevealed())
    changed = signer.makeNonceReveal(reveal) || changed;
  const bool ourTurn = weAreClaimer || signer.allPeerPresigsAccepted();
  if (signer.nonceRevealed() && signer.allNoncesAccepted() && ourTurn && !signer.signedOurPresig())
    changed = signer.makePresig(feeRule(), presig) || changed;
  if (signer.signedOurPresig() && signer.allPeerPresigsAccepted())
    changed = next.transition(SwapState::ADAPTOR_PRESIGS_READY) || changed;
  return changed;
}

// ── Peer messages ────────────────────────────────────────────────────────

std::vector<PeerMessage> NoteEscrowDriver::messagesOwed(const SwapParams& params) const {
  std::vector<PeerMessage> owed;
  if (!usesNotes(params)) return owed;
  SwapParams scratch = params;
  NoteSwapSession stored = session(scratch);
  const bool weAreFunder = params.role == SwapRole::BOB;
  const bool fundingKnown = !isZero(params.escrowTxHash);
  const auto owe = [&owed](PeerMessageType type) -> PeerMessage& {
    owed.emplace_back();
    owed.back().type = type;
    return owed.back();
  };
  const auto dropUnless = [&owed](bool built) {
    if (!built) owed.pop_back();
  };

  if (weAreFunder && !stored.allPeerImagesAccepted()) dropUnless(stored.storedTerms(owe(PeerMessageType::NOTE_TERMS).noteTerms));
  if (weAreFunder ? !stored.allPeerImagesAccepted() : !fundingKnown)
    dropUnless(stored.storedKeyImages(owe(PeerMessageType::NOTE_KEY_IMAGES).noteKeyImages));
  if (weAreFunder && fundingKnown && !stored.ringsAgreed())
    owe(PeerMessageType::ESCROW_FUNDED).escrowFunded.escrowTxHash = params.escrowTxHash;
  if (!weAreFunder && stored.ringsAgreed() && !stored.allCommitmentsAccepted())
    dropUnless(stored.storedRings(owe(PeerMessageType::NOTE_RINGS).noteRings));
  if (stored.committed() && !stored.allNoncesAccepted())
    dropUnless(stored.makeNonceCommit(owe(PeerMessageType::NOTE_NONCE_COMMIT).noteNonceCommit));
  if (stored.nonceRevealed() && !stored.allPeerPresigsAccepted())
    dropUnless(stored.makeNonceReveal(owe(PeerMessageType::NOTE_NONCE_REVEAL).noteNonceReveal));
  const bool peerAwaitsPresig = weAreFunder ? params.ctrLockTxId.empty() : !stored.allPeerPresigsAccepted();
  if (stored.signedOurPresig() && peerAwaitsPresig)
    dropUnless(stored.makePresig(feeRule(), owe(PeerMessageType::NOTE_PRESIG).notePresig));
  return owed;
}

void NoteEscrowDriver::sendOwed(const SwapParams& params) {
  for (PeerMessage& message : messagesOwed(params)) {
    message.swapId = params.swapId;
    m_host.send(params, message);
  }
}

std::string NoteEscrowDriver::acceptTerms(SwapStateMachine& sm, const MsgNoteTerms& terms) {
  SwapParams& params = sm.params();
  if (usesNotes(params)) return session(params).acceptTerms(terms, 0, 0);
  if (sm.currentState() != SwapState::ADAPTOR_KEYS_EXCHANGED) return "note terms arrived before this swap was accepted";
  if (!canStartWithNotes(params)) return "this swap does not use notes";
  if (isZero(params.adaptorPoint)) return "note terms arrived before T";
  HeightSnapshot heights;
  {
    std::lock_guard<std::mutex> lock(m_heightsMutex);
    const auto known = m_heights.find(params.pair);
    if (known == m_heights.end() || std::chrono::steady_clock::now() - known->second.takenAt > HEIGHT_SNAPSHOT_LIFETIME)
      return "the chain heights are not known yet";
    heights = known->second;
  }
  uint64_t minimumWindow = 0;
  if (params.ctrTimeoutBlock <= heights.counterpartyHeight ||
      !minimumXfgWindowBlocks(params.pair, counterpartyConfirmations(params),
                              params.ctrTimeoutBlock - heights.counterpartyHeight, minimumWindow) ||
      minimumWindow > std::numeric_limits<uint32_t>::max() - uint64_t(heights.xfgHeight))
    return "the counterparty window has passed or is out of range";
  const std::string refusal = session(params).acceptTerms(terms, heights.xfgHeight + minimumWindow, heights.xfgHeight);
  if (refusal.empty()) params.xfgTimeoutHeight = terms.refundHeight;
  return refusal;
}

std::string NoteEscrowDriver::acceptFundingNotice(SwapParams& params, const MsgEscrowFunded& notice) {
  if (params.role != SwapRole::ALICE) return "only the claimer accepts a funding notice";
  if (isZero(notice.escrowTxHash)) return "the funding notice carries no hash";
  if (!usesNotes(params) || !session(params).allImagesKnown()) return "the funding notice arrived before the key images";
  if (!isZero(params.escrowTxHash) && !same(params.escrowTxHash, notice.escrowTxHash))
    return "the funding notice differs from the one already accepted";
  params.escrowTxHash = notice.escrowTxHash;
  return "";
}

std::string NoteEscrowDriver::acceptSigningMessage(SwapStateMachine& sm, const PeerMessage& message) {
  SwapParams& params = sm.params();
  const SwapState state = sm.currentState();
  if (state != SwapState::ADAPTOR_ESCROW_FUNDED && state != SwapState::ADAPTOR_PRESIGS_READY)
    return "the escrow is not in its signing phase";
  if (refundStarted(params)) return "the escrow is being refunded";
  NoteSwapSession signer = session(params);
  bool restarted = false;
  switch (message.type) {
    case PeerMessageType::NOTE_RINGS:
      return signer.acceptRings(message.noteRings, RING_SIZE);
    case PeerMessageType::NOTE_NONCE_COMMIT:
      return signer.acceptNonceCommit(message.noteNonceCommit, restarted);
    case PeerMessageType::NOTE_NONCE_REVEAL:
      return signer.acceptNonceReveal(message.noteNonceReveal);
    case PeerMessageType::NOTE_PRESIG:
      return signer.acceptPresig(message.notePresig, feeRule());
    default:
      return "not a note escrow message";
  }
}

std::string NoteEscrowDriver::handleMessage(SwapStateMachine& sm, const PeerMessage& message, bool& changed) {
  SwapParams& params = sm.params();
  const auto before = progressOf(params);
  std::string refusal;
  switch (message.type) {
    case PeerMessageType::NOTE_TERMS:
      refusal = acceptTerms(sm, message.noteTerms);
      break;
    case PeerMessageType::NOTE_KEY_IMAGES:
      refusal = usesNotes(params) ? session(params).acceptKeyImages(message.noteKeyImages)
                                  : std::string("key images arrived before the note terms");
      break;
    case PeerMessageType::ESCROW_FUNDED:
      refusal = acceptFundingNotice(params, message.escrowFunded);
      break;
    default:
      refusal = usesNotes(params) ? acceptSigningMessage(sm, message) : std::string("this swap does not use notes");
      break;
  }
  changed = refusal.empty() && progressOf(params) != before;
  return refusal;
}

// ── Counterparty lock ────────────────────────────────────────────────────

std::string NoteEscrowDriver::lockRefusal(const SwapParams& params) {
  if (params.role != SwapRole::ALICE || !usesNotes(params)) return "only the claimer of a note escrow locks";
  if (isZero(params.adaptorPoint)) return "T is not known";
  if (params.noteEscrow.refundHeight != params.xfgTimeoutHeight) return "the notes carry another refund height";
  NoteChainTip tip;
  if (!m_node.tip(tip)) return "the node does not answer";
  const std::string tipProblem = tipRefusal(tip);
  if (!tipProblem.empty()) return tipProblem;
  const FundingCheck funding = checkFunding(params);
  if (!funding.problem.empty()) return funding.problem;
  for (size_t i = 0; i < funding.outputs.size(); ++i) {
    const SwapNote& note = params.noteEscrow.notes[i].note;
    if (note.globalIndex != funding.outputs[i].globalIndex || note.outputIndex != funding.outputs[i].outputIndex)
      return "a note moved since it was signed";
  }
  if (compareRings(params.noteEscrow) != RingComparison::Same) return "the ring members are not confirmed unchanged";
  if (imagesState(params.noteEscrow) != SpentState::Unspent) return "a note key image is not known to be unspent";
  SwapParams scratch = params;
  NoteSwapSession claims = session(scratch);
  if (claims.groupCount() == 0) return "the claims do not assemble";
  for (size_t group = 0; group < claims.groupCount(); ++group) {
    CryptoNote::Transaction claimTx;
    if (!claims.spendTransaction(group, nullptr, claimTx)) return "the claims do not assemble";
  }
  const std::string timelocks = timelockRefusal(params, tip.height);
  if (!timelocks.empty()) return timelocks;
  return "";
}

bool NoteEscrowDriver::lockCounterparty(SwapStateMachine& sm) {
  const std::string swapId = sm.params().swapId;
  if (sm.currentState() != SwapState::ADAPTOR_PRESIGS_READY || !sm.params().ctrLockTxId.empty()) return false;
  if (sm.params().ctrLockAttempted) {
    m_logger(Logging::ERROR) << "Swap " << swapId
                             << ": an earlier counterparty lock has an unknown outcome; inspect that chain. It is not sent again";
    return false;
  }
  const std::string refusal = lockRefusal(sm.params());
  if (!refusal.empty()) {
    m_logger(Logging::WARNING) << "Swap " << swapId << " not locking: " << refusal;
    return false;
  }
  SwapStateMachine next = sm;
  next.params().ctrLockAttempted = true;
  if (!commit(sm, next)) return false;

  const ChainClientResult lock = m_counterparty.lock(sm.params());
  if (lock.success && !lock.txId.empty()) {
    const bool saved = saveMerged(sm, [&lock](SwapStateMachine& latest) {
      latest.params().ctrLockTxId = lock.txId;
      latest.params().ctrLockVout = lock.outputIndex;
      if (!lock.chainState.empty()) latest.params().chainState = lock.chainState;
      latest.transition(SwapState::ADAPTOR_CTR_LOCKED);
      return true;
    });
    if (!saved)
      m_logger(Logging::ERROR) << "Swap " << swapId << ": counterparty lock " << lock.txId << " output " << lock.outputIndex
                               << " state " << lock.chainState << " was sent but could not be saved";
    return saved;
  }
  if (lock.nothingSent)
    saveMerged(sm, [](SwapStateMachine& latest) {
      latest.params().ctrLockAttempted = false;
      return true;
    });
  m_logger(Logging::ERROR) << "Swap " << swapId << " counterparty lock "
                           << (lock.nothingSent ? "not sent: " : "outcome unknown: ") << lock.error;
  return false;
}

// ── Spending the notes ───────────────────────────────────────────────────

NoteSpendProgress NoteEscrowDriver::relaySaved(const std::string& txHex, const std::string& txId) {
  uint32_t confirmations = 0;
  const bool known = m_node.confirmations(txId, confirmations);
  if (known && confirmations >= SPEND_CONFIRMATIONS) return NoteSpendProgress::Confirmed;
  if (!known || confirmations == 0) m_node.relay(txHex);
  return NoteSpendProgress::Pending;
}

bool NoteEscrowDriver::claimIsConfirmed(const SwapParams& params) {
  if (params.noteEscrow.spends.empty()) {
    uint32_t confirmations = 0;
    return !params.escrowClaimTxId.empty() && m_node.confirmations(params.escrowClaimTxId, confirmations) &&
           confirmations >= SPEND_CONFIRMATIONS;
  }
  return std::all_of(params.noteEscrow.spends.begin(), params.noteEscrow.spends.end(), [this](const NoteSpend& spend) {
    uint32_t confirmations = 0;
    return m_node.confirmations(spend.txId, confirmations) && confirmations >= SPEND_CONFIRMATIONS;
  });
}

bool NoteEscrowDriver::buildSpends(SwapParams params, uint32_t tipHeight, std::vector<NoteSpend>& spends) {
  NoteSwapSession signer = session(params);
  spends.assign(signer.groupCount(), NoteSpend());
  const bool spreads = params.role == SwapRole::ALICE && !nearRefundHeight(params, tipHeight);
  for (size_t group = 0; group < spends.size(); ++group) {
    CryptoNote::Transaction tx;
    if (!signer.spendTransaction(group, &params.adaptorSecret, tx) ||
        !serializeWithId(tx, spends[group].txHex, spends[group].txId))
      return false;
    if (spreads && group < signer.claimCount())
      spends[group].sendHeight = tipHeight + Crypto::rand<uint32_t>() % (CLAIM_SPREAD_BLOCKS + 1);
  }
  return !spends.empty();
}

// The last spend is the swap fee. The claimer sends it once the node knows every claim. The funder
// sends it at once, and sends the claims only when the claimer has left them too late.
NoteSpendProgress NoteEscrowDriver::relaySpends(const SwapParams& params, uint32_t tipHeight) {
  const std::vector<NoteSpend>& spends = params.noteEscrow.spends;
  const bool urgent = nearRefundHeight(params, tipHeight);
  const bool sendsClaims = params.role == SwapRole::ALICE || urgent;
  bool confirmed = true;
  bool claimsOut = true;
  for (size_t index : shuffledIndexes(spends.size() - 1)) {
    const NoteSpend& claim = spends[index];
    uint32_t confirmations = 0;
    const bool known = m_node.confirmations(claim.txId, confirmations);
    if (known && confirmations >= SPEND_CONFIRMATIONS) continue;
    confirmed = false;
    bool sent = false;
    if ((!known || confirmations == 0) && sendsClaims && (urgent || tipHeight >= claim.sendHeight))
      sent = m_node.relay(claim.txHex);
    claimsOut = claimsOut && (known || sent);
  }
  const NoteSpend& fee = spends.back();
  if (params.role == SwapRole::BOB || claimsOut) {
    if (relaySaved(fee.txHex, fee.txId) != NoteSpendProgress::Confirmed) confirmed = false;
  }
  return confirmed ? NoteSpendProgress::Confirmed : NoteSpendProgress::Pending;
}

NoteSpendProgress NoteEscrowDriver::claim(SwapStateMachine& sm) {
  // A record from before the per-note claims holds its one claim here.
  if (!sm.params().escrowClaimTxHex.empty()) return relaySaved(sm.params().escrowClaimTxHex, sm.params().escrowClaimTxId);
  // A completed signature shows t, so the funder signs nothing before their own claim is buried.
  if (sm.params().role == SwapRole::BOB && !m_counterparty.claimConfirmed(sm.params())) return NoteSpendProgress::Pending;
  NoteChainTip tip;
  if (!m_node.tip(tip)) return NoteSpendProgress::Pending;
  if (sm.params().noteEscrow.spends.empty()) {
    const SwapParams& params = sm.params();
    std::vector<NoteSpend> spends;
    if (!usesNotes(params) || refundStarted(params) || !opens(params.adaptorSecret, params.adaptorPoint) ||
        !buildSpends(params, tip.height, spends)) {
      m_logger(Logging::ERROR) << "Swap " << params.swapId << ": the claims cannot be completed";
      return NoteSpendProgress::Refused;
    }
    const Crypto::SecretKey adaptorSecret = params.adaptorSecret;
    const bool saved = saveMerged(sm, [&spends, &adaptorSecret](SwapStateMachine& latest) {
      SwapParams& stored = latest.params();
      if (refundStarted(stored) || claimSigned(stored)) return false;
      stored.adaptorSecret = adaptorSecret;
      stored.noteEscrow.spends = spends;
      return true;
    });
    if (!saved) return NoteSpendProgress::Refused;
  }
  return relaySpends(sm.params(), tip.height);
}

std::string NoteEscrowDriver::refundHold(const SwapParams& params, bool counterpartyClaimLost) {
  if (!counterpartyClaimMayBeOut(params)) return "";
  if (!counterpartyClaimLost) return "our counterparty claim may be on its chain";
  uint64_t counterpartyHeight = 0;
  if (!m_counterparty.height(params.pair, counterpartyHeight)) return "the counterparty chain height is unavailable";
  if (counterpartyHeight <= params.ctrTimeoutBlock ||
      counterpartyHeight - params.ctrTimeoutBlock <= counterpartyConfirmations(params))
    return "the counterparty timeout is not buried yet";
  if (!m_counterparty.claimHasNoConfirmation(params)) return "our counterparty claim is not shown to be unconfirmed";
  return "";
}

// Refunds every note that is still unspent. A saved refund is replaced only when a claim has taken
// one of its notes, and the refund is complete only when no note is left unspent.
NoteSpendProgress NoteEscrowDriver::refund(SwapStateMachine& sm, bool counterpartyClaimLost) {
  const auto refuse = [&](const std::string& reason) {
    m_logger(Logging::WARNING) << "Swap " << sm.params().swapId << " not refunded: " << reason;
    return NoteSpendProgress::Refused;
  };
  std::vector<size_t> unspent;
  const std::string replacedTxId = sm.params().escrowRefundTxId;
  const bool replaces = refundStarted(sm.params());
  if (replaces) {
    const NoteSpendProgress progress = relaySaved(sm.params().escrowRefundTxHex, replacedTxId);
    if (!findUnspentNotes(sm.params().noteEscrow, unspent)) return NoteSpendProgress::Pending;
    if (unspent.empty()) return progress;
    if (!savedRefundIsOvertaken(sm.params(), unspent)) return NoteSpendProgress::Pending;
  }
  SwapParams params = sm.params();
  NoteChainTip tip;
  if (params.role != SwapRole::BOB || !usesNotes(params) || isZero(params.noteEscrow.fundingTxHash))
    return refuse("we hold no funded notes");
  if (!m_node.tip(tip) || tip.height < params.noteEscrow.refundHeight)
    return refuse("the refund opens at height " + std::to_string(params.noteEscrow.refundHeight));
  if (claimSigned(params)) return refuse("the claim to the peer was already signed");
  const std::string hold = refundHold(params, counterpartyClaimLost || replaces);
  if (!hold.empty()) return refuse(hold);
  if (!findUnspentNotes(params.noteEscrow, unspent)) return refuse("a note key image is not known to be spent or unspent");
  if (unspent.empty()) return refuse("every note is already spent");
  for (size_t i = 0; i < params.noteEscrow.notes.size(); ++i)
    params.noteEscrow.notes[i].claimed = std::find(unspent.begin(), unspent.end(), i) == unspent.end();
  std::string ownAddress;
  CryptoNote::AccountPublicAddress refundAddress;
  CryptoNote::Transaction tx;
  if (!m_wallet.address(ownAddress) || !m_host.parseAddress(ownAddress, refundAddress) ||
      !session(params).refundTransaction(refundAddress, feeRule(), tx) ||
      !serializeWithId(tx, params.escrowRefundTxHex, params.escrowRefundTxId))
    return refuse("the refund transaction does not build");
  const bool claimWasOut = counterpartyClaimMayBeOut(params);
  const bool saved = saveMerged(sm, [&params, &replacedTxId, claimWasOut](SwapStateMachine& latest) {
    SwapParams& stored = latest.params();
    const bool claimWentOut = !claimWasOut && counterpartyClaimMayBeOut(stored);
    if (claimWentOut || stored.escrowRefundTxId != replacedTxId || claimSigned(stored)) return false;
    stored.escrowRefundTxHex = params.escrowRefundTxHex;
    stored.escrowRefundTxId = params.escrowRefundTxId;
    return true;
  });
  if (!saved) return refuse("the refund could not be saved");
  return relaySaved(sm.params().escrowRefundTxHex, sm.params().escrowRefundTxId);
}

}  // namespace XfgSwap
