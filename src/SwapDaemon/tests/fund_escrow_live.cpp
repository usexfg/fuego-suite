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
// running testnet node and a fire_wallet RPC, then claims the escrow to prove the node
// indexed it. The counterparty chain is not involved.
//
//   fund_escrow_live <node-port> <wallet-rpc-port> <spend-secret-hex> <view-secret-hex> <rpc-user> <rpc-password>

#include "SwapDaemon/FuegoRpcClient.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapFunding.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Logging/ConsoleLogger.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <thread>

namespace XfgSwap {
struct SwapDaemonTestAccess {
  static bool fundEscrow(SwapDaemon& daemon, SwapParams& params) { return daemon.fundEscrow(params); }
};
}  // namespace XfgSwap

using namespace XfgSwap;

static int fail(const std::string& why) {
  std::printf("LIVE FAIL: %s\n", why.c_str());
  return 1;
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
  const uint64_t changeWanted = 1234567;
  if (outputs.size() < 3 || outputs[1].amount <= fee + changeWanted) return fail("wallet has too few outputs for a multi-input escrow");
  const uint64_t budget = outputs[0].amount + outputs[1].amount - fee - changeWanted;
  uint64_t escrowAmount = 0;
  for (uint64_t candidate = budget / 101 * 100 - 102; candidate <= budget / 101 * 100 + 102; ++candidate) {
    if (candidate + CryptoNote::swapSideFee(candidate, true) == budget) escrowAmount = candidate;
  }
  if (escrowAmount == 0) return fail("no escrow amount leaves exactly the wanted change after the side fee");
  const uint64_t fundingSideFee = CryptoNote::swapSideFee(escrowAmount, true);
  std::printf("escrow amount %llu, funder side fee %llu, needs both of the two largest outputs\n",
              static_cast<unsigned long long>(escrowAmount), static_cast<unsigned long long>(fundingSideFee));

  ChainClientConfig config;
  config.xfgWalletRpcHost = "127.0.0.1";
  config.xfgWalletRpcPort = walletPort;
  config.xfgViewKeyHex = argv[4];
  config.xfgWalletRpcUser = argv[5];
  config.xfgWalletRpcPass = argv[6];
  const std::filesystem::path dataDir = std::filesystem::temp_directory_path() / "fund-escrow-live";
  Logging::ConsoleLogger logger(Logging::INFO);
  SwapDaemon daemon("127.0.0.1", nodePort, dataDir.string(), logger, config, "testnet", "testnet");
  daemon.setMakerKeys(spendSecret, spendPublic);

  Crypto::PublicKey claimPublic;
  Crypto::SecretKey claimSecret;
  Crypto::generate_keys(claimPublic, claimSecret);
  Crypto::PublicKey refundPublic, adaptorPoint;
  Crypto::SecretKey ignored;
  Crypto::generate_keys(refundPublic, ignored);
  Crypto::generate_keys(adaptorPoint, ignored);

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
  if (inputTotal - outputTotal != fundingSideFee + fee + 567) return fail("surplus is not side fee plus MIN_FEE plus the folded dust");

  CryptoNote::Transaction claim;
  Crypto::Hash prefixHash;
  Crypto::PublicKey payoutKey;
  Crypto::SecretKey payoutSecret;
  Crypto::generate_keys(payoutKey, payoutSecret);
  if (!SwapTxBuilder::buildClaimTx(params, payoutKey, true, claim, prefixHash)) return fail("claim build");
  if (claim.outputs.size() != 1 || claim.outputs[0].amount != escrowAmount - fundingSideFee) {
    return fail("claim output is not the escrow amount minus the side fee");
  }
  std::printf("claim pays %llu of %llu (side fee %llu stays as surplus)\n",
              static_cast<unsigned long long>(claim.outputs[0].amount), static_cast<unsigned long long>(escrowAmount),
              static_cast<unsigned long long>(fundingSideFee));
  std::printf("expected protocol credit %llu\n",
              static_cast<unsigned long long>(fundingSideFee + fundingSideFee - CryptoNote::parameters::MINIMUM_FEE));
  Crypto::Signature signature;
  Crypto::generate_signature(prefixHash, claimPublic, claimSecret, signature);
  claim.signatures.push_back({signature});
  if (!probe.sendRawTransaction(SwapTxBuilder::serializeToHex(claim))) return fail("node refused the claim of the funded escrow");
  Crypto::Hash claimHash;
  CryptoNote::getObjectHash(claim, claimHash);
  std::printf("claim tx %s accepted by the node\n", Common::podToHex(claimHash).c_str());

  for (int attempt = 0; attempt < 120; ++attempt) {
    uint32_t confirmations = 0;
    if (probe.getTransactionConfirmations(Common::podToHex(claimHash), confirmations) && confirmations > 0) {
      std::printf("claim confirmed with %u confirmation(s)\n", confirmations);
      std::printf("LIVE OK\n");
      return 0;
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
  return fail("claim not mined");
}
