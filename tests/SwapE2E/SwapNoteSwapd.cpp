#include <chrono>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <sys/stat.h>

#include "Common/StringTools.h"
#include "Logging/ConsoleLogger.h"
#include "NewNoteSwap.h"
#include "ScriptedChain.h"
#include "SwapDaemon/SwapDaemon.h"

namespace XfgSwap {

struct SwapDaemonTestAccess {
  static SwapDatabase& db(SwapDaemon& daemon) { return daemon.m_db; }
  static void registerChain(SwapDaemon& daemon, SwapPair pair, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(pair, std::move(client));
  }
  static void openPair(SwapDaemon& daemon, SwapPair pair, bool open = true) {
    if (open) daemon.m_pairsOpenedForTest.insert(static_cast<uint8_t>(pair));
    else daemon.m_pairsOpenedForTest.erase(static_cast<uint8_t>(pair));
  }
  static bool listen(SwapDaemon& daemon, uint16_t port) {
    daemon.m_p2p = std::make_unique<SwapP2P>(port, "127.0.0.1", daemon.m_logger);
    daemon.m_p2p->setMessageCallback([&daemon](const SwapMessage& message) { daemon.onP2pMessage(message); });
    return daemon.m_p2p->start();
  }
};

}  // namespace XfgSwap

namespace {

// The record's secrets are encrypted under the party's maker key, so it is written by a daemon holding it.
bool writeSwapRecord(const std::string& dataDir, const XfgSwap::SwapStateMachine& record, Logging::ILogger& logger) {
  using namespace XfgSwap;
  Crypto::PublicKey publicKey;
  Crypto::SecretKey secret;
  Crypto::generate_keys(publicKey, secret);
  umask(0077);
  std::ofstream keys(dataDir + "/maker.keys", std::ios::trunc);
  keys << Common::podToHex(secret) << ' ' << Common::podToHex(publicKey) << '\n';
  SwapDaemon daemon("127.0.0.1", 0, dataDir, logger, std::string("testnet"), std::string("testnet"));
  daemon.setMakerKeys(secret, publicKey);
  return keys && SwapDaemonTestAccess::db(daemon).saveSwap(record);
}

// create <swap id> <amount> <refund height> <counter seconds> <buyer dir> <buyer port> <seller dir> <seller port>
int createSwapRecords(char** argv) {
  using namespace XfgSwap;
  NewNoteSwap swap;
  swap.swapId = argv[2];
  swap.xfgAmount = std::stoull(argv[3]);
  swap.xfgRefundHeight = static_cast<uint32_t>(std::stoul(argv[4]));
  swap.counterSeconds = std::stoull(argv[5]);
  swap.buyerPeerPort = static_cast<uint16_t>(std::stoi(argv[7]));
  swap.sellerPeerPort = static_cast<uint16_t>(std::stoi(argv[9]));
  const auto records = newNoteSwapRecords(swap);
  Logging::ConsoleLogger logger(Logging::WARNING);
  return writeSwapRecord(argv[6], records[0], logger) && writeSwapRecord(argv[8], records[1], logger) ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  using namespace XfgSwap;
  if (argc != 10) return 2;
  if (std::string(argv[1]) == "create") return createSwapRecords(argv);
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  std::cout << std::unitbuf;
  Logging::ConsoleLogger logger(Logging::INFO);
  SwapDaemon daemon("127.0.0.1", static_cast<uint16_t>(std::stoi(argv[1])), argv[2], logger, std::string("testnet"),
                    std::string("testnet"));
  daemon.setWalletRpc("127.0.0.1", static_cast<uint16_t>(std::stoi(argv[3])), argv[5], argv[6]);
  Crypto::SecretKey secret;
  Crypto::PublicKey publicKey;
  if (!Common::podFromHex(argv[7], secret) || !Common::podFromHex(argv[8], publicKey)) return 2;
  daemon.setMakerKeys(secret, publicKey);
  ScriptedChain chain;
  chain.file = argv[9];
  SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::make_unique<ScriptedClient>(chain));
  SwapDaemonTestAccess::openPair(daemon, SwapPair::ETH);
  SwapDaemonTestAccess::db(daemon).migrateTerminalSwaps();
  if (!SwapDaemonTestAccess::listen(daemon, static_cast<uint16_t>(std::stoi(argv[4])))) return 3;
  for (;;) {
    daemon.checkTimeouts();
    for (const std::string& swapId : SwapDaemonTestAccess::db(daemon).listSwaps()) daemon.processSwap(swapId);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }
}
