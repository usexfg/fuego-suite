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

#include "SwapDaemon/NoteEscrowPorts.h"

#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
#include "SwapDaemon/SwapTxBuilder.h"

namespace XfgSwap {

NoteEscrowPorts::NoteEscrowPorts(FuegoRpcClient& rpc, const ChainRegistry& chains, SwapDatabase& records,
                                 Deliver deliver, FundingRefusal fundingRefusal)
    : m_rpc(rpc), m_chains(chains), m_records(records), m_deliver(std::move(deliver)),
      m_fundingRefusal(std::move(fundingRefusal)) {}

bool NoteEscrowPorts::tip(NoteChainTip& tip) {
  NodeInfo info;
  if (!m_rpc.getInfo(info)) return false;
  tip.height = info.height;
  tip.majorVersion = info.blockMajorVersion;
  tip.blockTime = info.topBlockTime;
  return true;
}

NodeLookup NoteEscrowPorts::transaction(const std::string& txHashHex, TransactionLookup& found) {
  return m_rpc.lookupTransaction(txHashHex, found);
}

bool NoteEscrowPorts::confirmations(const std::string& txHashHex, uint32_t& confirmations) {
  return m_rpc.getTransactionConfirmations(txHashHex, confirmations);
}

bool NoteEscrowPorts::globalIndexes(const std::string& txHashHex, std::vector<uint64_t>& indexes) {
  return m_rpc.getTransactionGlobalIndexes(txHashHex, indexes);
}

bool NoteEscrowPorts::randomOutputs(uint64_t amount, uint64_t count, std::vector<RandomOutputEntry>& entries) {
  return m_rpc.getRandomOutputs(amount, count, entries);
}

bool NoteEscrowPorts::outputsAt(uint64_t amount, const std::vector<uint64_t>& indexes,
                                std::vector<RandomOutputEntry>& entries) {
  return m_rpc.getOutputsAt(amount, indexes, entries);
}

SpentState NoteEscrowPorts::imageState(const Crypto::KeyImage& image) { return m_rpc.keyImageSpentState(image); }

bool NoteEscrowPorts::relay(const std::string& txHex) { return m_rpc.sendRawTransaction(txHex); }

bool NoteEscrowPorts::spendableBalance(uint64_t& atomic) { return m_rpc.getSpendableBalance(atomic); }

bool NoteEscrowPorts::fundNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t mixin,
                                std::string& txHashHex) {
  TransferResult result;
  if (!m_rpc.fundSwapNotes(notes, mixin, result)) return false;
  txHashHex = result.txHash;
  return true;
}

bool NoteEscrowPorts::confirmedOutgoing(std::vector<FuegoRpcWire::WalletTransferRef>& transfers) {
  return m_rpc.getConfirmedOutgoingTransfers(transfers);
}

bool NoteEscrowPorts::address(std::string& text) { return m_rpc.getWalletAddress(text); }

bool NoteEscrowPorts::height(SwapPair pair, uint64_t& height) {
  IChainClient* client = m_chains.getClient(pair);
  return client && client->getCurrentHeight(height);
}

ChainClientResult NoteEscrowPorts::lock(const SwapParams& params) {
  IChainClient* client = m_chains.getClient(params.pair);
  if (client) return client->lock(params);
  ChainClientResult absent;
  absent.nothingSent = true;
  absent.error = "the counterparty chain is not configured";
  return absent;
}

bool NoteEscrowPorts::claimConfirmed(const SwapParams& params) {
  IChainClient* client = m_chains.getClient(params.pair);
  if (!client || params.ctrClaimTxId.empty()) return false;
  ChainClientResult claim;
  client->getTransactionDetails(params.ctrClaimTxId, claim);
  const uint32_t required = params.requiredConfirmations ? params.requiredConfirmations : 6;
  return claim.success && claim.confirmed && claim.confirmations >= required &&
         (!params.useSpvVerification || claim.spvVerified);
}

bool NoteEscrowPorts::claimHasNoConfirmation(const SwapParams& params) {
  IChainClient* client = m_chains.getClient(params.pair);
  uint64_t height = 0;
  if (!client || !client->getCurrentHeight(height)) return false;
  if (client->hasConfirmedClaim(params) || !client->tryExtractClaimedSecret(params).empty()) return false;
  if (!params.ctrClaimTxId.empty()) {
    ChainClientResult claim;
    client->getTransactionDetails(params.ctrClaimTxId, claim);
    if (claim.success && (claim.confirmed || claim.confirmations != 0)) return false;
  }
  return client->getCurrentHeight(height);
}

bool NoteEscrowPorts::save(const SwapStateMachine& sm) { return m_records.saveSwap(sm); }

bool NoteEscrowPorts::update(SwapStateMachine& sm, const std::function<bool(SwapStateMachine&)>& change) {
  const std::string swapId = sm.params().swapId;
  return m_records.updateSwap(swapId, change) && m_records.loadSwap(swapId, sm);
}

void NoteEscrowPorts::send(const SwapParams& params, PeerMessage message) {
  if (signPeerMessage(message, params.ourSwapPubKey, params.ourSwapSecKey)) m_deliver(message);
}

bool NoteEscrowPorts::parseAddress(const std::string& text, CryptoNote::AccountPublicAddress& address) {
  uint64_t prefix = 0;
  return CryptoNote::parseAccountAddressString(prefix, address, text);
}

uint64_t NoteEscrowPorts::minimumFee(size_t outputCount) { return SwapTxBuilder::minimumFee(outputCount); }

std::string NoteEscrowPorts::fundingRefusal(const SwapParams& params) { return m_fundingRefusal(params); }

}  // namespace XfgSwap
