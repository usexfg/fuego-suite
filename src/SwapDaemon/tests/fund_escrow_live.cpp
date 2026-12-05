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

// Live driver for scripts/testnet-escrow-funding.sh: runs SwapDaemon::fundEscrow against a
// running testnet node and a fire_wallet RPC, claims the escrow to prove the node indexed it, then
// funds a second escrow with a short timeout and refunds it through the daemon once the timeout
// has passed. Claim and refund both pay the funding wallet, and the driver waits for that wallet
// to list each spend and to own its outputs. The counterparty chain is not involved.
//
//   fund_escrow_live <node-port> <wallet-rpc-port> <spend-secret-hex> <view-secret-hex> <rpc-user> <rpc-password>

#include "SwapDaemon/FuegoRpcClient.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapFunding.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "SwapDaemon/SwapTypes.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Logging/ConsoleLogger.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <thread>

namespace XfgSwap {
struct SwapDaemonTestAccess {
  static bool fundEscrow(SwapDaemon& daemon, SwapParams& params) {
    return daemon.fundEscrow(params, [&daemon, &params] { return daemon.database().saveSwap(SwapStateMachine(params)); });
  }
  static bool refund(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.broadcastEscrowRefundDirect(sm); }
};
}  // namespace XfgSwap

using namespace XfgSwap;

static int fail(const std::string& why) {
  std::printf("LIVE FAIL: %s\n", why.c_str());
  return 1;
}

struct WalletView {
  FuegoRpcClient& node;
  const Crypto::SecretKey& spendSecret;
  const Crypto::PublicKey& spendPublic;
  const Crypto::SecretKey& viewSecret;
};

