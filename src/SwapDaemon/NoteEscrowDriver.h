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

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "Logging/LoggerRef.h"
#include "SwapDaemon/ChainClientResult.h"
#include "SwapDaemon/FuegoRpcClient.h"
#include "SwapDaemon/NoteSwapSession.h"
#include "SwapDaemon/SwapStateMachine.h"

namespace XfgSwap {

struct NoteChainTip {
  uint32_t height = 0;
  uint8_t majorVersion = 0;
  uint64_t blockTime = 0;
};

class NoteEscrowNode {
public:
  virtual ~NoteEscrowNode() = default;
  virtual bool tip(NoteChainTip& tip) = 0;
  virtual NodeLookup transaction(const std::string& txHashHex, TransactionLookup& found) = 0;
  virtual bool confirmations(const std::string& txHashHex, uint32_t& confirmations) = 0;
  virtual bool globalIndexes(const std::string& txHashHex, std::vector<uint64_t>& indexes) = 0;
  virtual bool randomOutputs(uint64_t amount, uint64_t count, std::vector<RandomOutputEntry>& entries) = 0;
  virtual bool outputsAt(uint64_t amount, const std::vector<uint64_t>& indexes,
                         std::vector<RandomOutputEntry>& entries) = 0;
  virtual SpentState imageState(const Crypto::KeyImage& image) = 0;
  virtual bool relay(const std::string& txHex) = 0;
};

class NoteEscrowWallet {
public:
  virtual ~NoteEscrowWallet() = default;
  virtual bool spendableBalance(uint64_t& atomic) = 0;
  virtual bool fundNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t mixin,
                         std::string& txHashHex) = 0;
  virtual bool confirmedOutgoing(std::vector<FuegoRpcWire::WalletTransferRef>& transfers) = 0;
  virtual bool address(std::string& text) = 0;
};

class NoteEscrowCounterparty {
public:
  virtual ~NoteEscrowCounterparty() = default;
  virtual bool height(SwapPair pair, uint64_t& height) = 0;
  virtual ChainClientResult lock(const SwapParams& params) = 0;
  // True only when the chain answers and shows no confirmation of our claim and no revealed secret.
  virtual bool claimHasNoConfirmation(const SwapParams& params) = 0;
  // True only when our claim has the confirmation count the swap asks for.
  virtual bool claimConfirmed(const SwapParams& params) = 0;
};

class NoteEscrowHost {
public:
  virtual ~NoteEscrowHost() = default;
  // Fails when the stored record changed since `sm` was loaded.
  virtual bool save(const SwapStateMachine& sm) = 0;
  // Applies `change` to the stored record with no other writer in between, then returns that record
  // in `sm`. Fails when `change` refuses.
  virtual bool update(SwapStateMachine& sm, const std::function<bool(SwapStateMachine&)>& change) = 0;
  // Signs with the swap key and delivers; a lost message is sent again on the next tick.
  virtual void send(const SwapParams& params, PeerMessage message) = 0;
  virtual bool parseAddress(const std::string& text, CryptoNote::AccountPublicAddress& address) = 0;
  virtual uint64_t minimumFee(size_t outputCount) = 0;
  // Why the host will not start funding now, or "".
  virtual std::string fundingRefusal(const SwapParams& params) = 0;
};

enum class NoteSpendProgress { Refused, Pending, Confirmed };

// Runs a note-split escrow for either party. Each step changes a copy of the swap, saves it,
// and only then sends; whatever the peer still lacks is rebuilt from the saved record, so a
// crash can lose a message but not repeat a funding call or a signature.
class NoteEscrowDriver {
public:
  NoteEscrowDriver(NoteEscrowNode& node, NoteEscrowWallet& wallet, NoteEscrowCounterparty& counterparty,
                   NoteEscrowHost& host, Logging::ILogger& logger);

  static bool usesNotes(const SwapParams& params);
  // A swap whose XFG side has not been funded in any earlier format.
  static bool canStartWithNotes(const SwapParams& params);
  // Alice may claim before the counterparty confirmations once the refund is this close.
  static bool claimIsUrgent(const SwapParams& params, uint32_t currentHeight);

