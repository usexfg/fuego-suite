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


// One party of a note escrow swap as its own process, for scripts/testnet-note-escrow.sh.
// fuegod, the wallet, the peer messages and the swap daemon are the real ones. The counterparty
// chain is a directory both parties share: its files record the lock and the claim, its height
// follows the clock at Ethereum's block time. No counterparty adapter is exercised.
//
// Leaves with 0 when its record is final and with 2 when the time is up.

#include "SwapDaemon/AdaptorSwap.h"
#include "SwapDaemon/NoteEscrowDriver.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapP2P.h"
#include "SwapDaemon/SwapTimelock.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Logging/ConsoleLogger.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

using namespace XfgSwap;

static const SwapPair PAIR = SwapPair::ETH;
static const uint64_t CONFIRMATIONS = 6;
static const uint64_t SECONDS_PER_COUNTERPARTY_BLOCK = 12;
static const uint64_t FIRST_COUNTERPARTY_HEIGHT = 1000000;
static const uint64_t SHORT_WINDOW_SPARE_COUNTERPARTY_BLOCKS = 12;

namespace XfgSwap {
struct SwapDaemonTestAccess {
  static std::string bindAcceptance(SwapStateMachine& sm) { return SwapDaemon::bindAcceptance(sm); }
  static void registerChain(SwapDaemon& daemon, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(PAIR, std::move(client));
  }
  static bool listen(SwapDaemon& daemon, uint16_t port) {
    daemon.m_p2p = std::make_unique<SwapP2P>(port, "127.0.0.1", daemon.m_logger);
    daemon.m_p2p->setMessageCallback([&daemon](const SwapMessage& message) { daemon.onP2pMessage(message); });
    return daemon.m_p2p->start();
  }
};
}  // namespace XfgSwap

static uint64_t secondsNow() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}

static std::string readFile(const std::filesystem::path& path) {
  std::ifstream file(path);
  std::ostringstream text;
  text << file.rdbuf();
  return text.str();
}

class SharedDirectoryChain : public IChainClient {
public:
  SharedDirectoryChain(std::filesystem::path directory, std::string swapId)
      : m_directory(std::move(directory)), m_swapId(std::move(swapId)) {}

  std::string chainName() const override { return "ETH"; }
  ChainClientResult lock(const SwapParams& params) override { return record("lock", Common::podToHex(params.hashLock)); }
  ChainClientResult verifyLock(const SwapParams& params) override {
    const Entry lock = entry("lock");
    const bool buried = lock.height != 0 && tip() - lock.height >= CONFIRMATIONS;
    const bool sameLock = params.ctrLockTxId == idOf("lock") && lock.text == Common::podToHex(params.hashLock);
    return buried && sameLock ? ChainClientResult::ok(idOf("lock")) : ChainClientResult::fail("the lock is not buried");
  }
  ChainClientResult claim(const SwapParams& params) override {
    Crypto::Hash opened;
    adaptor_hash_lock(PAIR, params.adaptorSecret, opened);
    if (entry("lock").text != Common::podToHex(opened)) return ChainClientResult::notSent("the secret does not open the lock");
    return record("claim", Common::podToHex(params.adaptorSecret));
  }
  ChainClientResult refund(const SwapParams&) override { return ChainClientResult::notSent("the scenarios never refund this leg"); }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::fail("not used");
  }
  ChainClientResult getTransactionDetails(const std::string& txId, ChainClientResult& result) override {
    for (const char* kind : {"lock", "claim"}) {
      const Entry found = entry(kind);
      if (txId != idOf(kind) || found.height == 0) continue;
      result = ChainClientResult::ok(txId);
      result.confirmations = static_cast<uint32_t>(tip() - found.height);
      result.confirmed = result.confirmations > 0;
      return result;
    }
    return result = ChainClientResult::fail("unknown transaction");
  }
  std::string tryExtractClaimedSecret(const SwapParams&) override { return entry("claim").text; }
  bool hasConfirmedClaim(const SwapParams&) override {
    const Entry claim = entry("claim");
    return claim.height != 0 && tip() - claim.height >= CONFIRMATIONS;
  }
  bool getCurrentHeight(uint64_t& height) override {
    height = tip();
    return true;
  }