bool waitUntilNodeHeightIs(FuegoRpcClient& node, uint32_t height) {
  for (int attempt = 0; attempt < 600; ++attempt) {
    uint32_t current = 0;
    if (node.getHeight(current) && current >= height) return true;
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  return false;
}

// The daemon locks the counterparty coin only once the escrow is this deep; the claim follows the same depth.
bool waitForConfirmationDepth(FuegoRpcClient& node, const Crypto::Hash& txHash, uint32_t depth) {
  for (int attempt = 0; attempt < 300; ++attempt) {
    uint32_t confirmations = 0;
    if (node.getTransactionConfirmations(Common::podToHex(txHash), confirmations) && confirmations >= depth) return true;
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
  return false;
}

bool waitForConfirmation(FuegoRpcClient& node, const Crypto::Hash& txHash) {
  for (int attempt = 0; attempt < 120; ++attempt) {
    uint32_t confirmations = 0;
    if (node.getTransactionConfirmations(Common::podToHex(txHash), confirmations) && confirmations > 0) return true;
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
  return false;
}

bool walletListsTransfer(FuegoRpcClient& node, const Crypto::Hash& txHash) {
  std::vector<FuegoRpcWire::WalletTransferRef> transfers;
  if (!node.getWalletTransfers(transfers)) return false;
  const std::string wanted = Common::podToHex(txHash);
  return std::any_of(transfers.begin(), transfers.end(),
                     [&wanted](const FuegoRpcWire::WalletTransferRef& transfer) { return transfer.txHashHex == wanted; });
}

bool waitForWalletToOwnOutputsOf(const WalletView& wallet, const Crypto::Hash& txHash, uint64_t expectedTotal,
                                 size_t& outputCount) {
  for (int attempt = 0; attempt < 180; ++attempt) {
    std::vector<WalletOutput> outputs;
    std::string error;
    if (SwapFunding::collectSpendableOutputs(wallet.node, wallet.spendSecret, wallet.spendPublic, wallet.viewSecret,
                                             static_cast<uint64_t>(std::time(nullptr)), outputs, error)) {
      uint64_t total = 0;
      outputCount = 0;
      for (const WalletOutput& output : outputs) {
        if (std::memcmp(&output.txHash, &txHash, sizeof(txHash)) != 0) continue;
        total += output.amount;
        ++outputCount;
      }
      if (total >= expectedTotal) return true;
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
  return false;
}

uint64_t paidOutsOf(FuegoRpcClient& node, const Crypto::Hash& txHash) {
  CryptoNote::Transaction tx;
  if (!node.getTransaction(Common::podToHex(txHash), tx)) return 0;
  return CryptoNote::get_outs_money_amount(tx);
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc != 7) return fail("usage: fund_escrow_live <node-port> <wallet-rpc-port> <spend-secret> <view-secret> <rpc-user> <rpc-password>");
  const uint16_t nodePort = static_cast<uint16_t>(std::atoi(argv[1]));
  const uint16_t walletPort = static_cast<uint16_t>(std::atoi(argv[2]));

  Crypto::SecretKey spendSecret, viewSecret;
  Crypto::PublicKey spendPublic;
  if (!Common::podFromHex(argv[3], spendSecret) || !Common::podFromHex(argv[4], viewSecret) ||
      !Crypto::secret_key_to_public_key(spendSecret, spendPublic)) {
    return fail("bad key hex");
  }

  FuegoRpcClient probe("127.0.0.1", nodePort);
  probe.setWalletRpc("127.0.0.1", walletPort);
  probe.setWalletAuth(argv[5], argv[6]);
  std::vector<WalletOutput> outputs;
  std::string error;
  if (!SwapFunding::collectSpendableOutputs(probe, spendSecret, spendPublic, viewSecret,
                                            static_cast<uint64_t>(std::time(nullptr)), outputs, error)) {
    return fail("collectSpendableOutputs: " + error);
  }
  std::sort(outputs.begin(), outputs.end(), [](const WalletOutput& a, const WalletOutput& b) { return a.amount > b.amount; });
  std::printf("spendable outputs: %zu, largest %llu, second %llu\n", outputs.size(),
              outputs.empty() ? 0ULL : static_cast<unsigned long long>(outputs[0].amount),
              outputs.size() < 2 ? 0ULL : static_cast<unsigned long long>(outputs[1].amount));
  const uint64_t fee = SwapTxBuilder::MIN_FEE;
  const uint64_t minimumChange = 1234567;
  if (outputs.size() < 3 || outputs[1].amount <= fee + minimumChange) return fail("wallet has too few outputs for a multi-input escrow");
  const uint64_t budget = outputs[0].amount + outputs[1].amount - fee - minimumChange;
  // The escrow amount is the largest dust-free amount (a multiple of SWAP_AMOUNT_GRANULARITY) whose
  // amount plus side fee fits the two largest outputs; the change takes the rest.
  uint64_t escrowAmount = budget / 101 * 100 / SWAP_AMOUNT_GRANULARITY * SWAP_AMOUNT_GRANULARITY;
  while (escrowAmount > 0 && escrowAmount + CryptoNote::swapSideFee(escrowAmount, true) > budget) escrowAmount -= SWAP_AMOUNT_GRANULARITY;
  if (escrowAmount <= outputs[0].amount) return fail("the dust-free escrow amount fits in the largest output alone");
  if (!isDustFreeSwapAmount(escrowAmount)) return fail("escrow amount is not dust-free");
  const uint64_t fundingSideFee = CryptoNote::swapSideFee(escrowAmount, true);
  std::printf("escrow amount %llu, funder side fee %llu, needs both of the two largest outputs\n",
              static_cast<unsigned long long>(escrowAmount), static_cast<unsigned long long>(fundingSideFee));

  ChainClientConfig config;
  config.xfgWalletRpcHost = "127.0.0.1";
  config.xfgWalletRpcPort = walletPort;
  config.xfgViewKeyHex = argv[4];
  config.xfgWalletRpcUser = argv[5];
  config.xfgWalletRpcPass = argv[6];
  const std::filesystem::path dataDir = std::filesystem::temp_directory_path() / ("fund-escrow-live-" + std::to_string(std::time(nullptr)));
  Logging::ConsoleLogger logger(Logging::INFO);
  SwapDaemon daemon("127.0.0.1", nodePort, dataDir.string(), logger, config, "testnet", "testnet");
  daemon.setMakerKeys(spendSecret, spendPublic);

  Crypto::PublicKey claimPublic;
  Crypto::SecretKey claimSecret;
  Crypto::generate_keys(claimPublic, claimSecret);
  Crypto::PublicKey refundPublic, adaptorPoint, peerSwapPublic;
  Crypto::SecretKey refundSecret, ignored;
  Crypto::generate_keys(refundPublic, refundSecret);
  Crypto::generate_keys(adaptorPoint, ignored);
  Crypto::generate_keys(peerSwapPublic, ignored);
  PayoutAddress walletAddress;
  walletAddress.spendKey = spendPublic;
  if (!Crypto::secret_key_to_public_key(viewSecret, walletAddress.viewKey)) return fail("view key");

  NodeInfo info;
  if (!probe.getInfo(info)) return fail("getinfo");
  SwapParams params{};
  params.swapId = "live-fund-1";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.xfgAmount = escrowAmount;
  params.ctrAmount = 100000;
  params.escrowPubKey = claimPublic;
  params.ourSwapPubKey = refundPublic;
  params.ourSwapSecKey = refundSecret;
  params.peerSwapPubKey = peerSwapPublic;
  params.claimPayout = walletAddress;
  params.adaptorPoint = adaptorPoint;
  params.xfgTimeoutHeight = info.height + 500;

  if (!SwapDaemonTestAccess::fundEscrow(daemon, params)) return fail("fundEscrow returned false");
  const std::string fundingHash = Common::podToHex(params.escrowTxHash);
  std::printf("funding tx %s\n", fundingHash.c_str());

  CryptoNote::Transaction funding;
  if (!probe.getTransaction(fundingHash, funding)) return fail("funding tx not retrievable");
  uint64_t inputTotal = 0, outputTotal = 0;
  for (const auto& input : funding.inputs) inputTotal += boost::get<CryptoNote::KeyInput>(input).amount;
  for (const auto& output : funding.outputs) outputTotal += output.amount;
  std::printf("inputs %zu, outputs %zu, fee paid %llu\n", funding.inputs.size(), funding.outputs.size(),
              static_cast<unsigned long long>(inputTotal - outputTotal));
  if (funding.inputs.size() < 2) return fail("funding tx has fewer than two inputs");
  if (funding.outputs[0].target.type() != typeid(CryptoNote::TransactionOutputSwapEscrow) ||
      funding.outputs[0].amount != escrowAmount) {
    return fail("output 0 is not the exact escrow");
  }
  // Change is split into digit outputs; what is below the dust threshold folds into the fee.
  const uint64_t change = inputTotal - escrowAmount - fundingSideFee - fee;
  const uint64_t foldedChangeDust = change % CryptoNote::parameters::DEFAULT_DUST_THRESHOLD;
  if (inputTotal - outputTotal != fundingSideFee + fee + foldedChangeDust) {
    return fail("surplus is not side fee plus MIN_FEE plus the folded dust");
  }

  CryptoNote::Transaction claim;
  Crypto::Hash prefixHash;
  if (!SwapTxBuilder::buildClaimTx(params, true, claim, prefixHash)) return fail("claim build");
  if (CryptoNote::get_outs_money_amount(claim) != escrowAmount - fundingSideFee) {
    return fail("claim outputs do not add up to the escrow amount minus the side fee");
  }
  std::printf("claim pays %llu of %llu in %zu outputs (side fee %llu stays as surplus)\n",
              static_cast<unsigned long long>(CryptoNote::get_outs_money_amount(claim)),
              static_cast<unsigned long long>(escrowAmount), claim.outputs.size(),
              static_cast<unsigned long long>(fundingSideFee));
  Crypto::Signature signature;
  Crypto::generate_signature(prefixHash, claimPublic, claimSecret, signature);
  claim.signatures.push_back({signature});
  if (!waitForConfirmationDepth(probe, params.escrowTxHash, XFG_ESCROW_LOCK_CONFIRMATIONS)) {
    return fail("escrow funding never reached the confirmation depth the daemon requires before locking");
  }
  std::printf("escrow funding is %u confirmations deep\n", static_cast<unsigned>(XFG_ESCROW_LOCK_CONFIRMATIONS));
  if (!probe.sendRawTransaction(SwapTxBuilder::serializeToHex(claim))) return fail("node refused the claim of the funded escrow");
  Crypto::Hash claimHash;
  CryptoNote::getObjectHash(claim, claimHash);
  std::printf("claim tx %s accepted by the node\n", Common::podToHex(claimHash).c_str());
  if (!waitForConfirmation(probe, claimHash)) return fail("claim not mined");
  std::printf("claim confirmed\n");

  const WalletView wallet{probe, spendSecret, spendPublic, viewSecret};
  size_t claimOutputsOwned = 0;
  const uint64_t claimPaid = paidOutsOf(probe, claimHash);
  if (!walletListsTransfer(probe, claimHash)) {
    std::this_thread::sleep_for(std::chrono::seconds(10));
    if (!walletListsTransfer(probe, claimHash)) return fail("the wallet never listed the claim tx");
  }
  if (!waitForWalletToOwnOutputsOf(wallet, claimHash, claimPaid - CryptoNote::parameters::DEFAULT_DUST_THRESHOLD, claimOutputsOwned)) {
    return fail("the wallet does not own the claim outputs");
  }
  std::printf("claim reached the wallet: %zu spendable outputs of tx %s\n", claimOutputsOwned, Common::podToHex(claimHash).c_str());

  // Refund path: a second escrow that nobody claims, refunded by the daemon after its timeout.
  NodeInfo beforeRefundFunding;
  if (!probe.getInfo(beforeRefundFunding)) return fail("getinfo");
  const uint64_t refundEscrowAmount = 450000000;
  const uint64_t refundFundingSideFee = CryptoNote::swapSideFee(refundEscrowAmount, true);
  SwapParams refundParams = params;
  refundParams.swapId = "live-refund-1";
  refundParams.xfgAmount = refundEscrowAmount;
  std::memset(&refundParams.escrowTxHash, 0, sizeof(refundParams.escrowTxHash));
  refundParams.escrowFundingTxHex.clear();
  refundParams.xfgTimeoutHeight = beforeRefundFunding.height + 12;
  if (!SwapDaemonTestAccess::fundEscrow(daemon, refundParams)) return fail("fundEscrow for the refund escrow returned false");
  const std::string refundFundingHash = Common::podToHex(refundParams.escrowTxHash);
  std::printf("refund escrow funding tx %s, timeout height %u\n", refundFundingHash.c_str(), refundParams.xfgTimeoutHeight);
  if (!waitForConfirmation(probe, refundParams.escrowTxHash)) return fail("refund escrow funding not mined");

  SwapStateMachine refundState;
  if (!daemon.database().loadSwap(refundParams.swapId, refundState) ||
      refundState.params().escrowFundingTxHex.empty()) {
    return fail("the refund swap was not persisted with its signed funding tx before broadcast");
  }
  std::printf("waiting for the chain to pass the refund timeout\n");
  if (!waitUntilNodeHeightIs(probe, refundParams.xfgTimeoutHeight + 1)) return fail("chain did not pass the refund timeout");
  if (!SwapDaemonTestAccess::refund(daemon, refundState)) return fail("the daemon did not broadcast the refund");
  Crypto::Hash refundHash;
  if (!Common::podFromHex(refundState.params().escrowRefundTxId, refundHash)) return fail("refund tx id not recorded");
  std::printf("refund tx %s accepted by the node\n", refundState.params().escrowRefundTxId.c_str());
  if (!waitForConfirmation(probe, refundHash)) return fail("refund not mined");
  std::printf("refund confirmed\n");

  size_t refundOutputsOwned = 0;
  const uint64_t refundPaid = paidOutsOf(probe, refundHash);
  if (refundPaid + CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE + CryptoNote::parameters::DEFAULT_DUST_THRESHOLD < refundEscrowAmount) {
    return fail("the refund pays less than the escrow minus the network fee and dust");
  }
  if (!walletListsTransfer(probe, refundHash)) {
    std::this_thread::sleep_for(std::chrono::seconds(10));
    if (!walletListsTransfer(probe, refundHash)) return fail("the wallet never listed the refund tx");
  }
  if (!waitForWalletToOwnOutputsOf(wallet, refundHash, refundPaid, refundOutputsOwned)) {
    return fail("the wallet does not own the refund outputs");
  }
  std::printf("refund reached the wallet: %zu spendable outputs totalling %llu of tx %s\n", refundOutputsOwned,
              static_cast<unsigned long long>(refundPaid), refundState.params().escrowRefundTxId.c_str());

  std::printf("expected protocol credit %llu\n",
              static_cast<unsigned long long>(fundingSideFee + fundingSideFee - CryptoNote::parameters::MINIMUM_FEE +
                                              refundFundingSideFee));
  std::printf("LIVE OK\n");
  return 0;
}
