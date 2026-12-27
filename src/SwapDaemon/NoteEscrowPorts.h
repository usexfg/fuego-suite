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

#include "SwapDaemon/ChainRegistry.h"
#include "SwapDaemon/NoteEscrowDriver.h"
#include "SwapDaemon/SwapDatabase.h"

namespace XfgSwap {

// Connects the note escrow driver to fuegod, the wallet, the counterparty chains and the swap records.
class NoteEscrowPorts : public NoteEscrowNode,
                        public NoteEscrowWallet,
                        public NoteEscrowCounterparty,
                        public NoteEscrowHost {
public:
  using Deliver = std::function<void(const PeerMessage&)>;
  using FundingRefusal = std::function<std::string(const SwapParams&)>;

  NoteEscrowPorts(FuegoRpcClient& rpc, const ChainRegistry& chains, SwapDatabase& records, Deliver deliver,
                  FundingRefusal fundingRefusal);

  bool tip(NoteChainTip& tip) override;
  NodeLookup transaction(const std::string& txHashHex, TransactionLookup& found) override;
  bool confirmations(const std::string& txHashHex, uint32_t& confirmations) override;
  bool globalIndexes(const std::string& txHashHex, std::vector<uint64_t>& indexes) override;
  bool randomOutputs(uint64_t amount, uint64_t count, std::vector<RandomOutputEntry>& entries) override;
  bool outputsAt(uint64_t amount, const std::vector<uint64_t>& indexes, std::vector<RandomOutputEntry>& entries) override;
  SpentState imageState(const Crypto::KeyImage& image) override;
  bool relay(const std::string& txHex) override;

  bool spendableBalance(uint64_t& atomic) override;
  bool fundNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t mixin, std::string& txHashHex) override;
  bool confirmedOutgoing(std::vector<FuegoRpcWire::WalletTransferRef>& transfers) override;
  bool address(std::string& text) override;

  bool height(SwapPair pair, uint64_t& height) override;
  ChainClientResult lock(const SwapParams& params) override;
  bool claimHasNoConfirmation(const SwapParams& params) override;
  bool claimConfirmed(const SwapParams& params) override;

  bool save(const SwapStateMachine& sm) override;
  bool update(SwapStateMachine& sm, const std::function<bool(SwapStateMachine&)>& change) override;
  void send(const SwapParams& params, PeerMessage message) override;
  bool parseAddress(const std::string& text, CryptoNote::AccountPublicAddress& address) override;
  uint64_t minimumFee(size_t outputCount) override;
  std::string fundingRefusal(const SwapParams& params) override;

private:
  FuegoRpcClient& m_rpc;
  const ChainRegistry& m_chains;
  SwapDatabase& m_records;
  Deliver m_deliver;
  FundingRefusal m_fundingRefusal;
};

}  // namespace XfgSwap