private:
  struct Entry {
    uint64_t height = 0;
    std::string text;
  };

  uint64_t tip() const {
    const uint64_t startedAt = std::strtoull(readFile(m_directory / "started").c_str(), nullptr, 10);
    return FIRST_COUNTERPARTY_HEIGHT + (secondsNow() - startedAt) / SECONDS_PER_COUNTERPARTY_BLOCK;
  }
  std::filesystem::path pathOf(const std::string& kind) const { return m_directory / (m_swapId + "." + kind); }
  std::string idOf(const std::string& kind) const {
    const std::string name = m_swapId + "." + kind;
    return Common::podToHex(Crypto::cn_fast_hash(name.data(), name.size()));
  }
  Entry entry(const std::string& kind) const {
    Entry found;
    std::istringstream(readFile(pathOf(kind))) >> found.height >> found.text;
    return found;
  }
  ChainClientResult record(const std::string& kind, const std::string& text) {
    if (std::filesystem::exists(pathOf(kind))) return ChainClientResult::notSent("already on the chain");
    const std::filesystem::path unfinished = pathOf(kind).string() + ".tmp";
    std::ofstream(unfinished) << tip() << " " << text;
    std::filesystem::rename(unfinished, pathOf(kind));
    return ChainClientResult::ok(idOf(kind));
  }

  std::filesystem::path m_directory;
  std::string m_swapId;
};

class Options {
public:
  Options(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; i += 2) m_values[argv[i]] = argv[i + 1];
  }
  std::string text(const std::string& name) const {
    const auto found = m_values.find(name);
    if (found != m_values.end()) return found->second;
    std::fprintf(stderr, "missing option %s\n", name.c_str());
    std::exit(64);
  }
  uint64_t number(const std::string& name) const { return std::strtoull(text(name).c_str(), nullptr, 10); }
  uint16_t port(const std::string& name) const { return static_cast<uint16_t>(number(name)); }
  bool has(const std::string& name) const { return m_values.count(name) != 0; }

private:
  std::map<std::string, std::string> m_values;
};

static bool chooseWindows(bool shortest, uint64_t& counterpartyBlocks, uint64_t& xfgBlocks) {
  if (!shortest)
    return automaticCounterpartyWindowBlocks(PAIR, CONFIRMATIONS, counterpartyBlocks) &&
           automaticXfgWindowBlocks(PAIR, CONFIRMATIONS, counterpartyBlocks, xfgBlocks);
  if (!minimumCounterpartyWindowBlocks(PAIR, CONFIRMATIONS, counterpartyBlocks)) return false;
  counterpartyBlocks += SHORT_WINDOW_SPARE_COUNTERPARTY_BLOCKS;
  return minimumXfgWindowBlocks(PAIR, CONFIRMATIONS, counterpartyBlocks, xfgBlocks);
}

static bool storeNewSwap(SwapDaemon& daemon, const Options& options, const std::string& swapId) {
  uint64_t counterpartyBlocks = 0;
  uint64_t xfgBlocks = 0;
  if (!chooseWindows(options.has("--short-window"), counterpartyBlocks, xfgBlocks)) return false;
  SwapParams params{};
  params.swapId = swapId;
  params.pair = PAIR;
  params.role = options.text("--role") == "bob" ? SwapRole::BOB : SwapRole::ALICE;
  params.xfgAmount = options.number("--amount");
  params.ctrAmount = 1000000000000000ULL;
  params.amountProtocolVersion = 2;
  params.requiredConfirmations = CONFIRMATIONS;
  params.lockType = SwapLockType::PTLC_HTLC_BRIDGE;
  params.xfgTimeoutHeight = static_cast<uint32_t>(options.number("--start-height") + xfgBlocks + options.number("--spare-blocks"));
  params.ctrTimeoutBlock = FIRST_COUNTERPARTY_HEIGHT + counterpartyBlocks;
  params.peerEndpoint = "127.0.0.1:" + options.text("--peer-port");
  Crypto::generate_keys(params.ourSwapPubKey, params.ourSwapSecKey);
  return daemon.database().saveSwap(SwapStateMachine(params));
}

static void acceptOncePeerIsKnown(SwapDaemon& daemon, SwapStateMachine& sm) {
  if (sm.currentState() != SwapState::INITIATED) return;
  if (SwapDaemonTestAccess::bindAcceptance(sm).empty()) daemon.database().saveSwap(sm);
}

// SIGKILL this many milliseconds after the funding intent reached the disk, so inside the wallet call.
static void killAfterFundingIntent(std::filesystem::path record, uint64_t delayMs) {
#ifndef _WIN32
  std::thread([record, delayMs] {
    for (;; std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
      const std::string text = readFile(record);
      const size_t field = text.find("\"fundingAttemptHeight\":");
      if (field == std::string::npos || std::strtoull(text.c_str() + field + 23, nullptr, 10) == 0) continue;
      std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
      std::raise(SIGKILL);
    }
  }).detach();
#else
  (void)record;
  (void)delayMs;
#endif
}

// The claim ids, what they take out of the escrow and pay the buyer, and the fee transaction's id.
struct SpendSummary {
  std::string claims = "-";
  std::string fee = "-";
  uint64_t spent = 0;
  uint64_t received = 0;
};