  void tick(SwapStateMachine& sm);

  // Runs under the database lock: calls nothing that blocks and nothing that saves. Returns ""
  // when the message is accepted; `changed` is false when the record already held it.
  std::string handleMessage(SwapStateMachine& sm, const PeerMessage& message, bool& changed);

  // Alice: every condition for locking the counterparty coin, or the first one that fails.
  std::string lockRefusal(const SwapParams& params);
  bool lockCounterparty(SwapStateMachine& sm);

  NoteSpendProgress claim(SwapStateMachine& sm);
  bool claimIsConfirmed(const SwapParams& params);
  NoteSpendProgress refund(SwapStateMachine& sm, bool counterpartyClaimLost);
  // Bob: gives up on a funding attempt that left no trace for FUNDING_ATTEMPT_EXPIRY_BLOCKS.
  bool abandonFunding(SwapStateMachine& sm);

private:
  struct FundingCheck {
    std::string problem;
    std::vector<NoteFundingOutput> outputs;
  };
  struct HeightSnapshot {
    uint32_t xfgHeight = 0;
    uint64_t counterpartyHeight = 0;
    std::chrono::steady_clock::time_point takenAt;
  };
  enum class RingComparison { Same, Different, Unknown };
  enum class FundingSearch { Found, Nothing, Unknown };

  NoteSwapSession session(SwapParams& params) const;
  MinimumFee feeRule() const;
  bool commit(SwapStateMachine& sm, SwapStateMachine& next);
  template <typename Change>
  bool saveMerged(SwapStateMachine& sm, Change&& change);

  void observeHeights(const SwapParams& params);
  std::string acceptTerms(SwapStateMachine& sm, const MsgNoteTerms& terms);
  std::string acceptFundingNotice(SwapParams& params, const MsgEscrowFunded& notice);
  std::string acceptSigningMessage(SwapStateMachine& sm, const PeerMessage& message);

  bool agreeOnNotes(SwapStateMachine& next);
  bool planNotes(SwapParams& params);
  void fundOnce(SwapStateMachine& sm);
  std::string fundingRefusal(const SwapParams& params, const NoteChainTip& tip);
  std::string timelockRefusal(const SwapParams& params, uint32_t xfgHeight);
  FundingSearch findFunding(const SwapParams& params, bool wholeHistory, Crypto::Hash& found);
  bool recordFundingHash(SwapStateMachine& sm, const Crypto::Hash& hash);

  FundingCheck checkFunding(const SwapParams& params);
  bool settleFunding(SwapStateMachine& next);
  bool advanceSigning(SwapStateMachine& next);
  bool adoptFundingIndexes(SwapParams& params, const FundingCheck& funding, bool& changed);
  bool proposeRingsIfNeeded(SwapParams& params, bool& changed);
  bool chooseDecoys(uint64_t amount, const std::vector<Crypto::PublicKey>& excluded,
                    std::vector<RandomOutputEntry>& decoys);
  bool buildRing(const NoteEscrowRecord& record, const SwapNote& note, SwapNoteRingMembers& ring);
  RingComparison compareRings(const NoteEscrowRecord& record);
  SpentState imagesState(const NoteEscrowRecord& record);
  bool findUnspentNotes(const NoteEscrowRecord& record, std::vector<size_t>& unspent);
  std::vector<PeerMessage> messagesOwed(const SwapParams& params) const;
  void sendOwed(const SwapParams& params);

  NoteSpendProgress relaySaved(const std::string& txHex, const std::string& txId);
  NoteSpendProgress relaySpends(const SwapParams& params, uint32_t tipHeight);
  bool buildSpends(SwapParams params, uint32_t tipHeight, std::vector<NoteSpend>& spends);
  std::string refundHold(const SwapParams& params, bool counterpartyClaimLost);

  NoteEscrowNode& m_node;
  NoteEscrowWallet& m_wallet;
  NoteEscrowCounterparty& m_counterparty;
  NoteEscrowHost& m_host;
  Logging::LoggerRef m_logger;
  std::mutex m_heightsMutex;
  std::map<SwapPair, HeightSnapshot> m_heights;
};

}  // namespace XfgSwap