static SpendSummary summarize(const SwapParams& params) {
  SpendSummary summary;
  const std::vector<NoteSpend>& spends = params.noteEscrow.spends;
  if (spends.empty()) return summary;
  summary.claims.clear();
  summary.fee = spends.back().txId;
  for (size_t i = 0; i + 1 < spends.size(); ++i) {
    CryptoNote::BinaryArray blob;
    CryptoNote::Transaction tx;
    if (!Common::fromHex(spends[i].txHex, blob) || !CryptoNote::fromBinaryArray(tx, blob)) continue;
    for (const CryptoNote::TransactionInput& input : tx.inputs)
      summary.spent += boost::get<CryptoNote::KeyInput>(input).amount;
    for (const CryptoNote::TransactionOutput& output : tx.outputs) summary.received += output.amount;
    summary.claims += (summary.claims.empty() ? "" : ",") + spends[i].txId;
  }
  return summary;
}

static void report(const char* label, const SwapStateMachine& sm) {
  const SwapParams& params = sm.params();
  const SpendSummary spends = summarize(params);
  std::printf("%s %s attempt=%u funding=%s claims=%s fee=%s spent=%llu received=%llu refund=%s refundHeight=%u\n", label,
              swapStateToString(sm.currentState()), params.noteEscrow.fundingAttemptHeight,
              Common::podToHex(params.escrowTxHash).c_str(), spends.claims.c_str(), spends.fee.c_str(),
              static_cast<unsigned long long>(spends.spent), static_cast<unsigned long long>(spends.received),
              params.escrowRefundTxId.empty() ? "-" : params.escrowRefundTxId.c_str(), params.noteEscrow.refundHeight);
  std::fflush(stdout);
}

// A finished swap leaves the active directory, so loadSwap no longer returns it.
static bool loadFinished(const std::filesystem::path& archivedRecord, SwapStateMachine& sm) {
  const std::string text = readFile(archivedRecord);
  if (text.empty()) return false;
  sm = SwapStateMachine::deserialize(text);
  return sm.isTerminal();
}

int main(int argc, char** argv) {
  const Options options(argc, argv);
  const std::string swapId = options.text("--swap-id");
  const std::filesystem::path directory = options.text("--data-dir");
  Logging::ConsoleLogger logger(Logging::INFO);

  ChainClientConfig config;
  config.xfgWalletRpcHost = "127.0.0.1";
  config.xfgWalletRpcPort = options.port("--wallet-port");
  config.xfgWalletRpcUser = options.text("--wallet-user");
  const char* password = std::getenv("NOTE_ESCROW_WALLET_PASSWORD");
  config.xfgWalletRpcPass = password ? password : "";
  SwapDaemon daemon("127.0.0.1", options.port("--node-port"), directory.string(), logger, config, "testnet", "testnet");
  daemon.database().setEncryptionKey("note-escrow-live-" + options.text("--role"));
  SwapDaemonTestAccess::registerChain(
      daemon, std::make_unique<SharedDirectoryChain>(options.text("--counterparty-dir"), swapId));

  SwapStateMachine sm;
  const std::filesystem::path archivedRecord = directory / "archive" / (swapId + ".json");
  if (!loadFinished(archivedRecord, sm) && !daemon.database().loadSwap(swapId, sm) && !storeNewSwap(daemon, options, swapId)) {
    std::printf("FAILED to store the swap\n");
    return 1;
  }
  if (!SwapDaemonTestAccess::listen(daemon, options.port("--listen-port"))) {
    std::printf("FAILED to listen for the peer\n");
    return 1;
  }
  if (options.has("--kill-after-intent-ms"))
    killAfterFundingIntent(directory / "swaps" / (swapId + ".json"), options.number("--kill-after-intent-ms"));

  const uint64_t deadline = secondsNow() + options.number("--seconds");
  std::string lastSeen;
  while (secondsNow() < deadline) {
    daemon.checkTimeouts();
    if (loadFinished(archivedRecord, sm)) {
      report("FINAL", sm);
      return 0;
    }
    if (daemon.database().loadSwap(swapId, sm)) {
      acceptOncePeerIsKnown(daemon, sm);
      daemon.processSwap(swapId);
    }
    if (daemon.database().loadSwap(swapId, sm)) {
      const std::string seen = std::string(swapStateToString(sm.currentState())) +
                               std::to_string(sm.params().noteEscrow.fundingAttemptHeight) +
                               Common::podToHex(sm.params().escrowTxHash) + std::to_string(sm.params().noteEscrow.spends.size()) +
                               sm.params().escrowRefundTxId;
      if (seen != lastSeen) report("STATE", sm);
      lastSeen = seen;
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  std::printf("TIME IS UP\n");
  return 2;
}
