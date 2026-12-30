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

#include <HTTP/httplib.h>
#include "Common/Int128.h"
#include "SwapDaemon.h"
#include "SwapFee.h"
#include "AdaptorSwap.h"
#include "SwapHashLock.h"
#include "SwapPtlcLock.h"
#include "SwapTimelock.h"
#include "SwapTxBuilder.h"
#include "SwapPeerProtocol.h"
#include "Utxo/UtxoHtlcFullNode.h"
#include "Common/StringTools.h"
#include "Common/JsonValue.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/SwapOfferRelay.h"
#include "crypto/hash.h"
#include "crypto/crypto.h"
#include "crypto/secp_adaptor.h"
#include "BitcoinCash/BchChainClient.h"
#include "Bitcoin/BtcRpcClient.h"
#include "Bitcoin/BtcChainClient.h"
#include "Litecoin/LtcRpcClient.h"
#include "Litecoin/LtcChainClient.h"
#include "Komodo/KmdRpcClient.h"
#include "Komodo/KmdChainClient.h"
#include "Ethereum/EthChainClient.h"
#include "Solana/SolChainClient.h"
#include "Utxo/BchPointLock.h"
#include "Utxo/UtxoPointLock.h"
#include "Monero/XmrChainClient.h"
#include "Decred/DcrChainClient.h"
#include "Doge/DogeChainClient.h"
#include "Doge/DogeRpcClient.h"
#include "Dash/DashChainClient.h"
#include "Dash/DashRpcClient.h"
#include "Zec/ZecChainClient.h"
#include "Zec/ZecRpcClient.h"
#include "Zano/ZanoChainClient.h"
#include "Zano/ZanoRpcClient.h"
#include "Ton/TonChainClient.h"
#include "Ton/TonRpcClient.h"
#include "Sia/SiaChainClient.h"
#include "Sia/SiaRpcClient.h"
#include "Polkadot/PolkadotChainClient.h"
#include "Sia/SiaHtlcScript.h"
// Extra EVM/UTXO chain clients (Robinhood, Plasma, Bob, etc.) are staged
// under SwapDaemon/*/ and chains-staging/; they are not registered until
// ChainClientConfig fields and SwapDaemonLib sources are complete.
#include "Spv/ElectrumSpvClient.h"
#include "Spv/Neutrino/NeutrinoSpvClient.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <iomanip>
#include <fstream>
#include <sstream>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <limits>
#include "../Logging/ILogger.h"
#include "Ethereum/EthRpcClient.h"

namespace {
// Point locks use the PointTimelock at `ptlcRegistry`; the client offers them
// once that address holds the pinned runtime code.
void applyPtlcConfig(XfgSwap::EthRpcClient& rpc, const std::string& ptlcRegistry,
                     Logging::LoggerRef& logger, const char* chainLabel) {
  rpc.setPtlcRegistry(ptlcRegistry);
  logger(Logging::INFO) << chainLabel << " PointTimelock registry: "
                        << (ptlcRegistry.empty() ? std::string("none (swaps cannot start)") : ptlcRegistry);
}
} // namespace

namespace XfgSwap {

namespace {
// ChainClientConfig validation already rejected unknown names.
UtxoNetwork utxoNetworkFromConfig(const std::string& name) {
  UtxoNetwork network = UtxoNetwork::MAINNET;
  parseUtxoNetwork(name, network);
  return network;
}

// Header rules exist for mainnet and regtest; any other network (testnet's
// minimum-difficulty exception, signet's block signatures) gets none, so its
// SPV client reports itself untrusted instead of skipping header validation.
bool spvRulesFor(SwapPair pair, UtxoNetwork network, SpvChainRules& rules) {
  const bool mainnet = network == UtxoNetwork::MAINNET;
  const bool regtest = network == UtxoNetwork::REGTEST;
  if (pair == SwapPair::BTC && (mainnet || regtest))
    rules = mainnet ? SpvChainRules::bitcoinMainnet() : SpvChainRules::bitcoinRegtest();
  else if (pair == SwapPair::LTC && (mainnet || regtest))
    rules = mainnet ? SpvChainRules::litecoinMainnet() : SpvChainRules::litecoinRegtest();
  else if (pair == SwapPair::BCH && mainnet)
    rules = SpvChainRules::bitcoinCashMainnet();
  else
    return false;
  return true;
}

std::shared_ptr<ElectrumSpvClient> makeElectrumClient(SwapPair pair, UtxoNetwork network,
                                                      const std::vector<std::string>& servers,
                                                      size_t minServers, uint64_t checkpointHeight,
                                                      const std::string& checkpointHash) {
  SpvChainRules rules;
  if (spvRulesFor(pair, network, rules))
    return std::make_shared<ElectrumSpvClient>(servers, minServers, checkpointHeight, checkpointHash, rules);
  return std::make_shared<ElectrumSpvClient>(servers, minServers, checkpointHeight, checkpointHash);
}

}  // namespace

IChainClient::PointLockSupport SwapDaemon::pointLockSupport(SwapPair pair) const {
  IChainClient* client = m_chainRegistry.getClient(pair);
  if (isPtlcNativePair(pair) || client == nullptr) return IChainClient::PointLockSupport::NONE;
  return client->pointLockSupport();
}

bool SwapDaemon::pointLockAvailable(SwapPair pair) const {
  return pointLockSupport(pair) == IChainClient::PointLockSupport::AVAILABLE;
}

// ── Base58 encode (Bitcoin alphabet, matches SolRpcClient) ───────────────
namespace {
static const char kBase58Alpha[] =
    "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

static std::string base58Encode(const std::vector<uint8_t>& data) {
  if (data.empty()) return "";
  size_t leadingZeros = 0;
  while (leadingZeros < data.size() && data[leadingZeros] == 0) ++leadingZeros;
  size_t maxChars = data.size() * 138 / 100 + 1;
  std::vector<uint8_t> buf(maxChars, 0);
  for (size_t i = 0; i < data.size(); ++i) {
    int carry = data[i];
    for (int j = static_cast<int>(maxChars) - 1; j >= 0; --j) {
      carry += 256 * buf[static_cast<size_t>(j)];
      buf[static_cast<size_t>(j)] = static_cast<uint8_t>(carry % 58);
      carry /= 58;
    }
  }
  size_t skip = 0;
  while (skip < maxChars && buf[skip] == 0) ++skip;
  std::string result(leadingZeros, '1');
  for (size_t i = skip; i < maxChars; ++i) result += kBase58Alpha[buf[i]];
  return result;
}

// Load Solana keypair JSON file (array of 64 integers [0..255]) → base58.
static std::string loadSolKeypairBase58(const std::string& path) {
  std::ifstream f(path);
  if (!f.is_open()) return "";
  std::string json((std::istreambuf_iterator<char>(f)),
                    std::istreambuf_iterator<char>());
  size_t pos = json.find('[');
  if (pos == std::string::npos) return "";
  ++pos;
  std::vector<uint8_t> bytes;
  while (pos < json.size()) {
    if (json[pos] == ']') break;
    if (json[pos] == ',' || json[pos] == ' ' ||
        json[pos] == '\n' || json[pos] == '\t' || json[pos] == '\r') {
      ++pos; continue;
    }
    int val = 0;
    while (pos < json.size() &&
           std::isdigit(static_cast<unsigned char>(json[pos])))
      val = val * 10 + (json[pos++] - '0');
    bytes.push_back(static_cast<uint8_t>(val));
  }
  if (bytes.size() != 64) return "";
  return base58Encode(bytes);
}
} // anonymous namespace

namespace {
CryptoNote::Currency makeSwapCurrency(Logging::ILogger& logger, const std::string& network) {
  return CryptoNote::CurrencyBuilder(logger).testnet(network == "testnet").currency();
}
}

SwapDaemon::SwapDaemon(const std::string& fuegodHost, uint16_t fuegodPort,
                        const std::string& dataDir, Logging::ILogger& logger)
  : m_currency(makeSwapCurrency(logger, "mainnet"))
  , m_rpc(fuegodHost, fuegodPort)
  , m_db(dataDir)
  , m_priceWorker(&m_defiLlamaFeed, &m_coinGeckoFeed, m_pricePolicy)
  , m_logger(logger, "SwapDaemon") {
  // Chain clients not configured — processSwap() will warn if needed.
}

SwapDaemon::SwapDaemon(const std::string& fuegodHost, uint16_t fuegodPort,
                        const std::string& dataDir, Logging::ILogger& logger,
                        const std::string& network,
                        const std::string& profile)
  : m_currency(makeSwapCurrency(logger, network))
  , m_rpc(fuegodHost, fuegodPort)
  , m_db(dataDir)
  , m_priceWorker(&m_defiLlamaFeed, &m_coinGeckoFeed, m_pricePolicy)
  , m_logger(logger, "SwapDaemon")
  , m_network(network)
  , m_profile(profile) {
  // Chain clients not configured — processSwap() will warn if needed.
}

SwapDaemon::SwapDaemon(const std::string& fuegodHost, uint16_t fuegodPort,
                        const std::string& dataDir, Logging::ILogger& logger,
                        const ChainClientConfig& chainCfg,
                        const std::string& network,
                        const std::string& profile)
  : m_currency(makeSwapCurrency(logger, network))
  , m_rpc(fuegodHost, fuegodPort)
  , m_db(dataDir)
  , m_priceWorker(&m_defiLlamaFeed, corroboratingFeed(chainCfg), m_pricePolicy)
  , m_logger(logger, "SwapDaemon")
  , m_network(network)
  , m_profile(profile) {
  if (!chainCfg.bchHost.empty() || chainCfg.bchMode == "spv") {
    if (chainCfg.bchMode == "spv" && !chainCfg.bchSpvServers.empty()) {
      // SPV mode: create ElectrumSpvClient with BCH checkpoints
      const UtxoNetwork network = utxoNetworkFromConfig(chainCfg.bchNetwork);
      auto spvClient = makeElectrumClient(SwapPair::BCH, network, chainCfg.bchSpvServers,
                                          chainCfg.bchSpvMinServers, chainCfg.bchSpvCheckpointHeight,
                                          chainCfg.bchSpvCheckpointHash);
      m_chainRegistry.registerChain(SwapPair::BCH,
          std::make_unique<BchChainClient>(spvClient, chainCfg.bchWif, network));
      m_logger(Logging::INFO) << "BCH chain client registered: SPV mode ("
        << chainCfg.bchSpvServers.size() << " server(s))";
    } else if (!chainCfg.bchHost.empty()) {
      // Full-node RPC mode
      auto rpc = std::make_unique<BchRpcClient>(
          chainCfg.bchHost, chainCfg.bchPort,
          chainCfg.bchRpcUser, chainCfg.bchRpcPass);
      m_chainRegistry.registerChain(SwapPair::BCH,
          std::make_unique<BchChainClient>(std::move(rpc), chainCfg.bchWif,
                                           utxoNetworkFromConfig(chainCfg.bchNetwork)));
      m_logger(Logging::INFO) << "BCH chain client registered: "
        << chainCfg.bchHost << ":" << chainCfg.bchPort;
    }
  }
  if (!chainCfg.solHost.empty()) {
    auto rpc = std::make_unique<SolRpcClient>(
        chainCfg.solHost, chainCfg.solPort, chainCfg.solProgramId);
    std::string keypairBase58 = chainCfg.solKeypairBase58;
    if (keypairBase58.empty() && !chainCfg.solKeypairPath.empty()) {
      keypairBase58 = loadSolKeypairBase58(chainCfg.solKeypairPath);
      if (!keypairBase58.empty()) {
        m_logger(Logging::INFO) << "Loaded SOL keypair from " << chainCfg.solKeypairPath;
      } else {
        m_logger(Logging::WARNING) << "Failed to load SOL keypair from " << chainCfg.solKeypairPath;
      }
    }
    m_chainRegistry.registerChain(SwapPair::SOL,
        std::make_unique<SolChainClient>(std::move(rpc), keypairBase58));
    m_logger(Logging::INFO) << "SOL chain client registered: "
      << chainCfg.solHost << ":" << chainCfg.solPort;
  }
  if (!chainCfg.xmrDaemonHost.empty()) {
    auto rpc = std::make_unique<MoneroRpcClient>(
        chainCfg.xmrDaemonHost, chainCfg.xmrDaemonPort,
        chainCfg.xmrWalletHost, chainCfg.xmrWalletPort);
    m_chainRegistry.registerChain(SwapPair::XMR,
        std::make_unique<XmrChainClient>(std::move(rpc),
            chainCfg.xmrSpendKeyHex, chainCfg.xmrViewKeyHex));
    m_logger(Logging::INFO) << "XMR chain client registered: "
      << chainCfg.xmrDaemonHost << ":" << chainCfg.xmrDaemonPort;
  }


  // Every EVM pair is registered from its evm_chains entry. Without an explicit
  // ptlc_registry the canonical CREATE2 address applies, except on EraVM chains
  // (zkSync Era, Abstract), whose CREATE2 derivation and bytecode differ.
  // Readiness requires the pinned code at the address.
  for (const auto& evmCfg : chainCfg.evmChains) {
    const auto* descriptor = swapPairDescriptor(evmCfg.pair);
    if (!descriptor || descriptor->family != SwapChainFamily::EVM ||
        descriptor->support == SwapPairSupport::STAGED ||
        (descriptor->txEnvelope != EvmTxEnvelope::LEGACY &&
         descriptor->txEnvelope != EvmTxEnvelope::EIP1559)) {
      m_logger(Logging::WARNING) << "Ignoring non-executable generic EVM entry";
      continue;
    }

    const EthTxType txType = descriptor->txEnvelope == EvmTxEnvelope::LEGACY
        ? EthTxType::Legacy : EthTxType::Eip1559;
    std::unique_ptr<EthRpcClient> rpc;
    if (!evmCfg.privateKeyHex.empty() && !evmCfg.address.empty()) {
      rpc = std::make_unique<EthRpcClient>(
          evmCfg.rpcUrl, 0, evmCfg.privateKeyHex, evmCfg.address,
          evmCfg.chainId, txType);
    } else {
      rpc = std::make_unique<EthRpcClient>(evmCfg.rpcUrl, 0);
    }
    const bool eraVm = evmCfg.pair == SwapPair::ZKSYNC || evmCfg.pair == SwapPair::ABSTRACT;
    const std::string pointRegistry = !evmCfg.ptlcRegistry.empty() || eraVm
        ? evmCfg.ptlcRegistry : std::string(CANONICAL_PTLC_REGISTRY_ADDRESS);
    applyPtlcConfig(*rpc, pointRegistry, m_logger, descriptor->symbol);
    m_chainRegistry.registerChain(evmCfg.pair,
        std::make_unique<EthChainClient>(std::move(rpc), evmCfg.address,
                                         descriptor->symbol));
    m_logger(Logging::INFO) << descriptor->symbol
      << " generic EVM client registered (chainId=" << evmCfg.chainId << ")";
  }

  // DOGE
  if (!chainCfg.dogeHost.empty()) {
    auto rpc = std::make_unique<DogeRpcClient>(chainCfg.dogeHost, chainCfg.dogePort, chainCfg.dogeRpcUser, chainCfg.dogeRpcPass);
    m_chainRegistry.registerChain(SwapPair::DOGE, std::make_unique<DogeChainClient>(std::move(rpc), chainCfg.dogeWif));
    m_logger(Logging::INFO) << "DOGE chain client registered: " << chainCfg.dogeHost << ":" << chainCfg.dogePort;
  }
  // DASH
  if (!chainCfg.dashHost.empty()) {
    auto rpc = std::make_unique<DashRpcClient>(chainCfg.dashHost, chainCfg.dashPort, chainCfg.dashRpcUser, chainCfg.dashRpcPass);
    m_chainRegistry.registerChain(SwapPair::DASH, std::make_unique<DashChainClient>(std::move(rpc), chainCfg.dashWif));
    m_logger(Logging::INFO) << "DASH chain client registered: " << chainCfg.dashHost << ":" << chainCfg.dashPort;
  }
  // ZEC
  if (!chainCfg.zecHost.empty()) {
    auto rpc = std::make_unique<ZecRpcClient>(chainCfg.zecHost, chainCfg.zecPort, chainCfg.zecRpcUser, chainCfg.zecRpcPass);
    m_chainRegistry.registerChain(SwapPair::ZCASH, std::make_unique<ZecChainClient>(std::move(rpc), chainCfg.zecWif));
    m_logger(Logging::INFO) << "ZEC chain client registered: " << chainCfg.zecHost << ":" << chainCfg.zecPort;
  }
 // ZANO (staged — client sources staged, not yet in lib)
 if (!chainCfg.zanoDaemonHost.empty()) {
    m_logger(Logging::WARNING) << "ZANO chain requested (" << chainCfg.zanoDaemonHost << ") but ZanoChainClient is staged — not yet registered";
 }
 // TON (staged — fix TonRpcClient apiKey/htlcAddress signature mismatch; staged)
 if (!chainCfg.tonHost.empty()) {
    m_logger(Logging::WARNING) << "TON chain requested (" << chainCfg.tonHost << ") but TonChainClient is staged — not yet registered";
 }
 // SIA (staged)
 if (!chainCfg.siaHost.empty()) {
    m_logger(Logging::WARNING) << "SIA chain requested (" << chainCfg.siaHost << ") but SiaChainClient is staged — not yet registered";
 }
  // DOT (Polkadot) — substrate, stub until full SCALE pallet impl lands
  if (!chainCfg.dotHost.empty()) {
    m_logger(Logging::WARNING) << "DOT chain client requested (" << chainCfg.dotHost << ") but Polkadot pallet impl is staged — not yet registered";
  }
  if (!chainCfg.dcrHost.empty() || chainCfg.dcrMode == "spv") {
    if (chainCfg.dcrMode == "spv" && !chainCfg.dcrSpvServers.empty()) {
      // SPV mode: create NeutrinoSpvClient with DCR checkpoints
      auto headerStore = std::make_shared<SpvHeaderStore>();
      if (chainCfg.dcrSpvCheckpointHeight > 0 && !chainCfg.dcrSpvCheckpointHash.empty()) {
        headerStore->anchor(chainCfg.dcrSpvCheckpointHeight, chainCfg.dcrSpvCheckpointHash);
      }
      headerStore->setMaxHeightDelta(2000);
      m_spvHeaderStores[SwapPair::DCR] = headerStore;
      auto spvClient = std::make_shared<NeutrinoSpvClient>(
          *headerStore,
          std::vector<SpvHeaderStore::Checkpoint>(),
          GcsFilterParams());
      auto rpc = std::make_unique<DcrRpcClient>(
          chainCfg.dcrHost, chainCfg.dcrPort,
          chainCfg.dcrRpcUser, chainCfg.dcrRpcPass);
      m_chainRegistry.registerChain(SwapPair::DCR,
          std::make_unique<DcrChainClient>(spvClient, std::move(rpc), chainCfg.dcrWif));
      m_logger(Logging::INFO) << "DCR chain client registered: SPV mode ("
        << chainCfg.dcrSpvServers.size() << " server(s))";
    } else if (!chainCfg.dcrHost.empty()) {
      // Full-node RPC mode
      auto rpc = std::make_unique<DcrRpcClient>(
          chainCfg.dcrHost, chainCfg.dcrPort,
          chainCfg.dcrRpcUser, chainCfg.dcrRpcPass);
      m_chainRegistry.registerChain(SwapPair::DCR,
          std::make_unique<DcrChainClient>(std::move(rpc), chainCfg.dcrWif));
      m_logger(Logging::INFO) << "DCR chain client registered: "
        << chainCfg.dcrHost << ":" << chainCfg.dcrPort;
    }
  }
  // BTC (Bitcoin — P2WSH SegWit)
  if (!chainCfg.btcHost.empty() || chainCfg.btcMode == "spv") {
    if (chainCfg.btcMode == "spv" && !chainCfg.btcSpvServers.empty()) {
      // SPV mode: create ElectrumSpvClient with BTC checkpoints
      const UtxoNetwork network = utxoNetworkFromConfig(chainCfg.btcNetwork);
      auto spvClient = makeElectrumClient(SwapPair::BTC, network, chainCfg.btcSpvServers,
                                          chainCfg.btcSpvMinServers, chainCfg.btcSpvCheckpointHeight,
                                          chainCfg.btcSpvCheckpointHash);
      m_chainRegistry.registerChain(SwapPair::BTC,
          std::make_unique<BtcChainClient>(spvClient, chainCfg.btcWif, network));
      m_logger(Logging::INFO) << "BTC chain client registered: SPV mode ("
        << chainCfg.btcSpvServers.size() << " server(s))";
    } else if (!chainCfg.btcHost.empty()) {
      // Full-node RPC mode
      auto rpc = std::make_unique<BtcRpcClient>(
          chainCfg.btcHost, chainCfg.btcPort,
          chainCfg.btcRpcUser, chainCfg.btcRpcPass);
      m_chainRegistry.registerChain(SwapPair::BTC,
          std::make_unique<BtcChainClient>(std::move(rpc), chainCfg.btcWif,
                                           utxoNetworkFromConfig(chainCfg.btcNetwork)));
      m_logger(Logging::INFO) << "BTC chain client registered: "
        << chainCfg.btcHost << ":" << chainCfg.btcPort;
    }
  }

  // LTC (Litecoin — P2WSH SegWit)
  if (!chainCfg.ltcHost.empty() || chainCfg.ltcMode == "spv") {
    if (chainCfg.ltcMode == "spv" && !chainCfg.ltcSpvServers.empty()) {
      // SPV mode: create ElectrumSpvClient with LTC checkpoints
      const UtxoNetwork network = utxoNetworkFromConfig(chainCfg.ltcNetwork);
      auto spvClient = makeElectrumClient(SwapPair::LTC, network, chainCfg.ltcSpvServers,
                                          chainCfg.ltcSpvMinServers, chainCfg.ltcSpvCheckpointHeight,
                                          chainCfg.ltcSpvCheckpointHash);
      m_chainRegistry.registerChain(SwapPair::LTC,
          std::make_unique<LtcChainClient>(spvClient, chainCfg.ltcWif, network));
      m_logger(Logging::INFO) << "LTC chain client registered: SPV mode ("
        << chainCfg.ltcSpvServers.size() << " server(s))";
    } else if (!chainCfg.ltcHost.empty()) {
      // Full-node RPC mode
      auto rpc = std::make_unique<LtcRpcClient>(
          chainCfg.ltcHost, chainCfg.ltcPort,
          chainCfg.ltcRpcUser, chainCfg.ltcRpcPass);
      m_chainRegistry.registerChain(SwapPair::LTC,
          std::make_unique<LtcChainClient>(std::move(rpc), chainCfg.ltcWif,
                                           utxoNetworkFromConfig(chainCfg.ltcNetwork)));
      m_logger(Logging::INFO) << "LTC chain client registered: "
        << chainCfg.ltcHost << ":" << chainCfg.ltcPort;
    }
  }

  // KMD (Komodo — P2SH, Bitcoin-like RPC)
  if (!chainCfg.kmdHost.empty() || chainCfg.kmdMode == "spv") {
    if (chainCfg.kmdMode == "spv" && !chainCfg.kmdSpvServers.empty()) {
      // SPV mode: create ElectrumSpvClient with KMD checkpoints
      auto spvClient = std::make_shared<ElectrumSpvClient>(
          chainCfg.kmdSpvServers,
          chainCfg.kmdSpvMinServers,
          chainCfg.kmdSpvCheckpointHeight,
          chainCfg.kmdSpvCheckpointHash);
      m_chainRegistry.registerChain(SwapPair::KMD_SPV,
          std::make_unique<KmdChainClient>(spvClient, chainCfg.kmdWif));
      m_logger(Logging::INFO) << "KMD chain client registered: SPV mode ("
        << chainCfg.kmdSpvServers.size() << " server(s))";
    } else if (!chainCfg.kmdHost.empty()) {
      // Full-node RPC mode
      auto rpc = std::make_unique<KmdRpcClient>(
          chainCfg.kmdHost, chainCfg.kmdPort,
          chainCfg.kmdRpcUser, chainCfg.kmdRpcPass);
      m_chainRegistry.registerChain(SwapPair::KMD_SPV,
          std::make_unique<KmdChainClient>(std::move(rpc), chainCfg.kmdWif));
      m_logger(Logging::INFO) << "KMD chain client registered: "
        << chainCfg.kmdHost << ":" << chainCfg.kmdPort;
    }
  }

  m_xfgWalletRpcHost = chainCfg.xfgWalletRpcHost;
  m_xfgWalletRpcPort = chainCfg.xfgWalletRpcPort;
  m_xfgWalletRpcUser = chainCfg.xfgWalletRpcUser;
  m_xfgWalletRpcPass = chainCfg.xfgWalletRpcPass;

  // Store view key for escrow funding derivation
  if (!chainCfg.xfgViewKeyHex.empty()) {
    Common::podFromHex(chainCfg.xfgViewKeyHex, m_makerViewSecretKey);
  }
}

SwapDaemon::~SwapDaemon() {
  stop();
  if (m_offerManager) {
    m_offerManager->shutdown();
  }
}

void SwapDaemon::start(uint16_t p2pPort, const std::string& p2pBind) {
  uint32_t currentHeight = 0;
  m_rpc.getHeight(currentHeight);

  // Derive escrow encryption key from maker wallet key (memory-hard KDF).
  // Never persisted — held only in m_db for this process lifetime.
  if (m_makerKeysSet) {
    std::string keyInput(Common::podToHex(m_makerSecretKey));
    keyInput += "::swap-escrow-enc-key";
    Crypto::cn_context ctx;
    Crypto::Hash derived;
    Crypto::cn_slow_hash(ctx, keyInput.data(), keyInput.size(), derived, 0, 0, 0);
    m_db.setEncryptionKey(std::string(reinterpret_cast<const char*>(derived.data), sizeof(derived.data)));
  }
  // NOTE: XFG_SWAP_ENC_KEY env var fallback removed for security.
  // The maker key is the only valid encryption key source.

  // Migrate terminal swaps to archive so the tick loop never loads them.
  for (const std::string& path : m_db.migrateTerminalSwaps())
    m_logger(Logging::WARNING) << "A record was left beside its archived one. It is kept, not acted on, at " << path;

  refreshHearthPrice();
  m_priceWorker.pollOnce(static_cast<int64_t>(std::time(nullptr)));
  m_priceWorker.start();

  recoverSwaps(currentHeight);

  // Start swap peer P2P (signed PeerMessage transport)
  if (p2pPort != 0) {
    m_p2p = std::make_unique<SwapP2P>(p2pPort, p2pBind, m_logger);
    m_p2p->setMessageCallback([this](const SwapMessage& msg) {
      onP2pMessage(msg);
    });
    if (m_p2p->start()) {
      m_logger(Logging::INFO) << "SwapP2P listening on " << p2pBind << ":" << p2pPort;
    } else {
      m_logger(Logging::ERROR) << "SwapP2P failed to start on " << p2pBind << ":" << p2pPort;
      m_p2p.reset();
    }
  }

  m_running.store(true);
  m_tickThread = std::thread(&SwapDaemon::tickLoop, this);
  m_logger(Logging::INFO) << "SwapDaemon tick thread started (interval=" << TICK_INTERVAL_SECS << "s)";
}

void SwapDaemon::recoverSwaps(uint32_t currentHeight) {
  std::vector<std::string> swapIds = m_db.listSwaps();
  int recovered = 0;
  int autoRefunded = 0;

  for (const auto& id : swapIds) {
    const std::string refusal = m_db.loadRefusal(id);
    if (!refusal.empty()) m_logger(Logging::ERROR) << refusal;
    SwapStateMachine sm;
    if (m_db.loadSwap(id, sm) && !sm.isTerminal()) {
      SwapState state = sm.currentState();
      const auto& params = sm.params();

      if ((state == SwapState::AFK_OFFER_LOCKED || state == SwapState::AFK_OFFER_ACCEPTED) &&
          params.xfgTimeoutHeight > 0 && currentHeight >= params.xfgTimeoutHeight) {
        m_logger(Logging::WARNING) << "AFK swap " << id << " timed out during offline — auto-refunding";
        // A held guard must not end the service: the tick tries again.
        try {
          refund(id);
          autoRefunded++;
        } catch (const SwapLockError& busy) {
          m_logger(Logging::WARNING) << busy.what();
        }
        continue;
      }

      m_logger(Logging::INFO) << "Recovered in-progress swap " << id
        << " state=" << swapStateToString(sm.currentState());
      recovered++;
    }
  }

  if (recovered > 0) {
    m_logger(Logging::INFO) << "Recovered " << recovered << " in-progress swap(s)";
  }
  if (autoRefunded > 0) {
    m_logger(Logging::INFO) << "Auto-refunded " << autoRefunded << " expired AFK swap(s)";
  }

  try {
    // Resubmit managed offers via swap relay
    if (m_offerManager && m_swapRelay) {
      m_offerManager->tick(currentHeight);
    }

    // Handle any swaps that expired while daemon was offline
    checkTimeouts();
  } catch (const SwapLockError& busy) {
    m_logger(Logging::WARNING) << busy.what();
  }
}

void SwapDaemon::stop() {
  const bool wasRunning = m_running.exchange(false);
  if (wasRunning) {
    m_tickCv.notify_all();
    if (m_tickThread.joinable()) {
      m_tickThread.join();
    }
    if (m_p2p) {
      m_p2p->stop();
      m_p2p.reset();
    }
  }
  m_priceWorker.stop();
  if (!wasRunning) return;
  m_logger(Logging::INFO) << "SwapDaemon tick thread stopped";
}

bool SwapDaemon::deliverPeerMessage(const PeerMessage& msg) {
  if (!m_p2p) {
    m_logger(Logging::WARNING) << "deliverPeerMessage: SwapP2P not running";
    return false;
  }
  SwapStateMachine sm;
  if (!m_db.loadSwap(msg.swapId, sm)) {
    m_logger(Logging::ERROR) << "deliverPeerMessage: unknown swap " << msg.swapId;
    return false;
  }
  const std::string& endpoint = sm.params().peerEndpoint;
  if (endpoint.empty()) {
    m_logger(Logging::WARNING) << "deliverPeerMessage: empty peerEndpoint for " << msg.swapId;
    return false;
  }
  SwapMessage wire;
  wire.type = SwapMsgType::PEER_PROTOCOL;
  wire.swapId = msg.swapId;
  wire.payload = serializePeerMessage(msg);
  if (!m_p2p->sendMessage(endpoint, wire)) {
    m_logger(Logging::ERROR) << "deliverPeerMessage: send failed to " << endpoint
      << " type=" << static_cast<int>(msg.type);
    return false;
  }
  m_logger(Logging::DEBUGGING) << "deliverPeerMessage: sent type="
    << static_cast<int>(msg.type) << " to " << endpoint;
  return true;
}

void SwapDaemon::onP2pMessage(const SwapMessage& msg) {
  // Accept PEER_PROTOCOL (full JSON) or legacy typed frames with JSON payload.
  if (msg.payload.empty()) return;
  PeerMessage peerMsg;
  if (!deserializePeerMessage(msg.payload, peerMsg)) {
    // Legacy: some frames may only carry payload fields; require full JSON.
    m_logger(Logging::WARNING) << "SwapP2P: dropped non-PeerMessage frame swapId="
      << msg.swapId << " type=" << static_cast<int>(msg.type);
    return;
  }
  if (peerMsg.swapId.empty())
    peerMsg.swapId = msg.swapId;
  bool handled = false;
  try {
    handled = handlePeerMessage(peerMsg);
  } catch (const SwapLockError& busy) {
    m_logger(Logging::WARNING) << busy.what();
  }
  if (!handled) {
    m_logger(Logging::WARNING) << "SwapP2P: handlePeerMessage rejected type="
      << static_cast<int>(peerMsg.type) << " swapId=" << peerMsg.swapId;
  }
}

void SwapDaemon::recordCompletedTrade(const SwapStateMachine& sm) {
  const auto& p = sm.params();
  if (p.xfgAmount == 0 || p.ctrAmount == 0) return;

  double rate = 0.0;
  double div = PriceOracle::ctrDivisor(p.pair);
  if (div > 0.0 && p.ctrAmount > 0) {
    double wholeCtr = p.ctrAmount.convert_to<double>() / div;
    if (wholeCtr > 0.0)
      rate = (static_cast<double>(p.xfgAmount) / 1e7) / wholeCtr;
  }
  // A zero divisor means the rate genuinely cannot be computed. recordCompletedSwap now
  // drops such trades so they cannot weight the TWAP as rate*volume == 0.
  if (rate <= 0.0) {
    m_logger(Logging::WARNING) << "SwapTrade: cannot compute rate for pair="
      << static_cast<int>(p.pair) << " (ctrAmount=" << p.ctrAmount
      << " divisor=" << div << "); excluded from the TWAP";
  }

  CompletedSwapTrade local;
  local.pair = p.pair;
  local.xfgAmount = p.xfgAmount;
  local.ctrAmount = p.ctrAmount;
  local.rate = rate;
  local.blockHeight = 0;
  local.timestamp = std::time(nullptr);
  m_oracle.recordCompletedSwap(local);

  // Node offer-relay TWAP only when attached (authenticated local path)
  if (m_swapRelay) {
    CryptoNote::SwapTradeRecord trade;
    trade.pair = static_cast<uint8_t>(p.pair);
    trade.xfgAmount = p.xfgAmount;
    trade.ctrAmountAtomic = atomicAmountToString(p.ctrAmount);
    if (!atomicAmountToUint64(p.ctrAmount, trade.ctrAmount))
      trade.ctrAmount = 0; // legacy numeric field is never truncated
    trade.rate = rate;
    trade.timestamp = static_cast<uint64_t>(local.timestamp);
    trade.blockHeight = 0;
    m_swapRelay->recordLocalTrade(trade);
  }
}

void SwapDaemon::refreshHearthPrice() {
  FuegoPrice livePrice;
  if (!m_rpc.getFuegoPrice(livePrice) || livePrice.xfgSpotUsd <= 0.0) return;
  m_oracle.setLiveXfgUsd(livePrice.xfgSpotUsd);
  const uint64_t marketValueCents =
      static_cast<uint64_t>(livePrice.xfgSpotUsd * 100.0);
  if (marketValueCents > 0) m_rpc.setXfgMarketValue(marketValueCents);
}

PairQuote SwapDaemon::currentPairQuote(SwapPair pair, bool refresh) {
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  if (refresh) {
    refreshHearthPrice();
    m_priceWorker.pollOnce(now);
  }

  PriceSnapshot snapshot;
  if (!m_priceWorker.snapshot(snapshot)) {
    PairQuote unavailable;
    unavailable.pair = static_cast<uint8_t>(pair);
    unavailable.status = QuoteStatus::MISSING_DATA;
    unavailable.reason = "price feeds have not produced a snapshot";
    return unavailable;
  }
  return buildPairQuote(static_cast<uint8_t>(pair), snapshot.primary,
                        &snapshot.secondary, m_oracle.getLiveXfgUsd(),
                        m_pricePolicy, now);
}

bool SwapDaemon::validateNewSwapRate(const SwapParams& params,
                                     std::string& reason, bool refresh) {
  const PairQuote quote = currentPairQuote(params.pair, refresh);
  if (!quote.newSwapAllowed || !quote.referenceRateOk) {
    reason = quote.reason.empty() ? quoteStatusToString(quote.status) : quote.reason;
    return false;
  }

  const auto* descriptor = swapPairDescriptor(params.pair);
  if (!descriptor || descriptor->decimals > 38 || params.ctrAmount == 0) {
    reason = "counterparty amount cannot be converted for the live price check";
    return false;
  }
  long double divisor = 1.0L;
  for (uint8_t i = 0; i < descriptor->decimals; ++i) divisor *= 10.0L;
  const long double wholeCounterparty =
      params.ctrAmount.convert_to<long double>() / divisor;
  const long double wholeXfg = static_cast<long double>(params.xfgAmount) / 1.0e7L;
  const double proposedRate = static_cast<double>(wholeXfg / wholeCounterparty);
  if (!withinRateGuard(proposedRate, quote.referenceRate)) {
    reason = "proposed rate is outside the live reference guard";
    return false;
  }
  reason.clear();
  return true;
}

void SwapDaemon::tickLoop() {
  while (m_running.load()) {
    // Wait for TICK_INTERVAL_SECS or until stop() wakes us
    std::unique_lock<std::mutex> lock(m_tickMutex);
    m_tickCv.wait_for(lock, std::chrono::seconds(TICK_INTERVAL_SECS),
                      [this]{ return !m_running.load(); });
    if (!m_running.load()) break;

    // Another process may hold a guard for long: this pass is then left out.
    try {
    // checkTimeouts handles refunds for all expired swaps
    checkTimeouts();

    // Process pending soft order requests from SwapOfferRelay
    if (m_swapRelay) {
      auto pendingRequests = m_swapRelay->getPendingSwapRequests();
      for (const auto& req : pendingRequests) {
        handleSwapRequest(req.offerId, req.amount, req.takerPubKey, req.proofOfFunds);
      }
    }

    refreshHearthPrice();

    // Auto-reprice managed offers
    if (m_offerManager) {
      uint32_t currentHeight = 0;
      m_rpc.getHeight(currentHeight);
      m_offerManager->tick(currentHeight);
    }

    // Prune stale taker history
    pruneTakerHistory();

    // Advance every non-terminal swap one step
    auto swapIds = m_db.listSwaps();
    for (const auto& id : swapIds) {
      std::lock_guard<SwapLock> swapLock(m_swapMutex);
      SwapStateMachine sm;
      if (!m_db.loadSwap(id, sm)) continue;
      if (sm.isTerminal()) continue;
      processSwap(sm);
    }
    } catch (const SwapLockError& busy) {
      m_logger(Logging::WARNING) << busy.what();
    }
  }
}

std::string SwapDaemon::generateSwapId() {
  struct {
    time_t timestamp;
    uint8_t random[32];
  } seed;

  seed.timestamp = std::time(nullptr);
  Crypto::generate_random_bytes(sizeof(seed.random), seed.random);

  Crypto::Hash hash;
  Crypto::cn_fast_hash(&seed, sizeof(seed), hash);

  return Common::toHex(hash.data, 16);
}

std::string SwapDaemon::resolveAddressOrAlias(const std::string& input) {
  if (input.empty()) return "";
  CryptoNote::AccountPublicAddress parsedAddr;
  uint64_t parsedPrefix = 0;
  const bool looksLikeAddress = CryptoNote::parseAccountAddressString(parsedPrefix, parsedAddr, input);
  const bool looksLikeAlias = !looksLikeAddress;
  if (looksLikeAlias) {
    std::string candidate = input;
    if (!candidate.empty() && candidate[0] == '@') candidate = candidate.substr(1);
    std::string resolved;
    if (m_rpc.resolveAlias(candidate, resolved)) {
      return resolved;
    }
  }
  return input; // treat as raw address
}

// Asked by new swaps only. A swap already saved on a closed pair carries on.
bool SwapDaemon::openForNewSwaps(uint8_t pair) const {
  return isExecutableSwapPair(pair) || m_pairsOpenedForTest.count(pair) != 0;
}

SwapDaemon::ChainReadiness SwapDaemon::getChainReadiness(SwapPair pair, SwapRole role, bool refresh) {
  ChainReadiness result;
  const auto* descriptor = swapPairDescriptor(pair);
  if (!descriptor) {
    result.error = "unknown pair id";
    return result;
  }
  if (!openForNewSwaps(descriptor->id)) {
    result.error = descriptor->support == SwapPairSupport::GATED
        ? "transport awaits its end-to-end gate" : "implementation is staged";
    return result;
  }
  if (m_network == "testnet" && descriptor->family != SwapChainFamily::EVM) {
    result.error = "testnet counterparty support is implemented only for configured EVM deployments";
    return result;
  }

  IChainClient* client = m_chainRegistry.getClient(pair);
  if (!client) {
    result.error = "chain client is not configured";
    return result;
  }
  result.configured = true;

  const auto now = std::chrono::steady_clock::now();
  const auto cacheKey = std::make_pair(pair, role);
  {
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    auto it = m_readinessCache.find(cacheKey);
    if (!refresh && it != m_readinessCache.end() &&
        now - it->second.checkedAt < std::chrono::seconds(60))
      return it->second.value;
  }

  result.error = client->readinessErrorFor(role);
  if (result.error.empty() && descriptor->family != SwapChainFamily::EVM) {
    uint64_t height = 0;
    if (!client->getCurrentHeight(height) || height == 0)
      result.error = "chain height query failed";
  }
  result.ready = result.error.empty();
  {
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    m_readinessCache[cacheKey] = {result, now};
  }
  return result;
}

// Gate A -- local escrow funding sufficiency.
//
// Fails CLOSED on purpose. An unreachable wallet RPC, an unparseable body or a missing
// `available` field all mean "cannot prove the funds are there", so this returns funded
// with an explanatory error rather than defaulting to funded. Getting that backwards
// would let a node advertise and accept swaps it cannot honour, which is exactly the
// failure this gate exists to prevent.
//
// `requiredAtomic` is the escrow amount; the protocol fee and a network fee are added by
// the caller so this stays a pure comparison.
SwapDaemon::FundingReadiness SwapDaemon::getFundingReadiness(uint64_t requiredAtomic,
                                                              bool refresh) {
  FundingReadiness result;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    if (!refresh && m_fundingCache.present &&
        now - m_fundingCache.checkedAt < std::chrono::seconds(30)) {
      // Serve the cached outcome either way. A cached failure must still short-circuit,
      // or a dead wallet RPC is re-issued once per offer per block.
      if (!m_fundingCache.ok) {
        result.funded = false;
        result.error = "wallet balance unavailable; cannot prove escrow funding";
        return result;
      }
      result.available = m_fundingCache.available;
      result.funded = result.available >= requiredAtomic;
      if (!result.funded) {
        result.error = "spendable XFG " + std::to_string(result.available) +
                       " is below the required " + std::to_string(requiredAtomic);
      }
      return result;
    }
  }

  uint64_t available = 0;
  if (!m_rpc.getSpendableBalance(available)) {
    result.funded = false;
    result.error = "wallet balance unavailable; cannot prove escrow funding";
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    // Cache the failure too. Still fails closed -- it just stops amplifying.
    m_fundingCache = FundingCacheEntry{true, false, 0, now};
    return result;
  }

  {
    std::lock_guard<std::mutex> lock(m_readinessMutex);
    m_fundingCache = FundingCacheEntry{true, true, available, now};
  }
  result.available = available;
  result.funded = available >= requiredAtomic;
  if (!result.funded) {
    result.error = "spendable XFG " + std::to_string(available) +
                   " is below the required " + std::to_string(requiredAtomic);
  }
  return result;
}

bool SwapDaemon::canStartNewSwap(SwapPair pair, SwapRole role, std::string* reason, bool refresh) {
  const ChainReadiness readiness = getChainReadiness(pair, role, refresh);
  if (!readiness.ready) {
    if (reason) *reason = readiness.error;
    return false;
  }

  // Gate A. OfferManager::tick consults this once per offer per block, so an offer is
  // withdrawn as soon as the wallet can no longer cover it, rather than the node
  // continuing to advertise a swap it would fail to fund. The smallest offer we could be
  // asked to honour is the floor check; the real amount is re-checked in initiate().
  // canStartNewSwap only knows the pair, not the amount, so this checks a floor: enough
  // to cover one network fee, i.e. the wallet is not empty or fully locked. The exact
  // amount is checked in initiate(), where params.xfgAmount is known. An earlier draft
  // computed a fee from a default-constructed SwapParams whose xfgAmount is 0, which
  // silently reduced this to a bare MIN_FEE.
  // Deliberately NOT forwarding `refresh`. OfferManager::tick calls this once per offer
  // per block and every existing call site passes refresh=true, which would turn the
  // 30s cache into dead code and put a wallet RPC on the block-processing hot path.
  // Only initiate() forces a fresh read, because that is where the exact amount is known
  // and the read must reflect it.
  if (role == SwapRole::ALICE) {
    if (reason) reason->clear();
    return true;
  }

  const FundingReadiness funding = getFundingReadiness(SwapTxBuilder::MIN_FEE, false);
  if (!funding.funded) {
    if (reason) *reason = funding.error;
    return false;
  }

  if (reason) reason->clear();
  return true;
}

bool SwapDaemon::hasConfirmedCounterpartyClaim(const SwapParams& params,
                                               IChainClient* client) {
  if (!client) return false;
  // EVM finality is the client's "finalized" read; a block depth proves nothing.
  if (isEvmPair(params.pair)) return client->hasConfirmedClaim(counterChainTerms(params));
  if (params.role == SwapRole::ALICE && client->hasConfirmedClaim(counterChainTerms(params)))
    return true;
  if (params.ctrClaimTxId.empty()) return false;
  ChainClientResult status;
  client->getTransactionDetails(params.ctrClaimTxId, status);
  const uint32_t required = params.requiredConfirmations
      ? params.requiredConfirmations : 6;
  return status.success && status.confirmed &&
         status.confirmations >= required &&
         (!params.useSpvVerification || status.spvVerified);
}

bool SwapDaemon::preparePeerIdentity(SwapParams& params) {
  static const Crypto::PublicKey ZERO{};
  if (std::memcmp(&params.peerSwapPubKey, &ZERO, sizeof(ZERO)) == 0) return true;
  if (std::memcmp(&params.expectedPeerSwapPubKey, &ZERO, sizeof(ZERO)) != 0 &&
      std::memcmp(&params.expectedPeerSwapPubKey, &params.peerSwapPubKey,
                  sizeof(ZERO)) != 0) return false;
  params.expectedPeerSwapPubKey = params.peerSwapPubKey;
  params.peerSwapPubKey = ZERO;
  return true;
}

bool SwapDaemon::initiate(SwapParams& params, SwapFundingState* funding) {
  const auto* amountDescriptor = swapPairDescriptor(params.pair);
  if (!amountDescriptor || params.xfgAmount == 0 || params.ctrAmount == 0 ||
      params.amountProtocolVersion != 2) {
    m_logger(Logging::ERROR) << "Invalid new-swap amount or amount protocol version";
    return false;
  }
  params.escrowFormat = EscrowFormat::NOTE_SPLIT;
  {
    std::string refusal = newSwapRefusalFromNode();
    if (refusal.empty()) refusal = noteSwapAmountRefusal(params);
    if (refusal.empty()) refusal = notePairRefusal(params.pair, params.requiredConfirmations
                                                                    ? params.requiredConfirmations : 6);
    uint32_t height = 0;
    if (refusal.empty() && m_rpc.getHeight(height))
      refusal = upgradeRefusal(params.xfgTimeoutHeight ? params.xfgTimeoutHeight : height + NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS);
    if (!refusal.empty()) {
      m_logger(Logging::ERROR) << refusal;
      return false;
    }
  }

  std::unique_lock<SwapLock> sale(m_saleMutex, std::defer_lock);
  if (params.role == SwapRole::BOB) sale.lock();

  // Gate A, exact amount. canStartNewSwap only proves the wallet is non-empty; this
  if (params.role == SwapRole::BOB) {
    if (params.xfgAmount > UINT64_MAX / 2) {
      m_logger(Logging::ERROR) << "Swap amount is too large; refusing";
      return false;
    }
    const SwapFundingState outputs = checkSwapFunding(params.xfgAmount, params.swapId);
    if (funding) *funding = outputs;
    if (!outputs.ready()) {
      m_logger(Logging::ERROR) << "Refusing to start swap: " << outputs.refusal;
      return false;
    }
    const FundingReadiness balance = getFundingReadiness(noteSwapFunderCost(params.xfgAmount), true);
    if (!balance.funded) {
      m_logger(Logging::ERROR) << "Refusing to start swap: " << balance.error;
      return false;
    }
  }
  if (amountDescriptor->family != SwapChainFamily::EVM &&
      params.ctrAmount > (std::numeric_limits<uint64_t>::max)()) {
    m_logger(Logging::ERROR) << "Counterparty amount exceeds native adapter range";
    return false;
  }
  if (!canStartNewSwap(params.pair, params.role, nullptr, true)) {
    m_logger(Logging::ERROR) << "Cannot initiate new swap for "
      << swapPairToString(params.pair) << ": chain client unavailable or not ready";
    return false;
  }
  std::string liveRateReason;
  if (!validateNewSwapRate(params, liveRateReason, true)) {
    m_logger(Logging::ERROR) << "Cannot initiate new swap for "
      << swapPairToString(params.pair) << ": " << liveRateReason;
    return false;
  }
  params.useSpvVerification = m_chainRegistry.getClient(params.pair)->usesSpvVerification();
  uint32_t currentHeight = 0;
  if (!m_rpc.getHeight(currentHeight)) {
    m_logger(Logging::ERROR) << "Cannot connect to fuegod";
    return false;
  }

  m_logger(Logging::INFO) << "Connected to fuegod at height " << currentHeight;

  params.ctrAddress = resolveAddressOrAlias(params.ctrAddress);

  if (params.swapId.empty()) {
    params.swapId = generateSwapId();
  }
  if (!isValidSwapId(params.swapId)) {
    m_logger(Logging::ERROR) << "Invalid swap ID";
    return false;
  }

  if (params.xfgTimeoutHeight == 0) {
    params.xfgTimeoutHeight = currentHeight + NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS;
  }

  // Timelock ordering: wall-clock comparison with per-chain block times.
  // XFG refund window must outlast the counterparty timeout by >= safety margin.
  {
    IChainClient* client = m_chainRegistry.getClient(params.pair);
    uint64_t ctrNow = 0;
    const bool ctrClockOk = client && client->getDeadlineClockNow(ctrNow) && ctrNow > 0;

    if (params.xfgTimeoutHeight <= currentHeight) {
      m_logger(Logging::ERROR) << "XFG timeout must be above the current height";
      return false;
    }

    const uint64_t minCtrBlockMs = minMsPerBlock(params.pair);
    const uint64_t maxCtrBlockMs = maxMsPerBlock(params.pair);
    if (minCtrBlockMs == 0 || maxCtrBlockMs < minCtrBlockMs) {
      m_logger(Logging::ERROR) << "Invalid block-time bounds for "
        << swapPairToString(params.pair);
      return false;
    }
    const uint64_t confirmations = params.requiredConfirmations
        ? params.requiredConfirmations : 6;
    const uint64_t maxUint64 = std::numeric_limits<uint64_t>::max();
    uint64_t minimumCtrTicks = 0;
    if (!minimumCounterpartyWindowTicks(
            params.pair, confirmations, minimumCtrTicks)) {
      m_logger(Logging::ERROR) << "Invalid counterparty claim-runway calculation";
      return false;
    }

    if (params.ctrDeadline == 0) {
      // Caller didn't specify a CTR timeout — auto-derive a safe one.
      // Start with 50% of the XFG window using the slow timing bound, then
      // raise it if needed to preserve a full claim runway at the fast bound.
      // The subsequent ordering check rejects catalogs whose bounds cannot
      // satisfy both sides of the invariant.
      if (!ctrClockOk) {
        m_logger(Logging::ERROR)
          << "ctr_deadline not set and the counterparty chain clock is unavailable — cannot auto-derive";
        return false;
      }
      const uint64_t xfgBlocks =
          static_cast<uint64_t>(params.xfgTimeoutHeight) - currentHeight;
      const uint64_t ctrTicks = defaultCounterLockTicks(params.pair, xfgBlocks, minimumCtrTicks);
      if (ctrNow > maxUint64 - ctrTicks) {
        m_logger(Logging::ERROR) << "Counterparty deadline overflow";
        return false;
      }
      params.ctrDeadline = ctrNow + ctrTicks;
      m_logger(Logging::INFO)
        << "Auto-derived ctr_deadline=" << params.ctrDeadline << " (" << deadlineClockName(params.pair)
        << "), " << ctrTicks << " ticks from now";
    }

    if (!ctrClockOk) {
      // Fail closed: never fund escrow without a verified wall-clock ordering.
      m_logger(Logging::ERROR)
        << "Cannot read the counterparty chain clock — refusing initiate (timelock check required)";
      return false;
    }
    if (ctrNow > maxUint64 - minimumCtrTicks ||
        params.ctrDeadline < ctrNow + minimumCtrTicks) {
      m_logger(Logging::ERROR)
        << "Counterparty deadline leaves less than the finality time plus the claim runway";
      return false;
    }
    const std::string timing =
        noteTimelockRefusal(params.pair, params.requiredConfirmations, currentHeight, params.xfgTimeoutHeight,
                            ctrNow, params.ctrDeadline);
    if (!timing.empty()) {
      m_logger(Logging::ERROR) << "Cannot initiate new swap for " << swapPairToString(params.pair) << ": " << timing;
      return false;
    }
  }

  // A current feed/Hearth quote already guarded this swap above. Once enough
  // completed trades exist, retain the local TWAP as an additional market check.
  if (m_oracle.getTwap(params.pair) > 0.0) {
    const RateCheck rc =
        m_oracle.validateSwapAmounts(params.pair, params.xfgAmount, params.ctrAmount);
    if (rc == RateCheck::BELOW_FLOOR) {
      m_logger(Logging::ERROR)
        << "Swap rate rejected by completed-trade TWAP. "
        << PriceOracle::rateCheckToString(rc);
      return false;
    }
    if (rc == RateCheck::ABOVE_MARKET) {
      m_logger(Logging::WARNING)
        << "Swap rate is outside the completed-trade TWAP band. Proceeding.";
    }
  }

  // ── PTLC negotiation ──
  {
    IChainClient* ctrClient = m_chainRegistry.getClient(params.pair);
    bool localPtlc = ctrClient && ctrClient->supportsPtlc();

    // A pair this node can lock by point never uses a hash lock (F33); the
    // peer's ADAPTOR_EXCHANGE is held to the same rule.
    const IChainClient::PointLockSupport pointSupport = pointLockSupport(params.pair);
    if (pointSupport == IChainClient::PointLockSupport::UNKNOWN) {
      m_logger(Logging::ERROR) << "Cannot tell whether " << swapPairToString(params.pair)
                               << " has its point lock; not starting a swap that might fall back to a hash lock";
      return false;
    }
    bool localPure = pointSupport == IChainClient::PointLockSupport::AVAILABLE;
    if (isEvmPair(params.pair) && !localPure) {
      m_logger(Logging::ERROR) << swapPairToString(params.pair)
                               << " swaps need the pinned PointTimelock; not starting";
      return false;
    }
    if (isPtlcNativePair(params.pair)) localPtlc = true;
    if (localPure) {
      params.lockType = SwapLockType::PTLC;
      m_logger(Logging::INFO) << "PTLC negotiation: point lock available → PTLC";
    } else if (params.lockType == SwapLockType::HTLC) {
      if (localPtlc) {
        // Phase 1: bridge mode (point off-chain + hash on-chain) preserves privacy via DLEQ decorrelation.
        // Pure PTLC (scriptless Taproot with adaptor verify) lands in Phase 2/4 behind flag.
        params.lockType = SwapLockType::PTLC_HTLC_BRIDGE;
        m_logger(Logging::INFO) << "PTLC negotiation: CTR " << swapPairToString(params.pair) << " supports PTLC → BRIDGE (Phase1)";
      } else {
        // XFG escrow is always PTLC; CTR HTLC → bridge mode (preserves privacy via DLEQ + point commitment)
        if (params.requirePtlc) {
          m_logger(Logging::ERROR) << "requirePtlc=true but CTR chain " << swapPairToString(params.pair) << " does not support PTLC — aborting (no downgrade)";
          return false;
        }
        params.lockType = SwapLockType::PTLC_HTLC_BRIDGE;
        m_logger(Logging::INFO) << "PTLC negotiation: CTR " << swapPairToString(params.pair) << " HTLC-only → PTLC_HTLC_BRIDGE";
      }
      // Native adaptor-only pairs stay PTLC
      if (isPtlcNativePair(params.pair)) params.lockType = SwapLockType::PTLC;
    }
  }

  // ── Adaptor sig step 1: generate swap keypair ──
  // If the caller pre-set a keypair (e.g. an AFK taker injecting the
  // identity it published in /requestswap so the maker's expected-key
  // binding matches), use it instead of generating a fresh one.
  static const Crypto::PublicKey ZERO_PK{};
  if (std::memcmp(&params.ourSwapPubKey, &ZERO_PK, sizeof(ZERO_PK)) == 0) {
    adaptor_generate_keys(params);
  } else {
    Crypto::PublicKey derived;
    if (!Crypto::secret_key_to_public_key(params.ourSwapSecKey, derived) ||
        std::memcmp(&derived, &params.ourSwapPubKey, sizeof(derived)) != 0) {
      m_logger(Logging::ERROR) << "Pre-set swap keypair mismatch — refusing initiate";
      return false;
    }
  }

  m_logger(Logging::DEBUGGING) << "Generated swap keypair: "
    << Common::podToHex(params.ourSwapPubKey);

  // A supplied peer key is an expected identity, not a completed exchange.
  // Keep peerSwapPubKey empty until the signed KEY_EXCHANGE arrives; otherwise
  // handlePeerMessage sees the first real exchange as a duplicate.
  {
    static const Crypto::PublicKey ZERO{};
    if (!preparePeerIdentity(params)) {
      m_logger(Logging::ERROR) << "Conflicting expected and pre-bound peer swap keys";
      return false;
    }
    if (std::memcmp(&params.expectedPeerSwapPubKey, &ZERO, sizeof(ZERO)) == 0) {
      m_logger(Logging::WARNING)
        << "No expectedPeerSwapPubKey set — first KEY_EXCHANGE will bind any valid signer "
           "(set expected_peer_pubkey on initiate for anti-griefing)";
    } else {
      m_logger(Logging::INFO) << "  Expected peer pubkey bound: "
        << Common::podToHex(params.expectedPeerSwapPubKey);
    }
  }

  SwapStateMachine sm(params);

  if (!m_db.saveSwap(sm)) {
    m_logger(Logging::ERROR) << "Failed to save swap to database";
    return false;
  }
  if (sale) sale.unlock();

  // Deliver our KEY_EXCHANGE so peer can bind us (they should set us as expected).
  sendKeyExchange(params);

  m_logger(Logging::INFO) << "Swap initiated: " << params.swapId;
  m_logger(Logging::INFO) << "  Pair: XFG/" << swapPairToString(params.pair);
  m_logger(Logging::INFO) << "  Role: " << (params.role == SwapRole::BOB ? "BOB (selling XFG)" : "ALICE (buying XFG)");
  m_logger(Logging::DEBUGGING) << "  XFG amount: " << params.xfgAmount << " atomic";
  m_logger(Logging::DEBUGGING) << "  CTR amount: " << params.ctrAmount << " atomic";
  m_logger(Logging::INFO) << "  Timeout height: " << params.xfgTimeoutHeight;
  if (params.role == SwapRole::BOB)
    m_logger(Logging::INFO) << "  Give the buyer this line: " << params.swapId << " " << params.xfgTimeoutHeight
                            << " " << params.ctrDeadline;
  m_logger(Logging::INFO) << "  Our swap pubkey (give to peer as expected_peer_pubkey): "
    << Common::podToHex(params.ourSwapPubKey);
  m_logger(Logging::INFO) << "  Share this swap ID with your counterparty: " << params.swapId;

  return true;
}

void SwapDaemon::sendKeyExchange(const SwapParams& params) {
  if (params.peerEndpoint.empty()) return;
  PeerMessage kx;
  kx.type = PeerMessageType::KEY_EXCHANGE;
  kx.swapId = params.swapId;
  kx.keyExchange.swapPubKey = params.ourSwapPubKey;
  kx.keyExchange.amountProtocolVersion = 2;
  kx.keyExchange.pair = params.pair;
  kx.keyExchange.xfgAmount = params.xfgAmount;
  kx.keyExchange.ctrAmount = params.ctrAmount;
  if (signPeerMessage(kx, params.ourSwapPubKey, params.ourSwapSecKey) && !deliverPeerMessage(kx))
    m_logger(Logging::WARNING) << "KEY_EXCHANGE delivery failed — peer may connect later";
}

bool SwapDaemon::sendAdaptorExchange(const SwapParams& params) {
  if (params.peerEndpoint.empty()) return true;
  PeerMessage ax;
  ax.type = PeerMessageType::ADAPTOR_EXCHANGE;
  ax.swapId = params.swapId;
  ax.adaptorExchange.adaptorPoint = params.adaptorPoint;
  ax.adaptorExchange.adaptorDleqQ = params.adaptorDleqQ;
  ax.adaptorExchange.dleqProof = params.adaptorDleqProof;
  const bool pointLocked = params.lockType == SwapLockType::PTLC && !isPtlcNativePair(params.pair);
  ax.adaptorExchange.htlcHashLock = pointLocked ? Crypto::Hash{} : params.hashLock;
  ax.adaptorExchange.lockType = params.lockType;
  // ptlcPoint duplicates T for pure PTLC; keep zero for HTLC.
  std::memset(&ax.adaptorExchange.ptlcPoint, 0, sizeof(ax.adaptorExchange.ptlcPoint));
  if (params.lockType == SwapLockType::PTLC || params.lockType == SwapLockType::PTLC_HTLC_BRIDGE)
    ax.adaptorExchange.ptlcPoint = isZeroPubKey(params.ptlcPoint) ? params.adaptorPoint : params.ptlcPoint;
  ax.adaptorExchange.requirePtlc = params.requirePtlc;
  // Cross-curve secp point T_secp = t·G_secp for counterparty-chain PTLC
  ax.adaptorExchange.secpPubHex = params.secpPubHex;
  if (IChainClient* ctrClient = m_chainRegistry.getClient(params.pair))
    ax.adaptorExchange.ctrClaimPubKeyHex = ctrClient->getClaimPubKey();
  if (pointLocked && !adaptor_prove_cross_curve(params, ax.adaptorExchange.crossCurveProof)) {
    m_logger(Logging::ERROR) << "Cannot prove the cross-curve binding of T; ADAPTOR_EXCHANGE not sent";
    return false;
  }
  signPeerMessage(ax, params.ourSwapPubKey, params.ourSwapSecKey);
  if (!deliverPeerMessage(ax))
    m_logger(Logging::WARNING) << "ADAPTOR_EXCHANGE delivery failed — peer may retry later";
  return true;
}

SwapDaemon::AcceptResult SwapDaemon::accept(const std::string& swapId) {
  std::lock_guard<SwapLock> sale(m_saleMutex);
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm)) {
    const std::string msg = "Swap not found: " + swapId;
    m_logger(Logging::ERROR) << msg;
    return {false, msg};
  }

  if (sm.currentState() != SwapState::INITIATED &&
      sm.currentState() != SwapState::AFK_OFFER_LOCKED) {
    const std::string msg = std::string("Swap is not in a state that can be accepted (current: ")
                            + swapStateToString(sm.currentState()) + ")";
    m_logger(Logging::ERROR) << msg;
    return {false, msg};
  }

  sm.params().escrowFormat = EscrowFormat::NOTE_SPLIT;
  {
    std::string refusal = newSwapRefusalFromNode();
    if (refusal.empty()) refusal = noteSwapAmountRefusal(sm.params());
    if (refusal.empty()) refusal = upgradeRefusal(sm.params().xfgTimeoutHeight);
    if (!refusal.empty()) {
      m_logger(Logging::ERROR) << refusal;
      return {false, refusal};
    }
  }
  if (sm.params().role == SwapRole::BOB) {
    const SwapFundingState outputs = checkSwapFunding(sm.params().xfgAmount, swapId);
    if (!outputs.ready()) {
      m_logger(Logging::ERROR) << outputs.refusal;
      return {false, outputs.refusal, outputs};
    }
  }
  if (!canStartNewSwap(sm.params().pair, sm.params().role, nullptr, true)) {
    const std::string msg = "Counterparty chain is unavailable or not ready for new swaps";
    m_logger(Logging::ERROR) << msg;
    return {false, msg};
  }
  std::string liveRateReason;
  if (!validateNewSwapRate(sm.params(), liveRateReason, true)) {
    const std::string msg = "Live price policy rejected swap acceptance: " + liveRateReason;
    m_logger(Logging::ERROR) << msg;
    return {false, msg};
  }
  
  auto& params = sm.params();
  params.useSpvVerification = m_chainRegistry.getClient(params.pair)->usesSpvVerification();
  std::string warning = "";

  // Peer identity: if already bound, lock expected to that key.
  // If expected is set and peer is set, they must match.
  {
    static const Crypto::PublicKey ZERO{};
    const bool hasPeer = std::memcmp(&params.peerSwapPubKey, &ZERO, sizeof(ZERO)) != 0;
    const bool hasExpected = std::memcmp(&params.expectedPeerSwapPubKey, &ZERO, sizeof(ZERO)) != 0;
    if (hasPeer && !hasExpected) {
      params.expectedPeerSwapPubKey = params.peerSwapPubKey;
      m_logger(Logging::INFO) << "  Locked expectedPeerSwapPubKey from bound peer";
    } else if (hasPeer && hasExpected &&
               std::memcmp(&params.peerSwapPubKey, &params.expectedPeerSwapPubKey,
                           sizeof(Crypto::PublicKey)) != 0) {
      const std::string msg = "peerSwapPubKey does not match expectedPeerSwapPubKey — refusing accept";
      m_logger(Logging::ERROR) << msg;
      return {false, msg};
    }
  }

  uint32_t currentHeight = 0;
  m_rpc.getHeight(currentHeight);
  
    // AFK Safety Check: Check remaining time of Maker's lock
    if (sm.currentState() == SwapState::AFK_OFFER_LOCKED) {
      uint32_t currentHeight = 0;
      if (!m_rpc.getHeight(currentHeight)) {
        m_logger(Logging::ERROR) << "Cannot query fuegod height";
        return {false, ""};
      }
      
      // Fuego block time = 480s (8 min). 1 hour = 7.5 blocks. Use 8 blocks as safe minimum.
      int32_t remainingBlocks = static_cast<int32_t>(params.xfgTimeoutHeight) - currentHeight;
      
      if (remainingBlocks < 8) {
        m_logger(Logging::ERROR) << "AFK offer expired or too close to expiry (" 
                                 << remainingBlocks << " blocks left). Acceptance rejected.";
        return {false, ""};
      }
      
      if (remainingBlocks < 64) { // 8 hours = 64 blocks (8 * 8)
        double remainingHrs = remainingBlocks / 7.5;
        warning = "This offer is under 8 hours from expiry. Please be aware you only have " 
                  + std::to_string(remainingHrs) + " hours to claim your funds before maker has access to funds again to initiate a refund.";
      }
    }


  // Timelock ordering check
  {
    if (params.ctrDeadline == 0) {
      const std::string msg = "ctr_deadline not set in offer — cannot verify timelock ordering";
      m_logger(Logging::ERROR) << msg;
      return {false, msg};
    }
    IChainClient* client = m_chainRegistry.getClient(params.pair);
    uint64_t ctrNow = 0;
    if (!client || !client->getDeadlineClockNow(ctrNow) || ctrNow == 0) {
      const std::string msg = "Cannot read the counterparty chain clock — refusing accept (timelock check required)";
      m_logger(Logging::ERROR) << msg;
      return {false, msg};
    }
    std::string msg = notePairRefusal(params.pair, params.requiredConfirmations ? params.requiredConfirmations : 6);
    if (msg.empty())
      msg = noteTimelockRefusal(params.pair, params.requiredConfirmations, currentHeight, params.xfgTimeoutHeight,
                                ctrNow, params.ctrDeadline);
    if (!msg.empty()) {
      m_logger(Logging::ERROR) << msg;
      return {false, msg};
    }
  }
  
  // ── Adaptor sig step 2: key aggregation ──
  if (!adaptor_key_aggregate(params)) {
    m_logger(Logging::ERROR) << "Musig2 key aggregation failed";
    return {false, ""};
  }
  
  m_logger(Logging::DEBUGGING) << "Musig2 escrow key: "
    << Common::podToHex(params.escrowPubKey);

  if (params.role == SwapRole::BOB) {
    if (!adaptor_generate_adaptor(params, params.escrowPubKey)) {
      m_logger(Logging::ERROR) << "Adaptor point generation failed";
      return {false, ""};
    }
    m_logger(Logging::DEBUGGING) << "Adaptor point T: "
      << Common::podToHex(params.adaptorPoint);
    // Mirror adaptorPoint into ptlcPoint for PTLC/BRIDGE modes
    if ((params.lockType == SwapLockType::PTLC || params.lockType == SwapLockType::PTLC_HTLC_BRIDGE) &&
        isZeroPubKey(params.ptlcPoint)) {
      params.ptlcPoint = params.adaptorPoint;
    }
  }
  
  SwapState newState = (sm.currentState() == SwapState::AFK_OFFER_LOCKED) 
                       ? SwapState::AFK_OFFER_ACCEPTED 
                       : SwapState::ADAPTOR_KEYS_EXCHANGED;

  if (!sm.transition(newState)) {
    m_logger(Logging::ERROR) << "State transition failed to " << swapStateToString(newState);
    return {false, ""};
  }
  
  if (!m_db.saveSwap(sm)) {
    m_logger(Logging::ERROR) << "Failed to save swap state";
    return {false, ""};
  }

   // Bob delivers T + DLEQ + H(t) (+ PTLC point/lockType) so Alice can lock CTR without learning t.
  if (params.role == SwapRole::BOB && !sendAdaptorExchange(params))
    return {false, "cross-curve proof failed"};
  
  m_logger(Logging::INFO) << "Swap " << swapId << " -> " << swapStateToString(sm.currentState());
  return {true, warning};
}


void SwapDaemon::checkStuckSwaps() {
  time_t now = std::time(nullptr);
  for (const auto& id : m_db.listSwaps()) {
    SwapStateMachine sm;
    if (!m_db.loadSwap(id, sm)) continue;
    if (sm.isTerminal()) continue;

    time_t age = now - sm.updatedAt();
    int threshold = (sm.currentState() >= SwapState::ADAPTOR_ESCROW_FUNDED)
      ? SWAP_STUCK_THRESHOLD_ESCROW_SECS
      : SWAP_STUCK_THRESHOLD_KEYS_SECS;

    if (age > threshold) {
      m_logger(Logging::WARNING) << "Swap " << id
        << " stuck in state " << swapStateToString(sm.currentState())
        << " for " << age << "s — consider cooperative refund";
    }
  }
}

// Records this version refuses to load are repeated, since nothing else will
// act on them.
void SwapDaemon::listRefusedRecords() {
  static constexpr time_t REPEAT_SECONDS = 3600;
  const time_t now = std::time(nullptr);
  if (m_refusalsListedAt != 0 && now - m_refusalsListedAt < REPEAT_SECONDS) return;
  m_refusalsListedAt = now;
  for (const auto& id : m_db.listSwaps()) {
    const std::string refusal = m_db.loadRefusal(id);
    if (!refusal.empty()) m_logger(Logging::ERROR) << refusal;
  }
}

bool SwapDaemon::checkTimeouts() {
  std::lock_guard<SwapLock> lock(m_swapMutex);
  listRefusedRecords();
  uint32_t currentHeight = 0;
  if (!m_rpc.getHeight(currentHeight)) {
    m_logger(Logging::ERROR) << "Cannot query fuegod height";
    return false;
  }

  auto swapIds = m_db.listSwaps();
  bool anyExpired = false;

  for (const auto& swapId : swapIds) {
    SwapStateMachine sm;
    if (!m_db.loadSwap(swapId, sm)) continue;
    if (!keepUnsavedLock(sm)) continue;
    applyUnsavedClaim(sm);
    if (sm.isTerminal()) continue;

    const auto& params = sm.params();

    // Alice's counterparty lock expires before the XFG escrow. Check its own
    // chain clock so she can recover that lock without waiting for XFG time.
    SwapState current = sm.currentState();
    if (params.role == SwapRole::ALICE && params.ctrDeadline > 0 &&
        !params.ctrLockTxId.empty() &&
        (!params.adaptorSecretReceived || params.ctrRefundSubmitted) &&
        (current == SwapState::ADAPTOR_CTR_LOCKED ||
         current == SwapState::ADAPTOR_WAITING_SPV ||
         current == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV)) {
      auto* client = m_chainRegistry.getClient(params.pair);
      uint64_t ctrNow = 0;
      if (client && client->getRefundClockNow(ctrNow) && ctrNow >= params.ctrDeadline) {
        refund(swapId);
        anyExpired = true;
        continue;
      }
    }

    if (params.xfgTimeoutHeight > 0 && currentHeight >= params.xfgTimeoutHeight) {

      // v11+ escrow swaps refund unilaterally: the maker's signed refund
      // needs no peer cooperation, so execute it automatically at timeout.
      if (params.role == SwapRole::BOB &&
          (current == SwapState::ADAPTOR_ESCROW_FUNDED ||
           current == SwapState::ADAPTOR_PRESIGS_READY ||
           current == SwapState::ADAPTOR_CTR_LOCKED ||
           current == SwapState::ADAPTOR_WAITING_SPV ||
           current == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV)) {
        static const Crypto::Hash ZERO_HASH{};
        if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) != 0) {
          m_logger(Logging::WARNING) << "Swap " << swapId
            << " XFG timeout reached at height " << currentHeight
            << " — executing unilateral escrow refund.";
          refund(swapId);
          anyExpired = true;
          continue;
        }
      }

      // Legacy cooperative-only escrows: log the manual refund opportunity.
      if ((current == SwapState::ADAPTOR_ESCROW_FUNDED ||
           current == SwapState::ADAPTOR_PRESIGS_READY) &&
          params.role == SwapRole::BOB) {
        m_logger(Logging::WARNING) << "Swap " << swapId
          << " XFG timeout reached at height " << currentHeight
          << " — call 'refund " << swapId << "' to initiate cooperative refund.";
        anyExpired = true;
      }

      if (current == SwapState::AFK_OFFER_LOCKED ||
          current == SwapState::AFK_OFFER_ACCEPTED) {
        uint32_t threshold = (params.xfgTimeoutHeight > currentHeight)
                             ? (params.xfgTimeoutHeight - currentHeight) : 0;
        if (threshold < 2) {
          m_logger(Logging::WARNING) << "AFK swap " << swapId
            << " timeout imminent at height " << currentHeight
            << " (deadline: " << params.xfgTimeoutHeight << ") — attempting auto-refund";
          refund(swapId);
        } else {
          m_logger(Logging::INFO) << "AFK swap " << swapId
            << " state=" << swapStateToString(current)
            << " remaining=" << threshold << " blocks";
        }
      }
    }
  }

  if (!anyExpired) {
    m_logger(Logging::DEBUGGING) << "No swaps timed out at height " << currentHeight;
  }

  checkStuckSwaps();

  return true;
}

bool SwapDaemon::processSwap(const std::string& swapId) {
  std::lock_guard<SwapLock> lock(m_swapMutex);
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm)) {
    const std::string refusal = m_db.loadRefusal(swapId);
    m_logger(Logging::ERROR) << (refusal.empty() ? "Swap not found: " + swapId : refusal);
    return false;
  }
  return processSwap(sm);
}

// ── Escrow funding ─────────────────────────────────────────────────────────

bool SwapDaemon::verifyEscrowFunding(const SwapParams& params) {
  std::vector<TxOutputInfo> outputs;
  if (!m_rpc.getTransactionOutputs(Common::podToHex(params.escrowTxHash), outputs))
    return false;
  for (size_t i = 0; i < outputs.size(); ++i) {
    if (outputs[i].amount == params.xfgAmount &&
        std::memcmp(&outputs[i].targetKey, &params.escrowPubKey,
                    sizeof(Crypto::PublicKey)) == 0) {
      return true;
    }
  }
  return false;
}

// Resolve escrow output global index into params.escrowOutputIndex (mutable).
// Returns true if already set or successfully resolved.
bool SwapDaemon::resolveEscrowGlobalIndex(SwapParams& params) {
  if (params.escrowOutputIndex != 0) return true;
  std::vector<TxOutputInfo> outs;
  if (!m_rpc.getTransactionOutputs(Common::podToHex(params.escrowTxHash), outs))
    return false;
  for (const auto& o : outs) {
    if (o.amount != params.xfgAmount) continue;
    if (std::memcmp(&o.targetKey, &params.escrowPubKey, sizeof(Crypto::PublicKey)) != 0)
      continue;
    std::vector<RandomOutputEntry> candidates;
    if (!m_rpc.getRandomOutputs(params.xfgAmount, 200, candidates)) return false;
    for (const auto& c : candidates) {
      if (std::memcmp(&c.outKey, &params.escrowPubKey, sizeof(Crypto::PublicKey)) == 0) {
        params.escrowOutputIndex = static_cast<uint32_t>(c.globalIndex);
        return true;
      }
    }
  }
  return false;
}

// ── Per-state handlers (extracted from processSwap in commit b6d82cad's refactor) ──

namespace {

bool isZeroPubNonce(const Crypto::Musig2PubNonce& n) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&n);
  for (size_t i = 0; i < sizeof(Crypto::Musig2PubNonce); ++i) if (p[i]) return false;
  return true;
}

bool isZeroPartialSig(const Crypto::Musig2PartialSig& s) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
  for (size_t i = 0; i < sizeof(Crypto::Musig2PartialSig); ++i) if (p[i]) return false;
  return true;
}

} // anonymous namespace

bool SwapDaemon::handleEscrowFunded(SwapStateMachine& sm, uint32_t currentHeight) {
  (void)currentHeight;
  SwapParams& params = sm.params();
  m_logger(Logging::INFO) << "  Escrow funded (tx: "
    << Common::podToHex(params.escrowTxHash) << ").";
  // Do NOT mutate xfgAmount after funding. The on-chain escrow output amount is fixed
  // at fund time; post-hoc surcharge broke amount matching for decoy selection and

  static const Crypto::Hash ZERO_HASH{};
  if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) == 0) {
    m_logger(Logging::WARNING)
      << "  Escrow funded state reached with unknown escrow tx hash — waiting for ESCROW_FUNDED";
    return true;
  }

  // Bob: notify Alice of the escrow tx hash (she cannot derive it otherwise).
  if (params.role == SwapRole::BOB && !params.escrowFundedSent) {
    PeerMessage ef;
    ef.type = PeerMessageType::ESCROW_FUNDED;
    ef.swapId = params.swapId;
    ef.escrowFunded.escrowTxHash = params.escrowTxHash;
    if (signPeerMessage(ef, params.ourSwapPubKey, params.ourSwapSecKey) &&
        deliverPeerMessage(ef)) {
      m_logger(Logging::INFO) << "  Delivered ESCROW_FUNDED to peer";
    } else {
      m_logger(Logging::WARNING) << "  ESCROW_FUNDED delivery failed — will retry next tick";
      return true;
    }
    params.escrowFundedSent = true;
    m_db.saveSwap(sm);
    return true;
  }

  // ── Step 4a: generate our Musig2 nonce exactly once ──
  // Persist BEFORE sending. If the daemon crashes after the send, the reloaded
  // swap re-sends the SAME nonce (idempotent) instead of generating a new one
  // (regeneration after send = nonce-reuse class private-key leak).
  if (!params.musig2.nonceGenerated) {
    adaptor_nonce_generate(params);
    if (!m_db.saveSwap(sm)) {
      m_logger(Logging::ERROR) << "  Failed to persist generated nonce — not sending";
      return false;
    }
    m_logger(Logging::INFO) << "  Generated Musig2 nonce (persisted before send)";
  }

  // ── Step 4b: (re)send our public nonce until the peer's nonce arrives ──
  // No one-shot gate: delivery is fire-and-forget, so re-send every tick.
  // Re-sending the SAME nonce is idempotent for the peer.
  if (isZeroPubNonce(params.musig2.peerPubNonce)) {
    PeerMessage ne;
    ne.type = PeerMessageType::NONCE_EXCHANGE;
    ne.swapId = params.swapId;
    ne.nonceExchange.pubNonce = params.musig2.ourPubNonce;
    if (!signPeerMessage(ne, params.ourSwapPubKey, params.ourSwapSecKey) ||
        !deliverPeerMessage(ne)) {
      m_logger(Logging::WARNING) << "  NONCE_EXCHANGE delivery failed — will retry next tick";
    } else if (!params.musig2.nonceSent) {
      params.musig2.nonceSent = true;
      m_db.saveSwap(sm);
      m_logger(Logging::INFO) << "  Sent NONCE_EXCHANGE to peer";
    }
    m_logger(Logging::INFO) << "  Waiting for peer Musig2 nonce...";
    return true;
  }

  // ── Step 4c: initialize the session (deterministic — same on both sides) ──
  // Use the adaptor-enabled session (R_combined includes T): Bob's partial sig
  // is offset by T, so Alice can complete it only after t is revealed — the
  // adaptor-signature atomicity guarantee behind the pre-sig round.
  if (!params.musig2.sessionInitialized) {
    Crypto::Hash sessionMsg = claimSessionMessage(params);
    static const Crypto::Hash ZERO_HASH{};
    if (std::memcmp(&sessionMsg, &ZERO_HASH, sizeof(sessionMsg)) == 0) {
      m_logger(Logging::ERROR) << "  Claim session message derivation failed";
      return false;
    }
    if (!adaptor_session_init(params, sessionMsg, /*use_adaptor=*/true)) {
      m_logger(Logging::ERROR) << "  Musig2 session init failed (invalid nonce/key)";
      return false;
    }
    params.musig2.sessionInitialized = true;
    m_db.saveSwap(sm);
  }

  // ── Step 4d: create our partial sig exactly once (consumes + zeroes nonce) ──
  if (!params.musig2.partialSigGenerated) {
    if (!adaptor_partial_sign(params)) {
      // Zero-nonce guard or nonce-already-consumed: fail closed. Never sign
      // with a lost/zeroed nonce — that leaks our swap key. The swap will be
      // stuck here until the operator refunds at timelock.
      m_logger(Logging::ERROR)
        << "  Musig2 partial sign failed (nonce missing or already consumed) — failing closed";
      return false;
    }
    // Set the flag BEFORE persisting: if the save fails, the in-memory truth
    // (sig created, nonce consumed) must still prevent a re-sign attempt.
    params.musig2.partialSigGenerated = true;
    // Save immediately: serialize() now writes the consumed (zeroed) nonce, so
    // a crash between sign and send cannot resurrect the nonce for re-signing.
    if (!m_db.saveSwap(sm)) {
      m_logger(Logging::ERROR) << "  Failed to persist partial sig — not sending";
      return false;
    }
    m_logger(Logging::INFO) << "  Created Musig2 partial sig";
  }

  // ── Step 4e: (re)send our partial sig until the state advances ──
  // No one-shot gate: if the frame was dropped, the peer's tick keeps
  // re-sending its own messages too; ours must keep flowing as well.
  // Re-sending the SAME partial sig is idempotent for the peer.
  if (sm.currentState() < SwapState::ADAPTOR_PRESIGS_READY) {
    PeerMessage ps;
    ps.type = PeerMessageType::PARTIAL_SIG;
    ps.swapId = params.swapId;
    ps.partialSig.partialSig = params.musig2.ourPartialSig;
    if (!signPeerMessage(ps, params.ourSwapPubKey, params.ourSwapSecKey) ||
        !deliverPeerMessage(ps)) {
      m_logger(Logging::WARNING) << "  PARTIAL_SIG delivery failed — will retry next tick";
    } else if (!params.musig2.partialSigSent) {
      params.musig2.partialSigSent = true;
      m_db.saveSwap(sm);
      m_logger(Logging::INFO) << "  Sent PARTIAL_SIG to peer";
    }
  }

  // ── Step 4f: peer partial sig arrived early (while we were still in
  // ADAPTOR_KEYS_EXCHANGED, its transition was rejected but the sig was
  // persisted). Verify now and advance. ──
  if (!isZeroPartialSig(params.musig2.peerPartialSig) &&
      !params.musig2.peerPartialSigVerified) {
    if (!params.musig2.sessionInitialized) {
      Crypto::Hash sessionMsg = claimSessionMessage(params);
      static const Crypto::Hash ZERO_HASH{};
      if (std::memcmp(&sessionMsg, &ZERO_HASH, sizeof(sessionMsg)) == 0) {
        m_logger(Logging::ERROR) << "  Claim session message derivation failed";
        return false;
      }
      if (!adaptor_session_init(params, sessionMsg, /*use_adaptor=*/true)) {
        m_logger(Logging::ERROR) << "  Session init failed while catching up peer partial sig";
        return false;
      }
      params.musig2.sessionInitialized = true;
    }
    if (adaptor_partial_verify(params)) {
      params.musig2.peerPartialSigVerified = true;
      if (!sm.transition(SwapState::ADAPTOR_PRESIGS_READY)) {
        m_logger(Logging::ERROR) << "  PRESIGS_READY transition rejected — state anomaly";
        return false;
      }
      m_db.saveSwap(sm);
      m_logger(Logging::INFO)
        << "  Peer partial sig verified (arrived early). -> ADAPTOR_PRESIGS_READY";
      return true;
    }
    // Invalid pending sig: clear it so the peer's retry (it re-sends every
    // tick) is not blocked by the conflicting-duplicate guard.
    m_logger(Logging::ERROR) << "  Stored peer partial sig failed verification — clearing for retry";
    std::memset(&params.musig2.peerPartialSig, 0, sizeof(params.musig2.peerPartialSig));
    m_db.saveSwap(sm);
    return true;
  }

  // State advance to ADAPTOR_PRESIGS_READY happens in handlePeerMessage on
  // receipt of the peer's verified partial sig.
  m_logger(Logging::INFO) << "  Pre-sigs exchanged — waiting for peer partial sig verification.";
  return true;
}

bool SwapDaemon::handlePreSigsReady(SwapStateMachine& sm) {
  SwapParams& params = sm.params();

  // Alice-locks model (standard HTLC atomic swap with adaptor secret on Bob):
  //   Alice (has CTR) locks CTR with H(t); Bob (has t) claims CTR revealing t.
  //   Alice extracts t on-chain and Bob spends XFG to Alice.
  if (params.role == SwapRole::ALICE) {
    m_logger(Logging::INFO) << "  Pre-sigs ready. Alice locking counterparty ("
      << swapPairToString(params.pair) << ") with H(t)...";

    // Hard-gate: must have verified adaptor point + H(t) before locking value.
    // XMR is adaptor-only (shared-address escrow): no on-chain hashlock, so
    // only the adaptor point gate applies.
    {
      static const Crypto::PublicKey ZERO_PK{};
      static const Crypto::Hash ZERO_H{};
      if (std::memcmp(&params.adaptorPoint, &ZERO_PK, sizeof(ZERO_PK)) == 0) {
        m_logger(Logging::ERROR)
          << "  Refusing CTR lock: adaptor point not set (DLEQ exchange incomplete)";
        return false;
      }
      const bool pointLocked = params.lockType == SwapLockType::PTLC && !isPtlcNativePair(params.pair);
      if (pointLocked && !params.crossCurveProofVerified) {
        m_logger(Logging::ERROR)
          << "  Refusing CTR lock: the cross-curve proof for T_secp has not been verified";
        return false;
      }
      if (!pointLocked && params.pair != SwapPair::XMR &&
          std::memcmp(&params.hashLock, &ZERO_H, sizeof(ZERO_H)) == 0) {
        m_logger(Logging::ERROR)
          << "  Refusing CTR lock: hashLock not set (DLEQ exchange incomplete)";
        return false;
      }
    }

    auto* client = m_chainRegistry.getClient(params.pair);
    if (!client) {
      m_logger(Logging::ERROR) << "  " << swapPairToString(params.pair)
        << " client not configured — cannot lock";
      return false;
    }

    // XMR: derive the shared address from both parties' per-swap XMR
    // pubkeys (no HTLC script — the shared address is the escrow).
    if (params.pair == SwapPair::XMR && params.ctrAddress.empty()) {
      auto* xmr = dynamic_cast<XmrChainClient*>(client);
      if (!xmr || !xmr->computeSharedAddress(params, params.ctrAddress)) {
        m_logger(Logging::ERROR) << "  Cannot compute shared XMR address (keys exchanged?)";
        return false;
      }
      m_db.saveSwap(sm);
      m_logger(Logging::INFO) << "  Shared XMR address: " << params.ctrAddress;
    }
    if (params.escrowFormat == EscrowFormat::NOTE_SPLIT) {
      if (params.noteEscrow.abandoned) return false;
      params.noteEscrow.ctrLockIntended = true;
    }
    if (!saveIntent(sm)) return false;
    auto result = client->lock(lockTerms(sm));
    if (result.success) {
      m_logger(Logging::INFO) << "  " << client->chainName()
        << " locked, ref: " << result.txId;
      return saveCounterpartyLock(sm, result);
    }
    m_logger(Logging::ERROR) << "  " << client->chainName()
      << " lock failed: " << result.error;
    if (result.nothingSent && params.escrowFormat == EscrowFormat::NOTE_SPLIT) {
      params.noteEscrow.ctrLockIntended = false;
      m_db.saveSwap(sm);
    }
    if (result.fatal) {
      sm.transition(SwapState::FAILED);
      m_db.saveSwap(sm);
    }
    return false;
  }

  // Bob: verify Alice has locked on the counterparty chain
  m_logger(Logging::INFO) << "  Pre-sigs ready. Bob verifying counterparty ("
    << swapPairToString(params.pair) << ") lock...";

  auto* client = m_chainRegistry.getClient(params.pair);
  if (!client) {
    m_logger(Logging::WARNING) << "  " << swapPairToString(params.pair)
      << " client not configured — cannot verify lock";
    return false;
  }
  auto result = client->verifyLock(counterChainTerms(params));
  if (result.success) {
    m_logger(Logging::INFO) << "  Counterparty lock verified. Transitioning to CTR_LOCKED.";
    sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
    m_db.saveSwap(sm);
    return true;
  }
  m_logger(Logging::INFO) << "  Counterparty lock not yet verified — will retry next tick.";
  return false;
}

bool SwapDaemon::handleCtrLocked(SwapStateMachine& sm) {
  SwapParams& params = sm.params();

  auto isZeroSecret = [](const Crypto::SecretKey& s) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
    for (size_t i = 0; i < sizeof(s); ++i) if (p[i]) return false;
    return true;
  };

  // Alice-locks model: Bob claims CTR with t (reveals preimage on-chain).
  if (params.role == SwapRole::BOB) {
    if (isZeroSecret(params.adaptorSecret)) {
      m_logger(Logging::ERROR) << "  Bob missing adaptor secret — cannot claim CTR";
      return false;
    }

    if (params.useSpvVerification) {
      m_logger(Logging::INFO) << "  " << swapPairToString(params.pair)
        << " locked. SPV mode — Bob will claim then wait for confirmations";
      if (!sm.transition(SwapState::ADAPTOR_WAITING_SPV)) {
        m_logger(Logging::ERROR) << "  Invalid state transition CTR_LOCKED -> WAITING_SPV";
        return false;
      }
      m_db.saveSwap(sm);
      return true;
    }

    m_logger(Logging::INFO) << "  " << swapPairToString(params.pair)
      << " locked. Bob claiming CTR with adaptor secret (reveals t on-chain)...";

    auto* client = m_chainRegistry.getClient(params.pair);
    if (!client) {
      m_logger(Logging::ERROR) << "  " << swapPairToString(params.pair)
        << " client not configured — cannot claim";
      return false;
    }
    if (params.ctrClaimAttempted) {
      if (params.ctrClaimTxId.empty()) {
        if (params.escrowFormat == EscrowFormat::NOTE_SPLIT) return resendNoteClaim(sm, client);
        m_logger(Logging::ERROR)
          << "  CTR claim outcome unresolved; inspect the counterparty chain before retry";
        return false;
      }
      if (!hasConfirmedCounterpartyClaim(params, client)) {
        if (client->transactionReverted(params.ctrClaimTxId)) resendRevertedClaim(sm, client);
        else replaceStalledClaim(sm, client);
        m_logger(Logging::INFO) << "  CTR claim awaiting chain confirmations";
        return false;
      }
      params.adaptorSecretRevealedToPeer = true;
      if (!sm.transition(SwapState::ADAPTOR_SECRET_REVEALED) ||
          !m_db.saveSwap(sm)) return false;
      PeerMessage rev;
      rev.type = PeerMessageType::SECRET_REVEAL;
      rev.swapId = params.swapId;
      rev.secretReveal.adaptorSecret = params.adaptorSecret;
      rev.secretReveal.claimTxId = params.ctrClaimTxId;
      if (signPeerMessage(rev, params.ourSwapPubKey, params.ourSwapSecKey))
        deliverPeerMessage(rev);
      return true;
    }
    const std::string lateClaim = client->claimDeadlineError(counterChainTerms(params));
    if (!lateClaim.empty()) {
      m_logger(Logging::ERROR) << "  Not claiming " << client->chainName() << ": " << lateClaim;
      return false;
    }
    if (!noteClaimBackedByTheChain(params)) return false;
    params.ctrClaimAttempted = true;
    params.ctrClaimSlotUnknown = false;
    if (!saveIntent(sm)) {
      m_logger(Logging::ERROR) << "  Cannot persist CTR claim intent";
      return false;
    }
    auto result = client->claim(claimTerms(sm));
    keepClaimSlot(sm, result);
    if (result.success && !result.txId.empty()) {
      m_logger(Logging::INFO) << "  " << client->chainName()
        << " claimed, txid: " << result.txId;
      SentClaim sent = sentFrom(sm);
      sent.txId = result.txId;
      params.ctrClaimTxId = result.txId;
      // Append claim txid to chainState so peers that share state can extract.
      if (!params.chainState.empty() && params.chainState.find(':') == std::string::npos
          && !result.txId.empty()) {
        params.chainState = params.chainState + ":" + result.txId;
      }
      sent.chainState = params.chainState;
      if (!saveSentClaim(sm, sent)) return false;
      m_logger(Logging::INFO) << "  CTR claim submitted; waiting before revealing secret or paying XFG";
      return true;
    }
    if (result.nothingSent) return withdrawUnsentClaimIntent(sm, client->chainName(), result.error);
    m_logger(Logging::ERROR) << "  " << client->chainName()
      << " claim outcome unresolved: " << result.error
      << "; keeping swap active for reconciliation";
    return false;
  }

  // Alice: extract t from Bob's on-chain claim (no SECRET_REVEAL required).
  auto* client = m_chainRegistry.getClient(params.pair);
  if (!client) {
    m_logger(Logging::ERROR) << "  " << swapPairToString(params.pair)
      << " client not configured";
    return false;
  }

  if (params.useSpvVerification) {
    m_logger(Logging::INFO) << "  Waiting for Bob's claim + SPV confirmation...";
    sm.transition(SwapState::ADAPTOR_WAITING_SPV);
    m_db.saveSwap(sm);
    return true;
  }

  // Prefer known claim txid (from SECRET_REVEAL) for extract paths that need it.
  if (!params.ctrClaimTxId.empty() && !params.chainState.empty()
      && params.chainState.find(':') == std::string::npos) {
    params.chainState = params.chainState + ":" + params.ctrClaimTxId;
  }

  std::string claimedHex = client->tryExtractClaimedSecret(counterChainTerms(params));
  if (claimedHex.empty() || claimedHex.size() != 64) {
    announceCounterpartyLock(params);
    m_logger(Logging::INFO) << "  " << swapPairToString(params.pair)
      << " locked. Waiting for Bob to claim (on-chain preimage)...";
    return false;
  }

  Crypto::SecretKey claimed;
  if (!Common::podFromHex(claimedHex, claimed)) {
    m_logger(Logging::ERROR) << "  Invalid extracted preimage hex";
    return false;
  }

  // Bind extracted preimage to adaptor point T and published hashLock.
  Crypto::PublicKey derivedT;
  if (!Crypto::secret_key_to_public_key(claimed, derivedT) ||
      std::memcmp(&derivedT, &params.adaptorPoint, sizeof(derivedT)) != 0) {
    m_logger(Logging::ERROR) << "  Extracted preimage does not match adaptorPoint T — rejecting";
    return false;
  }
  {
    Crypto::Hash expectedH = params.hashLock;
    bool hashSet = false;
    for (size_t i = 0; i < sizeof(expectedH); ++i)
      if (reinterpret_cast<const uint8_t*>(&expectedH)[i]) { hashSet = true; break; }
    if (hashSet) {
      Crypto::Hash computed{};
      if (params.pair == SwapPair::SIA) {
        auto md = SiaHtlcScript::blake2b256(
            reinterpret_cast<const uint8_t*>(&claimed), 32);
        std::memcpy(&computed, md.data(), 32);
      } else if (isLegacyUtxoPair(params.pair)) {
        std::string hex = bchHashLockHex(claimed);
        Common::podFromHex(hex, computed);
      } else {
        std::string hex = solHashLockHex(claimed);
        Common::podFromHex(hex, computed);
      }
      if (std::memcmp(&computed, &expectedH, sizeof(expectedH)) != 0) {
        m_logger(Logging::ERROR) << "  Extracted preimage H(t) does not match hashLock — rejecting";
        return false;
      }
    }
  }

  if (!hasConfirmedCounterpartyClaim(params, client)) {
    m_logger(Logging::INFO) << "  CTR claim secret observed; waiting for claim confirmations";
    return false;
  }

  params.adaptorSecret = claimed;
  params.adaptorSecretReceived = true;
  m_logger(Logging::INFO) << "  Extracted adaptor secret from Bob's CTR claim (bound to T and H(t))";
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  m_db.saveSwap(sm);
  return true;
}

bool SwapDaemon::handleSecretRevealed(SwapStateMachine& sm) {
  const auto& params = sm.params();
  if (params.role == SwapRole::BOB && params.pair != SwapPair::XMR &&
      !params.ctrClaimTxId.empty() &&
      hasConfirmedCounterpartyClaim(params, m_chainRegistry.getClient(params.pair))) {
    PeerMessage rev;
    rev.type = PeerMessageType::SECRET_REVEAL;
    rev.swapId = params.swapId;
    rev.secretReveal.adaptorSecret = params.adaptorSecret;
    rev.secretReveal.claimTxId = params.ctrClaimTxId;
    if (signPeerMessage(rev, params.ourSwapPubKey, params.ourSwapSecKey))
      deliverPeerMessage(rev);
  }
  return finalizeEscrowSpend(sm, "Adaptor secret learned");
}

bool SwapDaemon::handleSecretConfirmedSpv(SwapStateMachine& sm) {
  return finalizeEscrowSpend(sm, "SPV confirmed");
}

bool SwapDaemon::finalizeEscrowSpend(SwapStateMachine& sm, const std::string& logContext) {
  SwapParams& params = sm.params();
  const std::string swapId = params.swapId;

  m_logger(Logging::INFO) << "  " << logContext << ". Building adapted escrow spend tx...";

  // Broadcast acceptance is not inclusion. Keep the active swap and retry
  // the exact saved transaction until Fuego reports six confirmations.
  const bool claimAlreadyPrepared = params.ringTxBroadcast;
  if (claimAlreadyPrepared) {
    uint32_t confirmations = 0;
    if (!params.escrowClaimTxId.empty() &&
        m_rpc.getTransactionConfirmations(params.escrowClaimTxId, confirmations) &&
        confirmations >= 6) {
      if (!sm.transition(SwapState::ADAPTOR_XFG_SPENT) || !m_db.saveSwap(sm))
        return false;
      m_logger(Logging::INFO) << "  Escrow claim confirmed. Swap " << swapId << " completed.";
      recordCompletedTrade(sm);
      return true;
    }
  }

  // Recheck both the lock and the claim immediately before spending XFG. A
  // confirmed lock alone says nothing about whether Bob's claim survived a
  // reorg. Alice's extraction path must prove the lock outpoint was spent.
  if (params.useSpvVerification) {
    auto* vClient = m_chainRegistry.getClient(params.pair);
    const uint32_t req = params.requiredConfirmations ? params.requiredConfirmations : 6;
    ChainClientResult lockStatus;
    if (!vClient || params.ctrLockTxId.empty() ||
        !vClient->getTransactionDetails(params.ctrLockTxId, lockStatus).success ||
        !lockStatus.confirmed || !lockStatus.spvVerified ||
        lockStatus.confirmations < req) {
      m_logger(Logging::WARNING) << "  Reorg guard: CTR lock proof unavailable; holding XFG";
      return false;
    }
    if (params.role == SwapRole::BOB) {
      ChainClientResult claimStatus;
      if (params.ctrClaimTxId.empty() ||
          !vClient->getTransactionDetails(params.ctrClaimTxId, claimStatus).success ||
          !claimStatus.confirmed || !claimStatus.spvVerified ||
          claimStatus.confirmations < req) {
        m_logger(Logging::WARNING) << "  Reorg guard: CTR claim proof unavailable; holding XFG";
        return false;
      }
    } else {
      Crypto::SecretKey verifiedSecret{};
      const std::string observed = vClient->tryExtractClaimedSecret(counterChainTerms(params));
      if (!Common::podFromHex(observed, verifiedSecret) ||
          std::memcmp(&verifiedSecret, &params.adaptorSecret,
                      sizeof(verifiedSecret)) != 0) {
        m_logger(Logging::WARNING) << "  Reorg guard: confirmed CTR spend unavailable; holding XFG";
        return false;
      }
    }
  }
  if (!params.useSpvVerification && params.pair != SwapPair::XMR) {
    auto* vClient = m_chainRegistry.getClient(params.pair);
    // Alice on EVM may spend with a t read from the latest block: it is checked
    // against T below, and her XFG claim has its own deadline.
    const bool aliceReadsEvmSecret = isEvmPair(params.pair) && params.role == SwapRole::ALICE;
    if (!vClient || (!aliceReadsEvmSecret && !hasConfirmedCounterpartyClaim(params, vClient))) {
      m_logger(Logging::WARNING) << "  CTR claim no longer confirmed; holding XFG";
      return false;
    }
    if (params.role == SwapRole::ALICE) {
      Crypto::SecretKey observedSecret{};
      const std::string observed = vClient->tryExtractClaimedSecret(counterChainTerms(params));
      if (!Common::podFromHex(observed, observedSecret) ||
          std::memcmp(&observedSecret, &params.adaptorSecret,
                      sizeof(observedSecret)) != 0) {
        m_logger(Logging::WARNING) << "  CTR claim secret no longer visible; holding XFG";
        return false;
      }
    }
  }

  if (claimAlreadyPrepared) {
    m_logger(Logging::INFO) << "  Escrow claim pending confirmation";
    return false;
  }
  if (escrowSpendRoute(params) == EscrowRoute::Unresolved) return false;

  CooperativeEscrowSpend claim;
  cooperativeClaim(params, claim);
  switch (advanceCooperativeEscrowSpend(sm, claim)) {
    case CooperativeProgress::Failed:
      return false;
    case CooperativeProgress::Waiting:
      return true;
    case CooperativeProgress::Broadcast:
      return recordCooperativeBroadcast(sm, claim, 0);
  }
  return false;
}

static std::string describeClaimFeeBump(const ChainClientResult& bump) {
  return bump.feeChildTxId.empty() ? "replacement " + bump.txId
                                   : "child " + bump.feeChildTxId + " paying for claim " + bump.txId;
}

void SwapDaemon::replaceStalledClaim(SwapStateMachine& sm, IChainClient* client) {
  static constexpr uint64_t CLAIM_REPLACEMENT_INTERVAL_BLOCKS = 3;
  const SwapParams& params = sm.params();
  uint64_t tip = 0;
  if (params.lockType != SwapLockType::PTLC || params.ctrClaimTxId.empty()) return;
  if (isEvmPair(params.pair)) return keepClaimAlive(sm, client);
  if (!client->getCurrentHeight(tip)) return;
  if (params.ctrClaimSubmittedHeight == 0) {
    saveSwapMerged(sm, [tip](SwapStateMachine& latest) { latest.params().ctrClaimSubmittedHeight = tip; });
    return;
  }
  if (tip < params.ctrClaimSubmittedHeight + CLAIM_REPLACEMENT_INTERVAL_BLOCKS) return;
  if (!maySendPublicClaim(sm)) return;
  const ChainClientResult replaced = client->bumpClaim(counterChainTerms(sm.params()));
  if (!replaced.success || replaced.txId.empty()) {
    if (!replaced.nothingSent)
      m_logger(Logging::WARNING) << "  Raising the claim fee may have reached the network: " << replaced.error;
    return;
  }
  SentClaim sent = sentFrom(sm);
  sent.txId = replaced.txId;
  sent.submittedHeight = tip;
  if (saveSentClaim(sm, sent))
    m_logger(Logging::INFO) << "  Stalled claim fee raised by " << describeClaimFeeBump(replaced);
}

bool SwapDaemon::sayNow(const std::string& key, const std::string& message) {
  std::lock_guard<std::mutex> lock(m_saidMutex);
  auto& said = m_said[key];
  const auto now = std::chrono::steady_clock::now();
  if (said.first == message && now - said.second < std::chrono::hours(1)) return false;
  said = {message, now};
  return true;
}

bool SwapDaemon::saveIntent(SwapStateMachine& sm) {
  const std::string swapId = sm.params().swapId;
  const std::string key = "save " + swapId;
  if (!sm.isTerminal() && m_db.saveSwap(sm)) {
    std::lock_guard<std::mutex> lock(m_saidMutex);
    m_said.erase(key);
    return true;
  }
  const std::string message = "Swap " + swapId +
      (sm.isTerminal() || m_db.isClosed(swapId) ? ": the record is closed" : ": the record cannot be saved");
  if (sayNow(key, message)) m_logger(Logging::ERROR) << message;
  return false;
}

bool SwapDaemon::allowUnsavedClaim(SwapStateMachine& sm) {
  static constexpr std::chrono::seconds INTERVAL{180};
  const std::string swapId = sm.params().swapId;
  if (sm.isTerminal() || m_db.isClosed(swapId)) return false;
  // A newer record that can be read is left to the next pass.
  SwapStateMachine stored;
  if (m_db.loadSwap(swapId, stored) && stored.recordVersion() != sm.recordVersion()) return false;
  const auto now = std::chrono::steady_clock::now();
  const auto last = m_unsavedClaimSentAt.find(swapId);
  if (last != m_unsavedClaimSentAt.end() && now - last->second < INTERVAL) return false;
  m_unsavedClaimSentAt[swapId] = now;
  m_logger(Logging::ERROR) << "Swap " << swapId
                           << ": sending the claim without saving the record, since t is already public";
  return true;
}

bool SwapDaemon::SentClaim::fits(const SwapParams& record) const {
  return replaces.count(record.ctrClaimTxId) != 0 || (!txId.empty() && record.ctrClaimTxId == txId);
}

void SwapDaemon::SentClaim::applyTo(SwapParams& record) const {
  // A claim the record names and this one did not replace is the newer one.
  if (!fits(record)) return;
  if (!txId.empty()) {
    record.ctrClaimAttempted = true;
    record.ctrClaimTxId = txId;
  }
  if (hasSlot) record.ctrClaimSlot = slot;
  if (submittedHeight != 0) record.ctrClaimSubmittedHeight = submittedHeight;
  if (sentAt != 0) record.ctrClaimSentAt = sentAt;
  if (!chainState.empty()) record.chainState = chainState;
  if (revealedToPeer) record.adaptorSecretRevealedToPeer = true;
}

SwapDaemon::SentClaim SwapDaemon::SentClaim::then(const SentClaim& later) const {
  SentClaim both = *this;
  both.replaces.insert(later.replaces.begin(), later.replaces.end());
  if (!later.txId.empty()) {
    both.txId = later.txId;
  }
  if (later.hasSlot) {
    both.slot = later.slot;
    both.hasSlot = true;
  }
  if (later.submittedHeight != 0) both.submittedHeight = later.submittedHeight;
  if (later.sentAt != 0) both.sentAt = later.sentAt;
  if (!later.chainState.empty()) both.chainState = later.chainState;
  both.revealedToPeer = both.revealedToPeer || later.revealedToPeer;
  return both;
}

SwapDaemon::SentClaim SwapDaemon::sentFrom(const SwapStateMachine& sm) {
  SentClaim sent;
  sent.replaces.insert(sm.params().ctrClaimTxId);
  return sent;
}

bool SwapDaemon::saveSentClaim(SwapStateMachine& sm, const SentClaim& sent) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  const std::string swapId = sm.params().swapId;
  const auto kept = m_unsavedClaims.find(swapId);
  const SentClaim claim = kept == m_unsavedClaims.end() ? sent : kept->second.then(sent);
  if (saveSwapMerged(sm, [claim](SwapStateMachine& latest) { claim.applyTo(latest.params()); })) {
    m_unsavedClaims.erase(swapId);
    if (!claim.txId.empty() && sm.params().ctrClaimTxId != claim.txId)
      m_logger(Logging::WARNING) << "Swap " << swapId << ": the record names the claim " << sm.params().ctrClaimTxId
                                 << "; the claim " << claim.txId << " was sent too and is not recorded";
    return true;
  }
  m_unsavedClaims[swapId] = claim;
  const std::string message = "Swap " + swapId + ": the claim " + (claim.txId.empty() ? "slot" : claim.txId) +
                              " cannot be saved; it is kept in memory until it can, and a restart loses it";
  if (sayNow("claim " + swapId, message)) m_logger(Logging::ERROR) << message;
  return false;
}

// Never stops a pass: what cannot be saved is in `sm` all the same.
void SwapDaemon::applyUnsavedClaim(SwapStateMachine& sm) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  const auto found = m_unsavedClaims.find(sm.params().swapId);
  if (found == m_unsavedClaims.end()) return;
  if (sm.isTerminal()) {
    m_unsavedClaims.erase(found);
    return;
  }
  if (!found->second.fits(sm.params())) {
    m_logger(Logging::WARNING) << "Swap " << sm.params().swapId << ": the record names the claim "
                               << sm.params().ctrClaimTxId << "; the unsaved " << found->second.txId << " is dropped";
    m_unsavedClaims.erase(found);
    return;
  }
  saveSentClaim(sm, SentClaim());
}

SwapParams SwapDaemon::lockTerms(SwapStateMachine& sm) {
  SwapParams terms = counterChainTerms(sm.params());
  terms.saveLockSlot = [this, &sm](const std::string& slot) {
    sm.params().ctrLockSlot = slot;
    return saveIntent(sm);
  };
  return terms;
}

SwapParams SwapDaemon::claimTerms(SwapStateMachine& sm, bool secretIsPublic) {
  SwapParams terms = counterChainTerms(sm.params());
  terms.claimSecretIsPublic = secretIsPublic;
  terms.saveClaimSlot = [this, &sm, secretIsPublic](const std::string& slot) {
    // A first claim leaves only once its slot is on disk.
    if (!secretIsPublic)
      return saveSwapMerged(sm, [slot](SwapStateMachine& latest) { latest.params().ctrClaimSlot = slot; });
    SentClaim sent = sentFrom(sm);
    sent.slot = slot;
    sent.hasSlot = true;
    saveSentClaim(sm, sent);
    return true;
  };
  return terms;
}

// What the call knows of the pending transaction, such as that the node took it.
// The slot of a claim that was not sent would pass for one that was.
void SwapDaemon::keepClaimSlot(SwapStateMachine& sm, const ChainClientResult& result) {
  if (!isEvmPair(sm.params().pair) || result.nothingSent || result.chainState.empty()) return;
  SentClaim sent = sentFrom(sm);
  sent.slot = result.chainState;
  sent.hasSlot = true;
  saveSentClaim(sm, sent);
}

// An EVM claim can leave the pool or a reorganised block. Until it is final or
// the lock's deadline passes it is sent again, by the clock and not by blocks.
void SwapDaemon::keepClaimAlive(SwapStateMachine& sm, IChainClient* client) {
  static constexpr uint64_t CLAIM_RESEND_SECONDS = 180;
  const std::string swapId = sm.params().swapId;
  // Mined and waiting to be final.
  if (!client->tryExtractClaimedSecret(counterChainTerms(sm.params())).empty()) return;
  uint64_t chainTime = 0;
  if (client->getRefundClockNow(chainTime) && chainTime >= sm.params().ctrDeadline) {
    if (m_claimsPastDeadline.insert(swapId).second)
      m_logger(Logging::ERROR) << "  Swap " << swapId << ": the claim did not reach the chain before the lock's "
                               << "deadline; the buyer can take the lock back and no more claims are sent";
    return;
  }
  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  const uint64_t sentAt = sm.params().ctrClaimSentAt;
  if (sentAt != 0 && now >= sentAt && now - sentAt < CLAIM_RESEND_SECONDS) return;
  SentClaim when = sentFrom(sm);
  when.sentAt = now;
  const bool saved = saveSentClaim(sm, when);
  if (saved ? sentAt == 0 : !allowUnsavedClaim(sm)) return;
  const ChainClientResult result = client->bumpClaim(claimTerms(sm, true));
  keepClaimSlot(sm, result);
  if (!result.success || result.txId.empty()) {
    m_logger(Logging::WARNING) << "  Swap " << swapId << ": the claim is still pending: " << result.error;
    return;
  }
  SentClaim sent = sentFrom(sm);
  sent.txId = result.txId;
  saveSentClaim(sm, sent);
}

// A mined claim that reverted claimed nothing, and it published t.
void SwapDaemon::resendRevertedClaim(SwapStateMachine& sm, IChainClient* client) {
  if (!maySendPublicClaim(sm)) return;
  const SwapParams terms = claimTerms(sm, true);
  const ChainClientResult result = client->claim(terms);
  keepClaimSlot(sm, result);
  if (!result.success || result.txId.empty()) {
    m_logger(Logging::ERROR) << "  The claim reverted and was not sent again: " << result.error;
    return;
  }
  SentClaim sent = sentFrom(sm);
  sent.txId = result.txId;
  saveSentClaim(sm, sent);
}

bool SwapDaemon::withdrawUnsentClaimIntent(SwapStateMachine& sm, const std::string& chainName,
                                           const std::string& reason) {
  m_logger(Logging::ERROR) << "  " << chainName << " claim not sent: " << reason;
  if (!saveSwapMerged(sm, [](SwapStateMachine& latest) {
        if (!latest.params().ctrClaimTxId.empty()) return;
        latest.params().ctrClaimAttempted = false;
        latest.params().ctrClaimSlot.clear();
      }))
    m_logger(Logging::ERROR) << "  Cannot persist the withdrawn claim intent; XFG refund stays held";
  return false;
}

bool SwapDaemon::handleWaitingSpv(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  const std::string& swapId = params.swapId;

  auto* client = m_chainRegistry.getClient(params.pair);
  if (!client) {
    m_logger(Logging::ERROR) << "  " << swapPairToString(params.pair)
      << " client not configured — cannot verify SPV";
    return false;
  }

  uint32_t required = params.requiredConfirmations;
  if (required == 0) required = 6;

  auto isZeroSecret = [](const Crypto::SecretKey& s) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
    for (size_t i = 0; i < sizeof(s); ++i) if (p[i]) return false;
    return true;
  };

  // Alice-locks + SPV: Bob claims with t; Alice waits for on-chain preimage.
  if (params.role == SwapRole::BOB && !isZeroSecret(params.adaptorSecret)) {
    if (!params.ctrClaimAttempted) {
      const std::string lateClaim = client->claimDeadlineError(counterChainTerms(params));
      if (!lateClaim.empty()) {
        m_logger(Logging::ERROR) << "  Not claiming " << client->chainName() << ": " << lateClaim;
        return false;
      }
      if (!noteClaimBackedByTheChain(params)) return false;
      // Save the intent before the external call: a lost RPC response does not
      // prove the claim failed and must not authorize an XFG refund later.
      params.ctrClaimAttempted = true;
      params.ctrClaimSlotUnknown = false;
      if (!saveIntent(sm)) return false;
      auto claimResult = client->claim(claimTerms(sm));
      keepClaimSlot(sm, claimResult);
      if (!claimResult.success && claimResult.nothingSent)
        return withdrawUnsentClaimIntent(sm, client->chainName(), claimResult.error);
      if (!claimResult.success || claimResult.txId.empty()) {
        m_logger(Logging::ERROR) << "  SPV claim outcome unresolved — "
          << claimResult.error << "; inspect CTR chain before refunding XFG";
        return false;
      }
      SentClaim sent = sentFrom(sm);
      sent.txId = claimResult.txId;
      sent.revealedToPeer = true;
      params.ctrClaimTxId = claimResult.txId;
      params.adaptorSecretRevealedToPeer = true;
      if (!saveSentClaim(sm, sent)) return false;
      m_logger(Logging::INFO) << "  SPV path: Bob CTR claim submitted " << claimResult.txId;
      return true;  // reload the persisted claim before verifying either leg
    } else if (params.ctrClaimTxId.empty()) {
      if (params.escrowFormat == EscrowFormat::NOTE_SPLIT) return resendNoteClaim(sm, client);
      m_logger(Logging::ERROR)
        << "  SPV claim may have been submitted but no txid was recorded; "
           "manual CTR reconciliation required";
      return false;
    }
  }

  if (params.role == SwapRole::ALICE) {
    std::string claimed = client->tryExtractClaimedSecret(counterChainTerms(params));
    if (claimed.empty() || claimed.size() != 64) {
      m_logger(Logging::INFO) << "  SPV: Alice waiting for Bob's claim preimage";
      return false;
    }
    Crypto::SecretKey sec;
    Crypto::PublicKey derivedT;
    if (!Common::podFromHex(claimed, sec) ||
        !Crypto::secret_key_to_public_key(sec, derivedT) ||
        std::memcmp(&derivedT, &params.adaptorPoint, sizeof(derivedT)) != 0) {
      m_logger(Logging::ERROR) << "  SPV claim preimage does not match adaptor point";
      return false;
    }
    static const Crypto::Hash ZERO_HASH{};
    if (std::memcmp(&params.hashLock, &ZERO_HASH, sizeof(ZERO_HASH)) != 0) {
      Crypto::Hash computed{};
      const std::string hashHex = isLegacyUtxoPair(params.pair)
          ? bchHashLockHex(sec) : solHashLockHex(sec);
      if (!Common::podFromHex(hashHex, computed) ||
          std::memcmp(&computed, &params.hashLock, sizeof(computed)) != 0) {
        m_logger(Logging::ERROR) << "  SPV claim preimage does not match hash lock";
        return false;
      }
    }
    params.adaptorSecret = sec;
    params.adaptorSecretReceived = true;
  }

  // An EVM lock is named by its contract id, which the depth lookup below cannot
  // find, so the pending claim is looked after first.
  if (isEvmPair(params.pair) && params.role == SwapRole::BOB && !params.ctrClaimTxId.empty() &&
      !hasConfirmedCounterpartyClaim(params, client))
    replaceStalledClaim(sm, client);

  // Prefer verifying the *lock* has enough depth before advancing.
  ChainClientResult spvResult;
  client->getTransactionDetails(params.ctrLockTxId, spvResult);

  if (spvResult.fatal) {
    // A counterparty claim may already be on-chain. Never archive a funded
    // swap as FAILED because an SPV lookup errored; keep it available for
    // claim confirmation, timeout handling, and operator reconciliation.
    m_logger(Logging::ERROR) << "  SPV verification failed: " << spvResult.error;
    return false;
  }

  if (!spvResult.success) {
    m_logger(Logging::INFO) << "  SPV lookup failed (will retry): " << spvResult.error;
    return false;
  }

  if (spvResult.confirmed && spvResult.spvVerified &&
      spvResult.confirmations >= required) {
    if (params.role == SwapRole::BOB) {
      ChainClientResult claimStatus;
      client->getTransactionDetails(params.ctrClaimTxId, claimStatus);
      if (!claimStatus.success || !claimStatus.confirmed || !claimStatus.spvVerified ||
          claimStatus.confirmations < required) {
        replaceStalledClaim(sm, client);
        m_logger(Logging::INFO) << "  SPV CTR claim not confirmed ("
          << claimStatus.confirmations << "/" << required << "); holding XFG";
        return false;
      }
    }
    sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV);
    m_db.saveSwap(sm);
    m_logger(Logging::INFO) << "  SPV verified (" << spvResult.confirmations
      << " confirmations). Swap " << swapId << " -> ADAPTOR_SECRET_CONFIRMED_SPV";
    return true;
  }

  m_logger(Logging::INFO) << "  SPV not yet confirmed (confirmations="
    << spvResult.confirmations << "/" << required << "). Will retry next tick.";
  return false;
}

bool SwapDaemon::handleAfkAccepted(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  const std::string& swapId = params.swapId;

  if (params.role != SwapRole::BOB) {
    // ── Taker side: lock CTR with H(t), extract t from the maker's claim,
    // complete the pre-sig, and send AFK_CLAIM. ──
    static const Crypto::PublicKey ZERO_PK{};
    static const Crypto::Hash ZERO_H{};

    // Pre-lock material must arrive via the fill result (initiate_swap RPC).
    if (std::memcmp(&params.adaptorPoint, &ZERO_PK, sizeof(ZERO_PK)) == 0 ||
        std::memcmp(&params.hashLock, &ZERO_H, sizeof(ZERO_H)) == 0 ||
        params.afkPreSigHex.empty()) {
      m_logger(Logging::INFO) << "  AFK: awaiting pre-lock material (fill result not applied yet)";
      return true;
    }
    if (params.ctrAddress.empty()) {
      m_logger(Logging::INFO) << "  AFK: awaiting maker CTR receive address";
      return true;
    }

    auto* client = m_chainRegistry.getClient(params.pair);
    if (!client) {
      m_logger(Logging::ERROR) << "  AFK: " << swapPairToString(params.pair)
        << " client not configured — cannot lock CTR";
      return false;
    }

    // 1. Lock the counterparty HTLC (once).
    if (params.ctrLockTxId.empty() && params.escrowFormat == EscrowFormat::NOTE_SPLIT) {
      m_logger(Logging::ERROR) << "  AFK: soft orders do not hold note escrow; not locking";
      return false;
    }
    if (params.ctrLockTxId.empty()) {
      if (!saveIntent(sm)) return false;
      auto lockResult = client->lock(lockTerms(sm));
      if (!lockResult.success) {
        m_logger(Logging::INFO) << "  AFK: CTR lock pending — " << lockResult.error;
        return true;  // retry next tick
      }
      return saveCounterpartyLock(sm, lockResult);
    }

    // 2. Wait for the maker's on-chain claim → extract t.
    std::string claimedHex = client->tryExtractClaimedSecret(counterChainTerms(params));
    if (claimedHex.empty() || claimedHex.size() != 64) {
      m_logger(Logging::INFO) << "  AFK: CTR locked — waiting for maker claim (preimage)";
      return true;
    }
    Crypto::SecretKey t;
    if (!Common::podFromHex(claimedHex, t)) {
      m_logger(Logging::ERROR) << "  AFK: invalid extracted preimage hex";
      return false;
    }

    // 3. Bind t to the published adaptor point (fail closed).
    Crypto::PublicKey derivedT;
    if (!Crypto::secret_key_to_public_key(t, derivedT) ||
        std::memcmp(&derivedT, &params.adaptorPoint, sizeof(derivedT)) != 0) {
      m_logger(Logging::ERROR) << "  AFK: extracted t does not match published T — rejecting";
      return false;
    }

    // 4. Complete the maker's pre-signature with t.
    Crypto::AdaptorSignature preSig;
    if (params.afkPreSigHex.size() != 128 ||
        !Common::podFromHex(params.afkPreSigHex, preSig)) {
      m_logger(Logging::ERROR) << "  AFK: invalid pre-sig hex (expected 128 chars)";
      return false;
    }
    Crypto::EllipticCurveScalar tScalar;
    std::memcpy(&tScalar, &t, sizeof(tScalar));
    Crypto::Signature finalSig;
    Crypto::complete_afk_signature(preSig, tScalar, finalSig);

    // 5. Resolve our payout address from the wallet RPC.
    std::string payoutAddress;
    try {
      if (!m_rpc.getWalletAddress(payoutAddress) || payoutAddress.empty()) {
        m_logger(Logging::INFO) << "  AFK: wallet RPC not answering for payout address — will retry";
        return true;
      }
    } catch (const std::exception&) {
      return true;
    }

    // 6. Send AFK_CLAIM to the maker (re-sent each tick until the ACK).
    PeerMessage claim;
    claim.type = PeerMessageType::AFK_CLAIM;
    claim.swapId = swapId;
    claim.afkClaim.ctrLockTxId = params.ctrLockTxId;
    claim.afkClaim.payoutAddress = payoutAddress;
    claim.afkClaim.finalSigHex = Common::podToHex(finalSig);
    if (signPeerMessage(claim, params.ourSwapPubKey, params.ourSwapSecKey)) {
      deliverPeerMessage(claim);
    }
    params.afkClaimCtrLockTxId = params.ctrLockTxId;
    params.afkClaimPayoutAddress = payoutAddress;
    params.afkClaimFinalSigHex = Common::podToHex(finalSig);
    m_db.saveSwap(sm);
    m_logger(Logging::INFO) << "  AFK: claim request sent to maker (awaiting payout + AFK_CLAIM_ACK)";
    return true;
  }

  // Maker side: wait for the taker's AFK_CLAIM request.
  if (!params.afkClaimReceived) {
    m_logger(Logging::INFO) << "  AFK: awaiting taker AFK_CLAIM request...";
    return true;
  }

  // Fail closed: the proof-of-claim final signature is mandatory. The wallet
  // cryptographically verifies it (extract_afk_secret against the maker's
  // pre-sig) before paying out. Paying without it would break atomicity.
  if (params.afkClaimFinalSigHex.empty() || params.afkClaimPayoutAddress.empty()) {
    m_logger(Logging::ERROR)
      << "  AFK: claim request missing proof-of-claim or payout address — rejecting";
    return false;
  }

  // The wallet performs the authoritative verification and the payout.
  std::string txHash;
  if (!saveIntent(sm)) return false;
  try {
    if (!m_rpc.claimAfkSwap(swapId, params.afkClaimFinalSigHex,
                            swapPairToString(params.pair),
                            "" /*fee_address*/, params.afkClaimPayoutAddress, txHash)) {
      m_logger(Logging::ERROR) << "  AFK: wallet claim_afk_swap failed — will retry next tick";
      return true;
    }
  } catch (const std::exception& e) {
    m_logger(Logging::ERROR) << "  AFK: claim_afk_swap error: " << e.what()
      << " — will retry next tick";
    return true;
  }

  if (!sm.transition(SwapState::AFK_CLAIMED)) {
    m_logger(Logging::ERROR) << "  AFK: AFK_CLAIMED transition rejected";
    return false;
  }
  m_db.saveSwap(sm);
  recordCompletedTrade(sm);
  m_logger(Logging::INFO) << "  AFK swap " << swapId << " claimed. Payout tx: " << txHash;

  // Notify the taker so its record also reaches AFK_CLAIMED.
  PeerMessage ack;
  ack.type = PeerMessageType::AFK_CLAIM_ACK;
  ack.swapId = swapId;
  if (signPeerMessage(ack, params.ourSwapPubKey, params.ourSwapSecKey)) {
    deliverPeerMessage(ack);
  }
  return true;
}

bool SwapDaemon::saveCounterpartyLock(SwapStateMachine& sm, const ChainClientResult& lock) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  UnsavedLock& unsaved = m_unsavedLocks[sm.params().swapId];
  unsaved.reference = lock.txId;
  unsaved.vout = lock.outputIndex;
  unsaved.chainState = lock.chainState;
  return keepUnsavedLock(sm);
}

bool SwapDaemon::keepUnsavedLock(SwapStateMachine& sm) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  const auto found = m_unsavedLocks.find(sm.params().swapId);
  if (found == m_unsavedLocks.end()) return true;
  const UnsavedLock unsaved = found->second;
  const bool saved = saveSwapMerged(sm, [unsaved](SwapStateMachine& latest) {
    latest.params().ctrLockTxId = unsaved.reference;
    latest.params().ctrLockVout = unsaved.vout;
    if (!unsaved.chainState.empty()) latest.params().chainState = unsaved.chainState;
    latest.transition(SwapState::ADAPTOR_CTR_LOCKED);
  });
  if (!saved) {
    m_logger(Logging::ERROR) << "Swap " << sm.params().swapId << ": locked, ref " << unsaved.reference
                             << ", but the record could not be saved; nothing else happens until it is";
    return false;
  }
  m_unsavedLocks.erase(sm.params().swapId);
  m_logger(Logging::INFO) << "  Swap " << sm.params().swapId << ": lock recorded, ref " << unsaved.reference;
  if (sm.currentState() == SwapState::ADAPTOR_CTR_LOCKED) announceCounterpartyLock(sm.params());
  return true;
}

void SwapDaemon::withdrawClaimThatNeverLeft(SwapStateMachine& sm) {
  const SwapParams& params = sm.params();
  // An EVM claim's nonce and fee are saved before it is sent, so without them
  // and without an id it was never sent and t has not left for the chain. The
  // seller's own node may still have seen t in eth_estimateGas.
  if (sm.isTerminal() || params.role != SwapRole::BOB || !isEvmPair(params.pair) || !params.ctrClaimAttempted ||
      params.escrowFormat != EscrowFormat::NOTE_SPLIT || params.ctrClaimSlotUnknown ||
      !params.ctrClaimTxId.empty() || !params.ctrClaimSlot.empty() || params.adaptorSecretRevealedToPeer)
    return;
  if (saveSwapMerged(sm, [](SwapStateMachine& latest) {
        if (latest.params().ctrClaimTxId.empty() && latest.params().ctrClaimSlot.empty())
          latest.params().ctrClaimAttempted = false;
      }))
    m_logger(Logging::INFO) << "  Swap " << sm.params().swapId << ": the earlier claim was never sent";
}

bool SwapDaemon::processSwap(SwapStateMachine& sm) {
  if (!keepUnsavedLock(sm)) return false;
  applyUnsavedClaim(sm);
  withdrawClaimThatNeverLeft(sm);
  const std::string swapId = sm.params().swapId;

  if (sm.isTerminal()) {
    m_logger(Logging::INFO) << "Swap " << swapId
      << " is in terminal state: " << swapStateToString(sm.currentState());
    return true;
  }

  uint32_t currentHeight = 0;
  if (!m_rpc.getHeight(currentHeight)) {
    m_logger(Logging::ERROR) << "Cannot query fuegod height";
    return false;
  }

  // Use a mutable reference so that chain dispatch can update ctrLockTxId etc.
  // before saving.
  SwapParams& params = sm.params();
  SwapState current = sm.currentState();

  if (params.escrowFormat == EscrowFormat::NOTE_SPLIT && current != SwapState::AFK_OFFER_LOCKED &&
      current != SwapState::AFK_OFFER_ACCEPTED && !(params.ctrRefundSubmitted && params.role == SwapRole::ALICE))
    return processNoteSwap(sm, currentHeight);

  // A submitted refund races the peer's claim. Until the counterparty chain
  // proves which spend won, neither side may continue the XFG claim path.
  if (params.role == SwapRole::BOB &&
      (params.ctrRefundSubmitted || params.escrowRefundBroadcast)) {
    m_logger(Logging::INFO) << "Refund recovery in progress for " << swapId;
    return true;
  }
  if (params.role == SwapRole::ALICE && params.ctrRefundSubmitted) {
    m_logger(Logging::INFO) << "Counterparty refund outcome pending for " << swapId;
    return true;
  }

  m_logger(Logging::INFO) << "Processing swap " << swapId
    << " state=" << swapStateToString(current)
    << " height=" << currentHeight;

  switch (current) {
    case SwapState::INITIATED:
      m_logger(Logging::INFO) << "  Waiting for peer pubkey. Use 'accept' after exchanging keys.";
      break;

    case SwapState::ADAPTOR_KEYS_EXCHANGED: {
      static const Crypto::Hash ZERO_HASH{};
      if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) == 0) {
        m_logger(Logging::ERROR) << "  Swap " << swapId
          << " was never funded and its escrow format can no longer be funded; start a new swap";
        return false;
      }
      if (verifyEscrowFunding(params)) {
        sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
        m_db.saveSwap(sm);
        m_logger(Logging::INFO) << "Swap " << swapId << " -> ADAPTOR_ESCROW_FUNDED";
      }
      break;
    }

    case SwapState::ADAPTOR_ESCROW_FUNDED:
      if (!handleEscrowFunded(sm, currentHeight)) {
        m_logger(Logging::INFO) << "  handleEscrowFunded not yet complete";
      }
      break;

    case SwapState::ADAPTOR_PRESIGS_READY:
      if (!handlePreSigsReady(sm)) {
        m_logger(Logging::INFO) << "  handlePreSigsReady not yet complete";
      }
      break;

    case SwapState::ADAPTOR_CTR_LOCKED:
      if (!handleCtrLocked(sm)) {
        m_logger(Logging::INFO) << "  handleCtrLocked not yet complete";
      }
      break;

    case SwapState::ADAPTOR_SECRET_REVEALED:
      if (!handleSecretRevealed(sm)) {
        m_logger(Logging::INFO) << "  handleSecretRevealed not yet complete";
      }
      break;

    case SwapState::ADAPTOR_WAITING_SPV:
      if (!handleWaitingSpv(sm)) {
        m_logger(Logging::INFO) << "  handleWaitingSpv not yet complete";
      }
      break;

    case SwapState::ADAPTOR_SECRET_CONFIRMED_SPV:
      if (!handleSecretConfirmedSpv(sm)) {
        m_logger(Logging::INFO) << "  handleSecretConfirmedSpv not yet complete";
      }
      break;

    case SwapState::AFK_OFFER_ACCEPTED:
      if (!handleAfkAccepted(sm)) {
        m_logger(Logging::INFO) << "  handleAfkAccepted not yet complete";
      }
      break;

    case SwapState::AFK_OFFER_LOCKED:
      // Maker-side record waits for the taker to accept (via the soft-order
      // request path, which transitions to AFK_OFFER_ACCEPTED).
      break;

    default:
      break;
  }

  // Advance a cooperative ring spend of a legacy escrow once its rounds have
  // started, so a follower answers and either party finishes without a
  // separate claim or refund call.
  const bool cooperativeRoundsStarted = params.ringOurRound1Sent || params.ringPeerRound1Received;
  if (!sm.isTerminal() && cooperativeRoundsStarted &&
      !params.ringTxBroadcast) {
    const bool claimState = current == SwapState::ADAPTOR_SECRET_REVEALED ||
                            current == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV;
    const bool refundState = (current == SwapState::ADAPTOR_ESCROW_FUNDED ||
                              current == SwapState::ADAPTOR_PRESIGS_READY) &&
                             currentHeight >= params.xfgTimeoutHeight;
    CooperativeEscrowSpend spend;
    if (claimState) {
      cooperativeClaim(params, spend);
    } else if (refundState) {
      cooperativeRefund(params, spend);
    }
    const bool termsReady = claimState || refundState;
    if (termsReady && escrowSpendRoute(params) == EscrowRoute::Cooperative &&
        advanceCooperativeEscrowSpend(sm, spend) == CooperativeProgress::Broadcast) {
      return recordCooperativeBroadcast(sm, spend, currentHeight);
    }
  }

  return true;
}

void SwapDaemon::listSwaps() {
  auto swapIds = m_db.listSwaps();

  if (swapIds.empty()) {
    std::cout << "No swaps found." << std::endl;
    return;
  }

  std::cout << std::left
            << std::setw(34) << "SWAP ID"
            << std::setw(22) << "STATE"
            << std::setw(6)  << "PAIR"
            << std::setw(6)  << "ROLE"
            << std::setw(18) << "XFG AMOUNT"
            << std::endl;
  std::cout << std::string(86, '-') << std::endl;

  for (const auto& swapId : swapIds) {
    SwapStateMachine sm;
    if (!m_db.loadSwap(swapId, sm)) {
      std::cout << swapId << "  [ERROR: cannot load]" << std::endl;
      continue;
    }

    const auto& p = sm.params();
    std::cout << std::left
              << std::setw(34) << p.swapId
              << std::setw(22) << swapStateToString(sm.currentState())
              << std::setw(6)  << swapPairToString(p.pair)
              << std::setw(6)  << (p.role == SwapRole::BOB ? "BOB" : "ALICE")
              << std::setw(18) << p.xfgAmount
              << std::endl;
  }
}

namespace {
std::string describeCtrDeadline(const SwapParams& params) {
  if (deadlineClock(params.pair) == DeadlineClock::ChainHeight)
    return "slot/block " + std::to_string(params.ctrDeadline);
  const std::time_t seconds = static_cast<std::time_t>(params.ctrDeadline);
  char text[32] = {};
  const std::tm* utc = params.ctrDeadline == 0 ? nullptr : std::gmtime(&seconds);
  if (utc == nullptr || std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", utc) == 0)
    return "unix " + std::to_string(params.ctrDeadline);
  return std::string(text) + " UTC";
}
}  // namespace

void SwapDaemon::showSwap(const std::string& swapId) {
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm)) {
    const std::string refusal = m_db.loadRefusal(swapId);
    std::cout << (refusal.empty() ? "Swap not found: " + swapId : refusal) << std::endl;
    return;
  }

  const auto& p = sm.params();

  std::cout << "=== Swap Details ===" << std::endl;
  std::cout << "  Swap ID:          " << p.swapId << std::endl;
  std::cout << "  State:            " << swapStateToString(sm.currentState()) << std::endl;
  std::cout << "  Pair:             XFG/" << swapPairToString(p.pair) << std::endl;
  std::cout << "  Role:             " << (p.role == SwapRole::BOB ? "BOB (selling XFG)" : "ALICE (buying XFG)") << std::endl;
  std::cout << "  XFG amount:       " << p.xfgAmount << " atomic ("
            << (static_cast<double>(p.xfgAmount) / 10000000.0) << " XFG)" << std::endl;
  std::cout << "  CTR amount:       " << p.ctrAmount << " atomic" << std::endl;
  AtomicAmount ctrLockAmount;
  if (p.escrowFormat == EscrowFormat::NOTE_SPLIT && counterChainLockAmount(p.ctrAmount, ctrLockAmount)) {
    std::cout << "  CTR fee part:     " << counterChainFeePart(p.ctrAmount) << " atomic (1%)" << std::endl;
    std::cout << "  CTR lock total:   " << ctrLockAmount << " atomic" << std::endl;
  }

  // Adaptor sig fields
  std::cout << "  Our swap pubkey:  " << Common::podToHex(p.ourSwapPubKey) << std::endl;
  std::cout << "  Peer swap pubkey: " << Common::podToHex(p.peerSwapPubKey) << std::endl;
  std::cout << "  Escrow key:       " << Common::podToHex(p.escrowPubKey) << std::endl;

  Crypto::PublicKey zeroPk;
  std::memset(&zeroPk, 0, sizeof(zeroPk));
  if (std::memcmp(&p.adaptorPoint, &zeroPk, sizeof(zeroPk)) != 0) {
    std::cout << "  Adaptor point T:  " << Common::podToHex(p.adaptorPoint) << std::endl;
  }

  Crypto::Hash zeroHash;
  std::memset(&zeroHash, 0, sizeof(zeroHash));
  if (std::memcmp(&p.escrowTxHash, &zeroHash, sizeof(zeroHash)) != 0) {
    std::cout << "  Escrow tx:        " << Common::podToHex(p.escrowTxHash) << std::endl;
    std::cout << "  Escrow out idx:   " << p.escrowOutputIndex << std::endl;
  }

  std::cout << "  XFG timeout:      height " << p.xfgTimeoutHeight << std::endl;
  std::cout << "  CTR deadline:     " << describeCtrDeadline(p) << std::endl;

  if (!p.ctrLockTxId.empty()) {
    std::cout << "  CTR lock tx:      " << p.ctrLockTxId << std::endl;
  }
  if (!p.ctrAddress.empty()) {
    std::cout << "  CTR address:      " << p.ctrAddress << std::endl;
  }
  if (!p.peerEndpoint.empty()) {
    std::cout << "  Peer endpoint:    " << p.peerEndpoint << std::endl;
  }

  // Timestamps
  char timeBuf[64];
  struct tm* tm;

  time_t created = sm.createdAt();
  tm = std::localtime(&created);
  std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", tm);
  std::cout << "  Created:          " << timeBuf << std::endl;

  time_t updated = sm.updatedAt();
  tm = std::localtime(&updated);
  std::strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%d %H:%M:%S", tm);
  std::cout << "  Updated:          " << timeBuf << std::endl;

  std::cout << "  Terminal:         " << (sm.isTerminal() ? "yes" : "no") << std::endl;
  if (p.role == SwapRole::BOB && p.escrowFormat == EscrowFormat::NOTE_SPLIT && !sm.isTerminal() &&
      waitingForFeeFunding(p))
    std::cout << "  Waiting:          escrow refunded, waiting for the fee funding to reappear" << std::endl;
}

bool SwapDaemon::refund(const std::string& swapId) {
  std::lock_guard<SwapLock> guard(m_swapMutex);
  SwapStateMachine sm;
  if (!m_db.loadSwap(swapId, sm)) {
    m_logger(Logging::ERROR) << "Swap not found: " << swapId;
    return false;
  }

  if (!keepUnsavedLock(sm)) return false;
  applyUnsavedClaim(sm);
  withdrawClaimThatNeverLeft(sm);

  uint32_t currentHeight = 0;
  if (!m_rpc.getHeight(currentHeight)) {
    m_logger(Logging::ERROR) << "Cannot query fuegod height";
    return false;
  }

  auto& params = sm.params();
  SwapState current = sm.currentState();

  // AFK soft-order locks: funds are locked via wallet unlockTimestamp.
  // After the height/time deadline the outputs are spendable by the maker
  // again with no special on-chain refund tx — mark AFK_REFUNDED.
  if (current == SwapState::AFK_OFFER_LOCKED ||
      current == SwapState::AFK_OFFER_ACCEPTED) {
    if (params.xfgTimeoutHeight > 0 && currentHeight < params.xfgTimeoutHeight) {
      m_logger(Logging::ERROR) << "AFK refund not yet available. Current height: "
        << currentHeight << ", timeout: " << params.xfgTimeoutHeight;
      return false;
    }
    sm.transition(SwapState::AFK_REFUNDED, currentHeight);
    m_db.saveSwap(sm);
    m_logger(Logging::INFO) << "AFK swap " << swapId
      << " marked AFK_REFUNDED (time-lock elapsed; outputs spendable by maker).";
    return true;
  }

  if (params.escrowFormat == EscrowFormat::NOTE_SPLIT && !sm.isTerminal()) return refundNoteEscrow(sm);

  // XMR leg: no on-chain HTLC — the shared address IS the escrow. Refund =
  // Bob reveals his spend share so Alice can sweep her XMR back; Bob's XFG
  // returns via the direct (C2) escrow refund.
  if (params.pair == SwapPair::XMR &&
      (current == SwapState::ADAPTOR_ESCROW_FUNDED ||
       current == SwapState::ADAPTOR_PRESIGS_READY ||
       current == SwapState::ADAPTOR_CTR_LOCKED ||
       current == SwapState::ADAPTOR_WAITING_SPV ||
       current == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV)) {
    if (currentHeight < params.xfgTimeoutHeight) {
      m_logger(Logging::ERROR) << "Cannot refund yet. Current height: " << currentHeight
        << ", timeout: " << params.xfgTimeoutHeight;
      return false;
    }
    if (params.role == SwapRole::BOB) {
      // Bob: reveal our share so Alice can sweep her XMR back, then return
      // our XFG via the unilateral escrow refund.
      if (!params.xmrShareSent && !revealXmrShare(sm)) {
        m_logger(Logging::WARNING) << "  XMR share reveal pending — will retry";
        return false;
      }
      static const Crypto::Hash ZERO_HASH{};
      if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) != 0) {
        return refundFundedLeg(sm, currentHeight);
      }
      if (!sm.transition(SwapState::ADAPTOR_REFUNDED, currentHeight) ||
          !m_db.saveSwap(sm)) {
        m_logger(Logging::ERROR) << "  Failed to persist XMR refund state";
        return false;
      }
      m_logger(Logging::INFO) << "  XMR refund: share revealed + escrow refunded. ADAPTOR_REFUNDED.";
      return true;
    }

    // Alice: sweep the shared address back once Bob's share arrives.
    if (!params.peerXmrShareReceived) {
      m_logger(Logging::INFO) << "  XMR refund waiting for Bob's share reveal";
      return false;
    }
    auto* client = m_chainRegistry.getClient(params.pair);
    if (!client) {
      m_logger(Logging::ERROR) << "  XMR client not configured — cannot refund";
      return false;
    }
    if (!saveIntent(sm)) return false;
    auto result = client->refund(counterChainTerms(params));
    if (!result.success) {
      m_logger(Logging::ERROR) << "  XMR refund sweep failed: " << result.error;
      return false;
    }
    if (!sm.transition(SwapState::ADAPTOR_REFUNDED, currentHeight) ||
        !m_db.saveSwap(sm)) {
      m_logger(Logging::ERROR) << "  Failed to persist XMR refund state";
      return false;
    }
    m_logger(Logging::INFO) << "  XMR refunded. Swap marked ADAPTOR_REFUNDED.";
    return true;
  }

  // Cooperative refund: both parties sign a non-adaptor Musig2 sig
  // spending escrow back to Bob. Available from ESCROW_FUNDED or PRESIGS_READY.
  if (current == SwapState::ADAPTOR_ESCROW_FUNDED ||
      current == SwapState::ADAPTOR_PRESIGS_READY) {
    if (currentHeight < params.xfgTimeoutHeight) {
      m_logger(Logging::ERROR) << "Cannot refund yet. Current height: " << currentHeight
        << ", timeout: " << params.xfgTimeoutHeight
        << " (" << (params.xfgTimeoutHeight - currentHeight) << " blocks remaining)";
      return false;
    }

    if (escrowSpendRoute(params) == EscrowRoute::Unresolved) return false;

    m_logger(Logging::INFO) << "Timeout elapsed. Running the cooperative refund rounds...";
    CooperativeEscrowSpend refundSpend;
    cooperativeRefund(params, refundSpend);
    switch (advanceCooperativeEscrowSpend(sm, refundSpend)) {
      case CooperativeProgress::Failed:
        return false;
      case CooperativeProgress::Waiting:
        return true;
      case CooperativeProgress::Broadcast:
        return recordCooperativeBroadcast(sm, refundSpend, currentHeight);
    }
    return false;
  }

  // Bob funded the XFG escrow; Alice funded the counterparty lock. Each side
  // recovers only the leg it owns after that chain's deadline.
  if (current == SwapState::ADAPTOR_CTR_LOCKED ||
      current == SwapState::ADAPTOR_WAITING_SPV ||
      current == SwapState::ADAPTOR_SECRET_CONFIRMED_SPV) {
    return refundFundedLeg(sm, currentHeight);
  }

  m_logger(Logging::ERROR) << "Cannot refund swap in state: "
    << swapStateToString(current);
  return false;
}

bool SwapDaemon::refundFundedLeg(SwapStateMachine& sm,
                                  uint32_t currentHeight) {
  SwapParams& params = sm.params();
  if (params.role == SwapRole::BOB) {
    if (currentHeight < params.xfgTimeoutHeight) {
      m_logger(Logging::ERROR) << "Cannot refund XFG before height "
        << params.xfgTimeoutHeight;
      return false;
    }
    // The claim may have reached the network even if its RPC response did
    // not. A known or ambiguous claim must stop before any XFG refund call.
    if (params.ctrClaimAttempted || !params.ctrClaimTxId.empty() ||
        params.adaptorSecretRevealedToPeer) {
      m_logger(Logging::WARNING)
        << "  CTR claim attempted or submitted; XFG refund held for reconciliation";
      return false;
    }
    if (escrowSpendRoute(params) == EscrowRoute::Unresolved) return false;
    CooperativeEscrowSpend refundSpend;
    cooperativeRefund(params, refundSpend);
    switch (advanceCooperativeEscrowSpend(sm, refundSpend)) {
      case CooperativeProgress::Failed:
        return false;
      case CooperativeProgress::Waiting:
        return true;
      case CooperativeProgress::Broadcast:
        return recordCooperativeBroadcast(sm, refundSpend, currentHeight);
    }
    return false;
  }

  // Alice alone can refund the counterparty lock she funded. Its chain clock
  // governs the refund; the XFG deadline is later by the safety margin.
  if (params.ctrLockTxId.empty() || params.ctrDeadline == 0) {
    m_logger(Logging::ERROR) << "  No counterparty lock or refund deadline recorded";
    return false;
  }
  auto* client = m_chainRegistry.getClient(params.pair);
  if (!client) {
    m_logger(Logging::ERROR) << "  Counterparty client unavailable for Alice refund";
    return false;
  }
  bool claimReconciliationSaveFailed = false;
  auto reconcileConfirmedClaim = [&]() -> bool {
    const std::string observed = client->tryExtractClaimedSecret(counterChainTerms(sm.params()));
    Crypto::SecretKey secret{};
    Crypto::PublicKey derivedT{};
    if (!Common::podFromHex(observed, secret) ||
        !Crypto::secret_key_to_public_key(secret, derivedT) ||
        std::memcmp(&derivedT, &sm.params().adaptorPoint, sizeof(derivedT)) != 0 ||
        (!sm.params().useSpvVerification && !isEvmPair(sm.params().pair) &&
         !hasConfirmedCounterpartyClaim(sm.params(), client)) ||
        (sm.params().useSpvVerification && !sm.params().ctrClaimTxId.empty() &&
         !hasConfirmedCounterpartyClaim(sm.params(), client))) return false;
    Crypto::Hash expected = sm.params().hashLock;
    static const Crypto::Hash ZERO_HASH{};
    if (std::memcmp(&expected, &ZERO_HASH, sizeof(expected)) != 0) {
      const std::string hashHex = isLegacyUtxoPair(sm.params().pair)
          ? bchHashLockHex(secret) : solHashLockHex(secret);
      Crypto::Hash actual{};
      if (!Common::podFromHex(hashHex, actual) ||
          std::memcmp(&actual, &expected, sizeof(actual)) != 0) return false;
    }
    sm.params().adaptorSecret = secret;
    sm.params().adaptorSecretReceived = true;
    if (sm.params().ctrRefundSubmitted) sm.params().ctrRefundSubmitted = false;
    if (sm.currentState() == SwapState::ADAPTOR_CTR_LOCKED)
      sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
    else if (sm.currentState() == SwapState::ADAPTOR_WAITING_SPV)
      sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV);
    if (!m_db.saveSwap(sm)) {
      claimReconciliationSaveFailed = true;
      return false;
    }
    m_logger(Logging::INFO) << "  Counterparty claim confirmed; resuming XFG claim";
    return true;
  };
  uint64_t ctrNow = 0;
  if (!client->getRefundClockNow(ctrNow) || ctrNow < params.ctrDeadline) {
    m_logger(Logging::INFO) << "  Counterparty refund deadline not yet verified";
    return false;
  }
  const auto settleRefund = [&]() {
    if (!sm.transition(SwapState::ADAPTOR_REFUNDED, currentHeight) || !m_db.saveSwap(sm)) return false;
    m_logger(Logging::INFO) << "  Counterparty refund confirmed; swap refunded";
    return true;
  };
  const LockRefund onChain = params.ctrRefundAttempted
      ? client->lockRefunded(counterChainTerms(params)) : LockRefund::UNKNOWN;
  if (onChain == LockRefund::REFUNDED) {
    params.ctrRefundOnChain = true;
    return settleRefund();
  }
  const bool retryDue = onChain == LockRefund::NOT_REFUNDED &&
      ctrNow >= params.ctrRefundAttemptedAt &&
      ctrNow - params.ctrRefundAttemptedAt >= claimRunwayTicks(params.pair);
  if (params.ctrRefundSubmitted) {
    ChainClientResult status;
    client->getTransactionDetails(params.ctrRefundTxId, status);
    const uint32_t required = params.requiredConfirmations
        ? params.requiredConfirmations : 6;
    if (!isEvmPair(params.pair) && !params.ctrRefundTxId.empty() && status.success && status.confirmed &&
        (!params.useSpvVerification || status.spvVerified) &&
        status.confirmations >= required)
      return settleRefund();
    if (reconcileConfirmedClaim()) return true;
    if (claimReconciliationSaveFailed) return false;
    // A reverted refund is tried again on this pass, not after the spacing.
    const bool reverted = onChain == LockRefund::NOT_REFUNDED &&
        client->transactionReverted(params.ctrRefundTxId);
    if ((!retryDue && !reverted) || (status.success && status.confirmed)) {
      m_logger(Logging::INFO) << "  Counterparty refund submitted; awaiting confirmation";
      return false;
    }
  } else {
    if (reconcileConfirmedClaim()) return true;
    if (claimReconciliationSaveFailed) return false;
    if (params.ctrRefundAttempted && onChain != LockRefund::NOT_REFUNDED) {
      m_logger(Logging::WARNING) << "  Counterparty refund outcome unknown; trying again once the chain shows "
                                 << "the lock still open";
      return false;
    }
  }
  params.ctrRefundSubmitted = false;
  params.ctrRefundAttemptedAt = ctrNow;
  params.ctrRefundAttempted = true;
  if (!saveIntent(sm)) {
    m_logger(Logging::ERROR) << "  Could not persist counterparty refund intent";
    return false;
  }
  SwapParams terms = counterChainTerms(params);
  terms.saveRefundSlot = [this, &sm](const std::string& slot) {
    sm.params().ctrRefundSlot = slot;
    return m_db.saveSwap(sm);
  };
  auto result = client->refund(terms);
  if (!result.chainState.empty()) {
    params.ctrRefundSlot = result.chainState;
    if (!m_db.saveSwap(sm)) return false;
  }
  if (!result.success && result.nothingSent) {
    params.ctrRefundAttempted = false;
    if (!m_db.saveSwap(sm)) return false;
  }
  if (!result.success || result.txId.empty()) {
    m_logger(Logging::ERROR) << "  Counterparty refund failed or outcome unknown: "
      << result.error;
    return false;
  }
  const std::string refundTxId = result.txId;
  const std::string refundSlot = params.ctrRefundSlot;
  if (!saveSwapMerged(sm, [refundTxId, refundSlot](SwapStateMachine& latest) {
        latest.params().ctrRefundSlot = refundSlot;
        latest.params().ctrRefundAttempted = true;
        latest.params().ctrRefundSubmitted = true;
        latest.params().ctrRefundTxId = refundTxId;
      })) {
    m_logger(Logging::ERROR) << "  Counterparty refund submitted but persistence failed";
    return false;
  }
  m_logger(Logging::INFO) << "  Counterparty refund submitted: " << refundTxId;
  return true;
}

// ── v11+ direct escrow spends (unilateral; no peer cooperation) ────────────

namespace {
bool isZeroSignature(const Crypto::Signature& sig) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&sig);
  for (size_t i = 0; i < sizeof(sig); ++i) if (p[i]) return false;
  return true;
}
} // anonymous namespace

Crypto::Hash SwapDaemon::claimSessionMessage(SwapParams& params) {
  static const std::string sessionLabel = "fuego-swap-legacy-session-v1";
  std::vector<uint8_t> preimage(sessionLabel.begin(), sessionLabel.end());
  preimage.insert(preimage.end(), params.escrowTxHash.data, params.escrowTxHash.data + sizeof(params.escrowTxHash.data));
  for (int shift = 0; shift < 64; shift += 8) preimage.push_back(static_cast<uint8_t>(params.xfgAmount >> shift));
  return Crypto::cn_fast_hash(preimage.data(), preimage.size());
}

bool SwapDaemon::handleXmrKeyExchange(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  if (params.pair != SwapPair::XMR) return true;

  // Generate our per-swap XMR keypair exactly once.
  if (!params.xmrKeysGenerated) {
    Crypto::generate_keys(params.xmrSpendPub, params.xmrSpendSec);
    Crypto::generate_keys(params.xmrViewPub, params.xmrViewSec);
    params.xmrKeysGenerated = true;
    if (!m_db.saveSwap(sm)) return false;
    m_logger(Logging::INFO) << "  Generated per-swap XMR keys";
  }

  if (params.peerXmrKeysReceived) return true;

  // (Re)send our key material until the peer's arrives.
  PeerMessage xk;
  xk.type = PeerMessageType::XMR_KEYS;
  xk.swapId = params.swapId;
  xk.xmrKeys.spendPub = params.xmrSpendPub;
  xk.xmrKeys.viewPub = params.xmrViewPub;
  xk.xmrKeys.viewSec = params.xmrViewSec;
  if (!signPeerMessage(xk, params.ourSwapPubKey, params.ourSwapSecKey) ||
      !deliverPeerMessage(xk)) {
    m_logger(Logging::WARNING) << "  XMR_KEYS delivery failed — will retry";
    return true;
  }
  if (!params.xmrKeysSent) {
    params.xmrKeysSent = true;
    m_db.saveSwap(sm);
  }
  return true;
}

bool SwapDaemon::revealXmrShare(SwapStateMachine& sm) {
  SwapParams& params = sm.params();
  if (params.xmrShareSent) return true;
  PeerMessage rev;
  rev.type = PeerMessageType::XMR_SHARE_REVEAL;
  rev.swapId = params.swapId;
  rev.xmrShareReveal.spendShare = params.xmrSpendSec;
  if (!signPeerMessage(rev, params.ourSwapPubKey, params.ourSwapSecKey) ||
      !deliverPeerMessage(rev)) {
    m_logger(Logging::WARNING) << "  XMR_SHARE_REVEAL delivery failed — will retry";
    return false;
  }
  params.xmrShareSent = true;
  m_db.saveSwap(sm);
  m_logger(Logging::INFO) << "  Revealed our XMR spend share to peer";
  return true;
}

std::string SwapDaemon::newSwapRefusalFromNode() {
  uint32_t nextBlockHeight = 0;
  if (!m_rpc.getHeight(nextBlockHeight)) return "New swaps are refused: the node's chain height is unavailable";
  if (!m_rpc.reportsUnlockState())
    return "New swaps are refused: the node does not report whether outputs are locked; update it";
  return SwapTxBuilder::noteSplitSwapRefusal(m_currency, nextBlockHeight);
}

SwapDaemon::EscrowRoute SwapDaemon::escrowSpendRoute(const SwapParams& params) {
  static const Crypto::Hash ZERO_HASH{};
  if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) == 0) {
    return EscrowRoute::Cooperative;
  }
  std::vector<TxOutputInfo> outputs;
  if (!m_rpc.getTransactionOutputs(Common::podToHex(params.escrowTxHash), outputs)) {
    m_logger(Logging::WARNING) << "  Escrow outputs unavailable; retrying next tick";
    return EscrowRoute::Unresolved;
  }
  const bool legacyKeyOutput = std::any_of(outputs.begin(), outputs.end(), [&params](const TxOutputInfo& out) {
    return std::memcmp(&out.targetKey, &params.escrowPubKey, sizeof(Crypto::PublicKey)) == 0;
  });
  if (legacyKeyOutput) {
    return EscrowRoute::Cooperative;
  }
  m_logger(Logging::ERROR) << "  Escrow tx has no output to the swap's escrow key";
  return EscrowRoute::Unresolved;
}

void SwapDaemon::cooperativeClaim(const SwapParams& params, CooperativeEscrowSpend& spend) {
  spend.txType = "spend";
  spend.leader = SwapRole::ALICE;
  spend.terms.destinationKey = (params.role == SwapRole::BOB) ? params.peerSwapPubKey : params.ourSwapPubKey;
}

void SwapDaemon::cooperativeRefund(const SwapParams& params, CooperativeEscrowSpend& spend) {
  spend.txType = "refund";
  spend.leader = SwapRole::BOB;
  spend.terms.destinationKey = (params.role == SwapRole::BOB) ? params.ourSwapPubKey : params.peerSwapPubKey;
}

SwapDaemon::CooperativeProgress SwapDaemon::advanceCooperativeEscrowSpend(
    SwapStateMachine& sm, const CooperativeEscrowSpend& spend) {
  if (!resolveEscrowGlobalIndex(sm.params())) {
    m_logger(Logging::ERROR) << "  Escrow global index unresolved; cannot run the " << spend.txType << " rounds";
    return CooperativeProgress::Failed;
  }
  const bool leading = sm.params().role == spend.leader;
  if (!sm.params().ringOurRound1Sent) {
    if (leading) {
      return sendLeaderRoundOne(sm, spend) ? CooperativeProgress::Waiting : CooperativeProgress::Failed;
    }
    if (!sm.params().ringPeerRound1Received) {
      m_logger(Logging::INFO) << "  Waiting for the leader's Ring Round 1 (" << spend.txType << ")";
      return CooperativeProgress::Waiting;
    }
    if (!sendFollowerRoundOne(sm)) {
      return CooperativeProgress::Failed;
    }
  }
  if (!sm.params().ringPeerRound1Received) {
    m_logger(Logging::INFO) << "  Waiting for the peer's Ring Round 1 (" << spend.txType << ")";
    return CooperativeProgress::Waiting;
  }
  if (!sm.params().ringOurRound2Sent && !sendRoundTwo(sm, spend)) {
    return CooperativeProgress::Failed;
  }
  if (!sm.params().ringPeerRound2Received) {
    m_logger(Logging::INFO) << "  Waiting for the peer's Ring Round 2 (" << spend.txType << ")";
    return CooperativeProgress::Waiting;
  }
  return broadcastCooperativeEscrowSpend(sm.params(), spend) ? CooperativeProgress::Broadcast
                                                             : CooperativeProgress::Failed;
}

bool SwapDaemon::sendLeaderRoundOne(SwapStateMachine& sm, const CooperativeEscrowSpend& spend) {
  bool janusFiller = false;
  if (!SwapTxBuilder::janusFillerExpectedAtTip(m_rpc, janusFiller)) {
    m_logger(Logging::ERROR) << "  Cannot read the chain tip to settle the 0x09 decision";
    return false;
  }
  SwapParams working = sm.params();
  working.ringJanusFiller = janusFiller;
  CryptoNote::Transaction tx;
  Crypto::Hash prefixHash;
  CollaborativeRingState ring;
  if (!SwapTxBuilder::buildUnsignedEscrowSpend(m_rpc, working, spend.terms.destinationKey,
                                               SwapTxBuilder::MIN_FEE, janusFiller,
                                               tx, prefixHash, ring)) {
    m_logger(Logging::ERROR) << "  Failed to build the " << spend.txType << " tx (decoys or params)";
    return false;
  }
  SwapTxBuilder::ringRound1Generate(working, ring);
  const bool saved = saveSwapMerged(sm, [ring, janusFiller](SwapStateMachine& latest) {
    SwapParams& p = latest.params();
    p.ringGlobalIndices = ring.ringGlobalIndices;
    p.ringPubKeys = ring.ringPubKeys;
    p.ringRealIndex = ring.realIndex;
    p.ringDescriptorValid = true;
    p.ringJanusFiller = janusFiller;
    p.ringOurPartialKeyImage = ring.ourPartialKeyImage;
    p.ringOurRingNoncePub = ring.ourRingNoncePub;
    p.ringOurRingNonceHp = ring.ourRingNonceHp;
    p.ringOurRingNonceSec = ring.ourRingNonceSec;
    p.ringOurRound1MaterialValid = true;
    p.ringOurRound1Sent = true;
  });
  OPENSSL_cleanse(&ring.ourRingNonceSec, sizeof(ring.ourRingNonceSec));
  if (!saved) {
    m_logger(Logging::ERROR) << "  Could not persist Ring Round 1; not sending it";
    return false;
  }
  sendRoundOne(sm.params());
  m_logger(Logging::INFO) << "  " << spend.txType << " tx agreed locally. Sent Ring Round 1 (leader).";
  return true;
}

bool SwapDaemon::sendFollowerRoundOne(SwapStateMachine& sm) {
  CollaborativeRingState ring;
  SwapTxBuilder::ringRound1Generate(sm.params(), ring);
  const bool saved = saveSwapMerged(sm, [ring](SwapStateMachine& latest) {
    SwapParams& p = latest.params();
    p.ringOurPartialKeyImage = ring.ourPartialKeyImage;
    p.ringOurRingNoncePub = ring.ourRingNoncePub;
    p.ringOurRingNonceHp = ring.ourRingNonceHp;
    p.ringOurRingNonceSec = ring.ourRingNonceSec;
    p.ringOurRound1MaterialValid = true;
    p.ringOurRound1Sent = true;
  });
  OPENSSL_cleanse(&ring.ourRingNonceSec, sizeof(ring.ourRingNonceSec));
  if (!saved) {
    m_logger(Logging::ERROR) << "  Could not persist Ring Round 1; not sending it";
    return false;
  }
  sendRoundOne(sm.params());
  m_logger(Logging::INFO) << "  Sent Ring Round 1 (follower) on the leader's ring.";
  return true;
}

void SwapDaemon::sendRoundOne(const SwapParams& params) {
  PeerMessage message;
  message.type = PeerMessageType::RING_ROUND1;
  message.swapId = params.swapId;
  message.ringRound1.partialKeyImage = params.ringOurPartialKeyImage;
  message.ringRound1.ringNoncePub = params.ringOurRingNoncePub;
  message.ringRound1.ringNonceHp = params.ringOurRingNonceHp;
  message.ringRound1.ringGlobalIndices = params.ringGlobalIndices;
  message.ringRound1.ringPubKeys = params.ringPubKeys;
  message.ringRound1.janusFiller = params.ringJanusFiller;
  signPeerMessage(message, params.ourSwapPubKey, params.ourSwapSecKey);
  deliverPeerMessage(message);
}

bool SwapDaemon::sendRoundTwo(SwapStateMachine& sm, const CooperativeEscrowSpend& spend) {
  CryptoNote::Transaction tx;
  Crypto::Hash prefixHash;
  CollaborativeRingState ring;
  if (!SwapTxBuilder::prepareCooperativeSpend(m_rpc, sm.params(), spend.terms, tx, prefixHash, ring)) {
    m_logger(Logging::ERROR) << "  Cannot rebuild the agreed " << spend.txType << " tx for Ring Round 2";
    return false;
  }
  SwapTxBuilder::ringRound2Sign(sm.params(), ring);
  const Crypto::EllipticCurveScalar response = ring.ourPartialResponse;
  OPENSSL_cleanse(&ring.ourRingNonceSec, sizeof(ring.ourRingNonceSec));
  if (!saveSwapMerged(sm, [response](SwapStateMachine& latest) {
        latest.params().ringOurPartialResponse = response;
        latest.params().ringOurRound2Sent = true;
      })) {
    m_logger(Logging::ERROR) << "  Could not persist Ring Round 2; not sending it";
    return false;
  }
  PeerMessage message;
  message.type = PeerMessageType::RING_ROUND2;
  message.swapId = sm.params().swapId;
  message.ringRound2.partialResponse = response;
  signPeerMessage(message, sm.params().ourSwapPubKey, sm.params().ourSwapSecKey);
  deliverPeerMessage(message);
  m_logger(Logging::INFO) << "  Sent Ring Round 2 (" << spend.txType << ")";
  return true;
}

bool SwapDaemon::broadcastCooperativeEscrowSpend(const SwapParams& params, const CooperativeEscrowSpend& spend) {
  CryptoNote::Transaction tx;
  if (!SwapTxBuilder::completeCooperativeSpend(m_rpc, params, spend.terms, tx)) {
    m_logger(Logging::ERROR) << "  The assembled " << spend.txType
                             << " ring signature does not verify; not broadcasting";
    return false;
  }
  Crypto::Hash txHash;
  if (!CryptoNote::getObjectHash(tx, txHash)) {
    return false;
  }
  const std::string txId = Common::podToHex(txHash);
  if (!m_rpc.sendRawTransaction(SwapTxBuilder::serializeToHex(tx))) {
    uint32_t confirmations = 0;
    if (!m_rpc.getTransactionConfirmations(txId, confirmations)) {
      m_logger(Logging::ERROR) << "  " << spend.txType << " tx " << txId << " was refused and is not known to the node";
      return false;
    }
    m_logger(Logging::INFO) << "  " << spend.txType << " tx " << txId << " was already sent by the peer";
  }
  m_logger(Logging::INFO) << "  " << spend.txType << " tx " << txId << " broadcast";

  return true;
}

bool SwapDaemon::recordCooperativeBroadcast(SwapStateMachine& sm, const CooperativeEscrowSpend& spend,
                                            uint32_t currentHeight) {
  const bool claim = spend.txType == "spend";
  const SwapState finalState = claim ? SwapState::ADAPTOR_XFG_SPENT : SwapState::ADAPTOR_REFUNDED;
  if (!saveSwapMerged(sm, [finalState, currentHeight](SwapStateMachine& latest) {
        latest.params().ringTxBroadcast = true;
        latest.transition(finalState, currentHeight);
      })) {
    m_logger(Logging::ERROR) << "  Failed to persist the " << spend.txType << " broadcast";
    return false;
  }
  if (claim) {
    recordCompletedTrade(sm);
  }
  m_logger(Logging::INFO) << "  Cooperative " << spend.txType << " of swap " << sm.params().swapId << " sent.";
  return true;
}

namespace {

bool sameRingDescriptor(const SwapParams& params, const std::vector<uint32_t>& indices,
                        const std::vector<Crypto::PublicKey>& keys, bool janusFiller) {
  return params.ringGlobalIndices == indices && params.ringPubKeys.size() == keys.size() &&
         std::equal(keys.begin(), keys.end(), params.ringPubKeys.begin(),
                    [](const Crypto::PublicKey& a, const Crypto::PublicKey& b) {
                      return std::memcmp(&a, &b, sizeof(a)) == 0;
                    }) &&
         params.ringJanusFiller == janusFiller;
}

bool samePeerRoundOne(const SwapParams& params, const MsgRingRound1& roundOne) {
  return std::memcmp(&params.ringPeerPartialKeyImage, &roundOne.partialKeyImage, sizeof(roundOne.partialKeyImage)) == 0 &&
         std::memcmp(&params.ringPeerRingNoncePub, &roundOne.ringNoncePub, sizeof(roundOne.ringNoncePub)) == 0 &&
         std::memcmp(&params.ringPeerRingNonceHp, &roundOne.ringNonceHp, sizeof(roundOne.ringNonceHp)) == 0;
}

} // namespace

namespace {

bool isLockReference(const std::string& ref) {
  return !ref.empty() && std::all_of(ref.begin(), ref.end(), [](unsigned char c) {
    return std::isalnum(c) != 0;
  });
}

bool isLockState(const std::string& state) {
  return std::all_of(state.begin(), state.end(), [](unsigned char c) {
    return std::isalnum(c) != 0 || c == ':' || c == '|';
  });
}

// The lock part of chainState: a point-lock state whole, an HTLC lock script
// without the ":<claimTxid>" suffix appended later.
bool isSolPointLockState(const std::string& state) { return state.rfind("ptlc:", 0) == 0; }

std::string announcedLockState(const SwapParams& params) {
  const bool pointLock = isPointLockState(params.chainState) || isBchPointLockState(params.chainState) ||
                         isSolPointLockState(params.chainState);
  return pointLock ? params.chainState : lockScriptHex(params.chainState);
}

}  // namespace

PriceFeed* SwapDaemon::corroboratingFeed(const ChainClientConfig& chainCfg) {
  if (chainCfg.pythRpcUrl.empty()) return &m_coinGeckoFeed;
  m_pythFeed.setRpcUrl(chainCfg.pythRpcUrl);
  m_pythFeed.setContract(chainCfg.pythContract);
  m_pythFeed.setChainId(chainCfg.pythChainId);
  return &m_pythFeed;
}

void SwapDaemon::announceCounterpartyLock(const SwapParams& params) {
  if (params.role != SwapRole::ALICE || params.pair == SwapPair::XMR ||
      params.peerEndpoint.empty() || params.ctrLockTxId.empty())
    return;
  PeerMessage notice;
  notice.type = PeerMessageType::CTR_LOCKED;
  notice.swapId = params.swapId;
  notice.ctrLocked.lockRef = params.ctrLockTxId;
  notice.ctrLocked.lockOutputIndex = params.ctrLockVout;
  notice.ctrLocked.lockState = announcedLockState(params);
  if (signPeerMessage(notice, params.ourSwapPubKey, params.ourSwapSecKey) &&
      !deliverPeerMessage(notice))
    m_logger(Logging::WARNING) << "  CTR_LOCKED delivery failed — will retry next tick";
}

bool SwapDaemon::acceptCounterpartyLockNotice(SwapStateMachine& sm, const MsgCtrLocked& notice) {
  SwapParams& params = sm.params();
  if (params.role != SwapRole::BOB || params.pair == SwapPair::XMR || sm.isTerminal()) {
    m_logger(Logging::WARNING) << "CTR_LOCKED ignored for swap " << params.swapId;
    return false;
  }
  if (!isLockReference(notice.lockRef) || !isLockState(notice.lockState) ||
      (isUnboundPointLockState(notice.lockState) && notice.lockState != params.chainState)) {
    m_logger(Logging::ERROR) << "CTR_LOCKED rejected: malformed lock reference or state";
    return false;
  }
  if (!params.ctrLockTxId.empty() || !params.chainState.empty()) {
    const bool identical = params.ctrLockTxId == notice.lockRef &&
                           params.ctrLockVout == notice.lockOutputIndex &&
                           announcedLockState(params) == notice.lockState;
    if (!identical)
      m_logger(Logging::ERROR) << "Conflicting CTR_LOCKED rejected for swap " << params.swapId;
    return identical;
  }
  params.ctrLockTxId = notice.lockRef;
  params.ctrLockVout = notice.lockOutputIndex;
  params.chainState = notice.lockState;
  m_logger(Logging::INFO) << "  Received CTR_LOCKED: " << notice.lockRef << ":"
                          << notice.lockOutputIndex << " — verifying on chain";
  return true;
}

bool SwapDaemon::handlePeerMessage(const PeerMessage& msg) {
  // Dispatch incoming peer messages to the appropriate swap and phase.
  m_logger(Logging::INFO) << "Peer message for swap " << msg.swapId
    << " type=" << static_cast<int>(msg.type);

  std::lock_guard<SwapLock> lock(m_swapMutex);
  return m_db.updateSwap(msg.swapId, [&](SwapStateMachine& sm) -> bool {
    SwapParams& params = const_cast<SwapParams&>(sm.params());

    // Peer authentication gate:
    // KEY_EXCHANGE: signature is self-attested by the key carried in the body
    //   (sender proves they own the key they're announcing). Bind it once.
    // All other messages: signature must verify under the bound peerSwapPubKey.
    static const Crypto::PublicKey ZERO_KEY{};
    bool keyExchanged = (std::memcmp(&params.peerSwapPubKey, &ZERO_KEY, sizeof(ZERO_KEY)) != 0);

    switch (msg.type) {
      case PeerMessageType::KEY_EXCHANGE:
        if (!openForNewSwaps(static_cast<uint8_t>(params.pair))) {
          m_logger(Logging::WARNING) << "KEY_EXCHANGE rejected: " << swapPairToString(params.pair)
                                     << " is not open for new swaps";
          return false;
        }
        if (msg.keyExchange.amountProtocolVersion != params.amountProtocolVersion ||
            (params.amountProtocolVersion == 2 &&
             (msg.keyExchange.pair != params.pair ||
              msg.keyExchange.xfgAmount != params.xfgAmount ||
              msg.keyExchange.ctrAmount != params.ctrAmount))) {
          m_logger(Logging::WARNING) << "KEY_EXCHANGE amount/version mismatch for " << msg.swapId;
          return false;
        }
        if (keyExchanged) {
          m_logger(Logging::WARNING) << "Duplicate KEY_EXCHANGE rejected for swap " << msg.swapId;
          return false;
        }
        if (std::memcmp(&msg.keyExchange.swapPubKey, &ZERO_KEY, sizeof(ZERO_KEY)) == 0) {
          m_logger(Logging::WARNING) << "KEY_EXCHANGE with zero pubkey rejected";
          return false;
        }
        // When an expected peer key is pre-bound (offer/handshake), require match.
        if (std::memcmp(&params.expectedPeerSwapPubKey, &ZERO_KEY, sizeof(ZERO_KEY)) != 0) {
          if (std::memcmp(&msg.keyExchange.swapPubKey, &params.expectedPeerSwapPubKey,
                          sizeof(Crypto::PublicKey)) != 0) {
            m_logger(Logging::WARNING)
              << "KEY_EXCHANGE rejected: pubkey does not match expectedPeerSwapPubKey for "
              << msg.swapId;
            return false;
          }
        }
        if (!verifyPeerMessage(msg, msg.keyExchange.swapPubKey)) {
          m_logger(Logging::WARNING) << "KEY_EXCHANGE signature invalid for swap " << msg.swapId;
          return false;
        }
        params.peerSwapPubKey = msg.keyExchange.swapPubKey;
        // Once bound, freeze expected so later identity changes are impossible.
        params.expectedPeerSwapPubKey = msg.keyExchange.swapPubKey;
        if (!adaptor_key_aggregate(params)) return false;
        sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
        m_logger(Logging::INFO) << "KEY_EXCHANGE bound peer "
          << Common::podToHex(params.peerSwapPubKey);
        return true;

      default:
        break;  // fall through to post-KEY_EXCHANGE auth gate below.
    }

    // Non-KEY_EXCHANGE messages: peer key must be bound + signature must verify.
    if (!keyExchanged) {
      m_logger(Logging::WARNING) << "Peer message before KEY_EXCHANGE rejected: type="
        << static_cast<int>(msg.type) << " swap=" << msg.swapId;
      return false;
    }
    if (!verifyPeerMessage(msg, params.peerSwapPubKey)) {
      m_logger(Logging::WARNING) << "Peer message signature invalid: type="
        << static_cast<int>(msg.type) << " swap=" << msg.swapId;
      return false;
    }

    switch (msg.type) {
      case PeerMessageType::NOTE_TERMS:
      case PeerMessageType::NOTE_KEY_IMAGES:
      case PeerMessageType::NOTE_RINGS:
      case PeerMessageType::NOTE_NONCE_COMMIT:
      case PeerMessageType::NOTE_NONCE_REVEAL:
      case PeerMessageType::NOTE_PRESIG:
        return handleNoteMessage(sm, msg);

      case PeerMessageType::ADAPTOR_EXCHANGE: {
        // Only Bob legitimately sends the adaptor bundle. First-wins: once
        // the adaptor point is bound, a conflicting replacement is rejected.
        // Accepting a second T after pre-sigs exist would mutate the session
        // challenge — re-signing with the same nonce under a different
        // challenge leaks our swap key (nonce-reuse class).
        if (params.role != SwapRole::ALICE) {
          m_logger(Logging::WARNING) << "ADAPTOR_EXCHANGE ignored (not Alice)";
          return true;
        }
        const IChainClient::PointLockSupport pointSupport = pointLockSupport(params.pair);
        if (pointSupport == IChainClient::PointLockSupport::UNKNOWN) {
          m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE deferred: cannot tell whether "
                                   << swapPairToString(params.pair) << " has its point lock";
          return false;
        }
        const bool pointLock = pointSupport == IChainClient::PointLockSupport::AVAILABLE;
        if (isEvmPair(params.pair) && !pointLock) {
          m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE rejected: " << swapPairToString(params.pair)
                                   << " swaps need the pinned PointTimelock";
          return false;
        }
        if (msg.adaptorExchange.lockType == SwapLockType::PTLC && !isPtlcNativePair(params.pair) && !pointLock) {
          m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE rejected: this node has no point lock for "
                                   << swapPairToString(params.pair);
          return false;
        }
        if (pointLock && msg.adaptorExchange.lockType != SwapLockType::PTLC) {
          m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE rejected: " << swapPairToString(params.pair)
                                   << " is locked by point on this node; a hash lock is not bound to T (F33)";
          return false;
        }
        // A point lock opens with t itself: Bob's hash, which nothing ties to
        // t, must not be able to veto the true t after his claim.
        const Crypto::Hash boundHashLock = pointLock ? Crypto::Hash{} : msg.adaptorExchange.htlcHashLock;
        // Cross-curve point format gate: fail closed on malformed secpPubHex
        // (66 hex chars, compressed prefix 02 or 03).
        if (!msg.adaptorExchange.secpPubHex.empty()) {
          Crypto::SecpPubKey secpProbe;
          bool secpFormatOk =
              msg.adaptorExchange.secpPubHex.size() == 66 &&
              Crypto::hexToSecpPubKey(msg.adaptorExchange.secpPubHex, secpProbe) &&
              (secpProbe.data[0] == 0x02 || secpProbe.data[0] == 0x03);
          if (!secpFormatOk) {
            m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE rejected: malformed secpPubHex";
            return false;
          }
        }
        if (!msg.adaptorExchange.ctrClaimPubKeyHex.empty()) {
          std::vector<uint8_t> claimKey;
          if (!decodeHex(msg.adaptorExchange.ctrClaimPubKeyHex, claimKey) ||
              !isCompressedPublicKey(claimKey)) {
            m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE rejected: malformed claim key";
            return false;
          }
        }
        static const Crypto::PublicKey ZERO_PK{};
        const bool alreadyBound =
            std::memcmp(&params.adaptorPoint, &ZERO_PK, sizeof(ZERO_PK)) != 0;
        if (alreadyBound) {
          // secpPubHex only participates in conflict detection when either
          // side published it — legacy peers omit it entirely.
          const bool secpConflict =
              (!params.secpPubHex.empty() || !msg.adaptorExchange.secpPubHex.empty()) &&
              params.secpPubHex != msg.adaptorExchange.secpPubHex;
          if (std::memcmp(&params.adaptorPoint, &msg.adaptorExchange.adaptorPoint,
                          sizeof(ZERO_PK)) != 0 ||
              std::memcmp(&params.adaptorDleqQ, &msg.adaptorExchange.adaptorDleqQ,
                          sizeof(ZERO_PK)) != 0 ||
              std::memcmp(&params.hashLock, &boundHashLock, sizeof(Crypto::Hash)) != 0 ||
              secpConflict ||
              params.ctrPubKey != msg.adaptorExchange.ctrClaimPubKeyHex) {
            m_logger(Logging::ERROR) << "Conflicting duplicate ADAPTOR_EXCHANGE rejected";
            return false;
          }
          return true;  // identical duplicate
        }
        bool localRequire = params.requirePtlc;
        params.adaptorPoint = msg.adaptorExchange.adaptorPoint;
        params.adaptorDleqQ = msg.adaptorExchange.adaptorDleqQ;
        params.adaptorDleqProof = msg.adaptorExchange.dleqProof;
        params.hashLock = boundHashLock;
        params.lockType = msg.adaptorExchange.lockType;
        params.ptlcPoint = msg.adaptorExchange.ptlcPoint;
        params.secpPubHex = msg.adaptorExchange.secpPubHex;
        params.ctrPubKey = msg.adaptorExchange.ctrClaimPubKeyHex;
        // Preserve local requirePtlc OR with peer's (if either requires, enforce)
        params.requirePtlc = localRequire || msg.adaptorExchange.requirePtlc;
        // Downgrade check: if we require PTLC but peer sent HTLC, abort
        if (localRequire && params.lockType == SwapLockType::HTLC) {
          m_logger(Logging::ERROR) << "PTLC downgrade blocked: requirePtlc=true but peer sent HTLC";
          std::memset(&params.adaptorPoint, 0, sizeof(params.adaptorPoint));
          return false;
        }
        // Pure PTLC: ptlcPoint may duplicate adaptorPoint if sender omitted
        {
          Crypto::PublicKey zero{}; std::memset(&zero, 0, sizeof(zero));
          if (std::memcmp(&params.ptlcPoint, &zero, sizeof(zero)) == 0 &&
              params.lockType == SwapLockType::PTLC) {
            params.ptlcPoint = params.adaptorPoint;
          }
        }
        if (!adaptor_verify_adaptor(params, params.escrowPubKey, params.adaptorDleqQ)) {
          m_logger(Logging::ERROR) << "DLEQ proof verification failed!";
          // Reject cleanly: do not leave a half-bound adaptor state.
          std::memset(&params.adaptorPoint, 0, sizeof(params.adaptorPoint));
          std::memset(&params.adaptorDleqQ, 0, sizeof(params.adaptorDleqQ));
          std::memset(&params.adaptorDleqProof, 0, sizeof(params.adaptorDleqProof));
          std::memset(&params.hashLock, 0, sizeof(params.hashLock));
          params.secpPubHex.clear();
          params.ctrPubKey.clear();
          return false;
        }
        if (pointLock) {
          if (!adaptor_verify_cross_curve(params, msg.adaptorExchange.crossCurveProof)) {
            m_logger(Logging::ERROR) << "ADAPTOR_EXCHANGE rejected: no valid cross-curve proof that T_secp opens with t";
            return false;
          }
          params.crossCurveProofVerified = true;
        }
        return true;
      }

      case PeerMessageType::ESCROW_FUNDED: {
        // Bob announces the escrow tx hash so Alice can verify funding and
        // derive the pre-sig session message. On-chain verification happens
        // in processSwap (ADAPTOR_KEYS_EXCHANGED → ESCROW_FUNDED transition).
        if (params.role != SwapRole::ALICE) {
          m_logger(Logging::WARNING) << "ESCROW_FUNDED ignored (not Alice)";
          return true;
        }
        static const Crypto::Hash ZERO_HASH{};
        if (params.escrowFormat == EscrowFormat::NOTE_SPLIT) {
          Crypto::Hash& known = params.noteEscrow.feeFundingTxHash;
          const Crypto::Hash& offered = msg.escrowFunded.feeTxHash;
          if (std::memcmp(&offered, &ZERO_HASH, sizeof(ZERO_HASH)) == 0 ||
              (std::memcmp(&known, &ZERO_HASH, sizeof(ZERO_HASH)) != 0 &&
               std::memcmp(&known, &offered, sizeof(ZERO_HASH)) != 0)) {
            m_logger(Logging::ERROR) << "ESCROW_FUNDED with a missing or conflicting fee funding hash rejected";
            return false;
          }
          known = offered;
        }
        if (std::memcmp(&msg.escrowFunded.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) == 0) {
          m_logger(Logging::ERROR) << "ESCROW_FUNDED with zero tx hash rejected";
          return false;
        }
        if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) != 0) {
          if (std::memcmp(&params.escrowTxHash, &msg.escrowFunded.escrowTxHash,
                          sizeof(ZERO_HASH)) != 0) {
            m_logger(Logging::ERROR) << "ESCROW_FUNDED conflicts with known escrow tx hash — rejected";
            return false;
          }
          return true;  // duplicate, same value
        }
        params.escrowTxHash = msg.escrowFunded.escrowTxHash;
        m_logger(Logging::INFO) << "  Received ESCROW_FUNDED: escrow tx "
          << Common::podToHex(params.escrowTxHash);
        return true;
      }

      case PeerMessageType::NONCE_EXCHANGE: {
        // Reject an all-zero nonce (would poison session init forever).
        if (isZeroPubNonce(msg.nonceExchange.pubNonce)) {
          m_logger(Logging::ERROR) << "NONCE_EXCHANGE with zero pub nonce rejected";
          return false;
        }
        // Reject conflicting duplicates (anti-confusion). Same-value
        // duplicates are idempotent no-ops.
        if (!isZeroPubNonce(params.musig2.peerPubNonce)) {
          if (std::memcmp(&params.musig2.peerPubNonce, &msg.nonceExchange.pubNonce,
                          sizeof(Crypto::Musig2PubNonce)) != 0) {
            m_logger(Logging::ERROR) << "Conflicting duplicate NONCE_EXCHANGE rejected";
            return false;
          }
          m_logger(Logging::INFO) << "  Duplicate NONCE_EXCHANGE (same value) — ignoring";
          return true;
        }
        params.musig2.peerPubNonce = msg.nonceExchange.pubNonce;
        m_logger(Logging::INFO) << "  Received peer Musig2 nonce";
        return true;
      }

      case PeerMessageType::PARTIAL_SIG: {
        // Idempotent: once past PRESIGS_READY (or terminal), ignore replays.
        if (sm.isTerminal() || sm.currentState() >= SwapState::ADAPTOR_PRESIGS_READY) {
          m_logger(Logging::INFO) << "  Duplicate PARTIAL_SIG (state "
            << swapStateToString(sm.currentState()) << ") — ignoring";
          return true;
        }
        // A VERIFIED stored sig is authoritative: conflicting values rejected.
        if (params.musig2.peerPartialSigVerified && !isZeroPartialSig(params.musig2.peerPartialSig) &&
            std::memcmp(&params.musig2.peerPartialSig, &msg.partialSig.partialSig,
                        sizeof(Crypto::Musig2PartialSig)) != 0) {
          m_logger(Logging::ERROR) << "Conflicting PARTIAL_SIG after verified sig rejected";
          return false;
        }
        params.musig2.peerPartialSig = msg.partialSig.partialSig;

        // Session prerequisites missing? Store the sig (persisted by updateSwap)
        // and verify later in handleEscrowFunded's catch-up step. The peer
        // re-sends every tick, so discarding would also self-heal — but
        // storing avoids a full tick of latency.
        static const Crypto::Hash ZERO_HASH{};
        if (std::memcmp(&params.escrowTxHash, &ZERO_HASH, sizeof(ZERO_HASH)) == 0 ||
            isZeroPubNonce(params.musig2.peerPubNonce) ||
            isZeroPubNonce(params.musig2.ourPubNonce)) {
          m_logger(Logging::INFO)
            << "  PARTIAL_SIG stored pending (session prerequisites not ready yet)";
          return true;
        }
        if (!params.musig2.sessionInitialized) {
          Crypto::Hash sessionMsg = claimSessionMessage(params);
          static const Crypto::Hash ZERO_HASH{};
          if (std::memcmp(&sessionMsg, &ZERO_HASH, sizeof(sessionMsg)) == 0) {
            m_logger(Logging::ERROR) << "Claim session message derivation failed";
            return false;
          }
          if (!adaptor_session_init(params, sessionMsg,
                                    /*use_adaptor=*/true)) {
            m_logger(Logging::ERROR) << "Session init (on-demand) failed";
            return false;
          }
          params.musig2.sessionInitialized = true;
        }
        if (!adaptor_partial_verify(params)) {
          m_logger(Logging::ERROR) << "Peer partial sig verification failed! (frame discarded; peer re-sends)";
          return false;
        }
        params.musig2.peerPartialSigVerified = true;
        if (!sm.transition(SwapState::ADAPTOR_PRESIGS_READY)) {
          m_logger(Logging::ERROR) << "PRESIGS_READY transition rejected — state anomaly";
          return false;
        }
        m_logger(Logging::INFO) << "  Peer partial sig verified. -> ADAPTOR_PRESIGS_READY";
        return true;
      }

      case PeerMessageType::RING_ROUND1:
      {
        const auto& indices = msg.ringRound1.ringGlobalIndices;
        const auto& keys = msg.ringRound1.ringPubKeys;
        if (indices.empty() || indices.size() != keys.size() ||
            indices.size() > CryptoNote::parameters::MAX_TX_MIXIN_SIZE + 1) {
          m_logger(Logging::ERROR) << "Peer Ring Round 1: invalid ring descriptor size";
          return false;
        }
        if (!resolveEscrowGlobalIndex(params)) {
          m_logger(Logging::ERROR) << "Peer Ring Round 1: cannot resolve escrow index to verify";
          return false;
        }
        // Verify every descriptor entry against the chain before signing it.
        std::vector<uint64_t> indexList(indices.begin(), indices.end());
        std::vector<RandomOutputEntry> verified;
        if (!m_rpc.getOutputsAt(params.xfgAmount, indexList, verified) ||
            verified.size() != indices.size()) {
          m_logger(Logging::ERROR) << "Peer Ring Round 1: on-chain descriptor lookup failed";
          return false;
        }
        size_t realHits = 0;
        for (size_t i = 0; i < indices.size(); ++i) {
          if (verified[i].globalIndex != indices[i] ||
              std::memcmp(&verified[i].outKey, &keys[i], sizeof(Crypto::PublicKey)) != 0) {
            m_logger(Logging::ERROR) << "Peer Ring Round 1: descriptor entry mismatch at index " << indices[i];
            return false;
          }
          if (indices[i] == params.escrowOutputIndex) {
            if (std::memcmp(&keys[i], &params.escrowPubKey, sizeof(Crypto::PublicKey)) != 0) {
              m_logger(Logging::ERROR) << "Peer Ring Round 1: real escrow entry mismatch";
              return false;
            }
            ++realHits;
          }
        }
        if (realHits != 1) {
          m_logger(Logging::ERROR) << "Peer Ring Round 1: escrow entry not present exactly once";
          return false;
        }
        // The leader's ring and 0x09 decision are fixed once held, and a peer's
        // nonce may not change after we may have signed against it: a second
        // challenge on one nonce would leak our key share.
        if (params.ringDescriptorValid &&
            !sameRingDescriptor(params, indices, keys, msg.ringRound1.janusFiller)) {
          m_logger(Logging::ERROR) << "Peer Ring Round 1: ring or 0x09 decision differs from the agreed one";
          return false;
        }
        if (params.ringPeerRound1Received && !samePeerRoundOne(params, msg.ringRound1)) {
          m_logger(Logging::ERROR) << "Peer Ring Round 1: nonce or key image differs from the one received";
          return false;
        }
        params.ringGlobalIndices = indices;
        params.ringPubKeys = keys;
        params.ringJanusFiller = msg.ringRound1.janusFiller;
        params.ringDescriptorValid = true;
        for (size_t i = 0; i < indices.size(); ++i) {
          if (indices[i] == params.escrowOutputIndex) params.ringRealIndex = i;
        }
        params.ringPeerPartialKeyImage = msg.ringRound1.partialKeyImage;
        params.ringPeerRingNoncePub    = msg.ringRound1.ringNoncePub;
        params.ringPeerRingNonceHp     = msg.ringRound1.ringNonceHp;
        params.ringPeerRound1Received  = true;
        m_logger(Logging::INFO) << "  Received peer Ring Round 1 (ring of "
          << indices.size() << " verified, persisted)";
        return true;
      }

      case PeerMessageType::RING_ROUND2:
        if (params.ringPeerRound2Received &&
            std::memcmp(&params.ringPeerPartialResponse, &msg.ringRound2.partialResponse,
                        sizeof(msg.ringRound2.partialResponse)) != 0) {
          m_logger(Logging::ERROR) << "Peer Ring Round 2: response differs from the one received";
          return false;
        }
        params.ringPeerPartialResponse = msg.ringRound2.partialResponse;
        params.ringPeerRound2Received  = true;
        m_logger(Logging::INFO) << "  Received peer Ring Round 2 data (persisted)";
        return true;

      case PeerMessageType::XMR_KEYS: {
        if (params.pair != SwapPair::XMR) {
          m_logger(Logging::WARNING) << "XMR_KEYS on a non-XMR swap rejected";
          return false;
        }
        static const Crypto::PublicKey ZERO_PK{};
        if (std::memcmp(&msg.xmrKeys.spendPub, &ZERO_PK, sizeof(ZERO_PK)) == 0 ||
            std::memcmp(&msg.xmrKeys.viewPub, &ZERO_PK, sizeof(ZERO_PK)) == 0 ||
            !Crypto::check_key(msg.xmrKeys.spendPub) ||
            !Crypto::check_key(msg.xmrKeys.viewPub)) {
          m_logger(Logging::ERROR) << "XMR_KEYS with invalid pubkeys";
          return false;
        }
        // The view secret must match the published view pubkey.
        Crypto::PublicKey derivedView;
        if (!Crypto::secret_key_to_public_key(msg.xmrKeys.viewSec, derivedView) ||
            std::memcmp(&derivedView, &msg.xmrKeys.viewPub, sizeof(derivedView)) != 0) {
          m_logger(Logging::ERROR) << "XMR_KEYS view secret does not match view pubkey";
          return false;
        }
        if (params.peerXmrKeysReceived) {
          if (std::memcmp(&params.peerXmrSpendPub, &msg.xmrKeys.spendPub, sizeof(ZERO_PK)) != 0 ||
              std::memcmp(&params.peerXmrViewPub, &msg.xmrKeys.viewPub, sizeof(ZERO_PK)) != 0) {
            m_logger(Logging::ERROR) << "Conflicting duplicate XMR_KEYS rejected";
            return false;
          }
          return true;
        }
        params.peerXmrSpendPub = msg.xmrKeys.spendPub;
        params.peerXmrViewPub = msg.xmrKeys.viewPub;
        params.peerXmrViewSec = msg.xmrKeys.viewSec;
        params.peerXmrKeysReceived = true;
        m_logger(Logging::INFO) << "Received peer XMR keys";
        return true;
      }

      case PeerMessageType::XMR_SHARE_REVEAL: {
        if (params.pair != SwapPair::XMR) {
          m_logger(Logging::WARNING) << "XMR_SHARE_REVEAL on a non-XMR swap rejected";
          return false;
        }
        if (!params.peerXmrKeysReceived) {
          m_logger(Logging::WARNING) << "XMR_SHARE_REVEAL before XMR_KEYS rejected";
          return false;
        }
        // The revealed share must be the discrete log of the peer's
        // published spend pubkey.
        Crypto::PublicKey derived;
        if (!Crypto::secret_key_to_public_key(msg.xmrShareReveal.spendShare, derived) ||
            std::memcmp(&derived, &params.peerXmrSpendPub, sizeof(derived)) != 0) {
          m_logger(Logging::ERROR) << "XMR_SHARE_REVEAL does not match peer spend pubkey";
          return false;
        }
        if (params.peerXmrShareReceived &&
            std::memcmp(&params.peerXmrSpendShare, &msg.xmrShareReveal.spendShare,
                        sizeof(Crypto::SecretKey)) != 0) {
          m_logger(Logging::ERROR) << "Conflicting XMR_SHARE_REVEAL rejected";
          return false;
        }
        params.peerXmrSpendShare = msg.xmrShareReveal.spendShare;
        params.peerXmrShareReceived = true;
        m_logger(Logging::INFO) << "Received peer XMR spend share";
        return true;
      }

      case PeerMessageType::CTR_LOCKED:
        return acceptCounterpartyLockNotice(sm, msg.ctrLocked);

      case PeerMessageType::SECRET_REVEAL: {
        // Alice receives adaptor preimage t from Bob.
        // Verify T = t*G matches the negotiated adaptorPoint before accepting.
        if (params.role != SwapRole::ALICE) {
          m_logger(Logging::WARNING) << "SECRET_REVEAL ignored (not Alice)";
          return false;
        }
        Crypto::PublicKey derivedT;
        if (!Crypto::secret_key_to_public_key(msg.secretReveal.adaptorSecret, derivedT)) {
          m_logger(Logging::ERROR) << "SECRET_REVEAL: invalid secret";
          return false;
        }
        if (std::memcmp(&derivedT, &params.adaptorPoint, sizeof(Crypto::PublicKey)) != 0) {
          m_logger(Logging::ERROR) << "SECRET_REVEAL: secret does not match adaptorPoint";
          return false;
        }
        params.adaptorSecret = msg.secretReveal.adaptorSecret;
        if (!msg.secretReveal.claimTxId.empty()) {
          params.ctrClaimTxId = msg.secretReveal.claimTxId;
          if (!params.chainState.empty() && params.chainState.find(':') == std::string::npos) {
            params.chainState = params.chainState + ":" + msg.secretReveal.claimTxId;
          }
        }
        m_logger(Logging::INFO) << "  Received adaptor secret from peer (verified against T)";
        // A peer message reveals t but does not prove that its CTR claim won
        // on-chain. handleCtrLocked verifies the chain before XFG can move.
        return true;
      }

      case PeerMessageType::AFK_CLAIM: {
        // Taker → maker. The maker's daemon pays out via wallet claim_afk_swap.
        if (params.role != SwapRole::BOB) {
          m_logger(Logging::WARNING) << "AFK_CLAIM ignored (not maker)";
          return true;
        }
        if (params.afkClaimReceived) {
          // Idempotent duplicates only; conflicting values rejected.
          if (params.afkClaimCtrLockTxId != msg.afkClaim.ctrLockTxId ||
              params.afkClaimPayoutAddress != msg.afkClaim.payoutAddress ||
              params.afkClaimFinalSigHex != msg.afkClaim.finalSigHex) {
            m_logger(Logging::ERROR) << "Conflicting duplicate AFK_CLAIM rejected";
            return false;
          }
          return true;
        }
        if (msg.afkClaim.finalSigHex.empty() || msg.afkClaim.payoutAddress.empty()) {
          m_logger(Logging::ERROR)
            << "AFK_CLAIM missing proof-of-claim or payout address — rejected";
          return false;
        }
        params.afkClaimReceived = true;
        params.afkClaimCtrLockTxId = msg.afkClaim.ctrLockTxId;
        params.afkClaimPayoutAddress = msg.afkClaim.payoutAddress;
        params.afkClaimFinalSigHex = msg.afkClaim.finalSigHex;
        m_logger(Logging::INFO) << "  Received AFK_CLAIM request from taker";
        return true;
      }

      case PeerMessageType::AFK_CLAIM_ACK: {
        // Maker → taker: payout broadcast, both sides may mark AFK_CLAIMED.
        if (params.role != SwapRole::ALICE) {
          m_logger(Logging::WARNING) << "AFK_CLAIM_ACK ignored (not taker)";
          return true;
        }
        if (sm.isTerminal()) return true;
        if (sm.currentState() != SwapState::AFK_OFFER_ACCEPTED) {
          m_logger(Logging::WARNING) << "AFK_CLAIM_ACK in unexpected state "
            << swapStateToString(sm.currentState()) << " — ignored";
          return true;
        }
        if (!sm.transition(SwapState::AFK_CLAIMED)) {
          m_logger(Logging::ERROR) << "AFK_CLAIMED transition rejected";
          return false;
        }
        m_logger(Logging::INFO) << "  Maker confirmed AFK payout. -> AFK_CLAIMED";
        return true;
      }

      case PeerMessageType::ABORT:
        m_logger(Logging::WARNING) << "Peer aborted swap " << msg.swapId;
        return true;

      case PeerMessageType::KEY_EXCHANGE:
        // Unreachable — handled in the first switch.
        return false;

      default:
        m_logger(Logging::ERROR) << "Unknown peer message type: "
          << static_cast<int>(msg.type);
        return false;
    }
  });
}

PriceOracle& SwapDaemon::priceOracle() {
   return m_oracle;
 }

bool SwapDaemon::getXmrReserveProof(const std::string& address, const std::string& message,
                                    std::string& signature) {
  IChainClient* client = m_chainRegistry.getClient(SwapPair::XMR);
  auto* xmr = dynamic_cast<XmrChainClient*>(client);
  if (!xmr) {
    m_logger(Logging::ERROR) << "XMR chain client not configured — cannot produce reserve proof";
    return false;
  }
  return xmr->getReserveProof(address, message, signature);
}

  std::vector<SwapStateMachine> SwapDaemon::getActiveAfkOffers() {
    std::vector<SwapStateMachine> activeOffers;
    uint32_t currentHeight = 0;
    if (!m_rpc.getHeight(currentHeight)) {
      m_logger(Logging::ERROR) << "Cannot query fuegod height for orderbook filtering";
      return activeOffers;
    }

    auto swapIds = m_db.listSwaps();
    for (const auto& id : swapIds) {
      SwapStateMachine sm;
      if (!m_db.loadSwap(id, sm)) continue;
      
    if (sm.currentState() == SwapState::AFK_OFFER_LOCKED) {
      // Remove offers with < 1 hour remaining (~8 blocks)
      if (static_cast<int32_t>(sm.params().xfgTimeoutHeight) - currentHeight >= 8) {
        activeOffers.push_back(sm);
      }
    }

    }
    return activeOffers;
  }
bool SwapDaemon::handleSwapRequest(const std::string& offerId, uint64_t amount,
                         const std::string& takerPubKey, const std::string& proofOfFunds) {
  if (!CryptoNote::parameters::AFK_SOFT_ORDER_EXECUTION_ENABLED) {
    m_logger(Logging::WARNING)
      << "Ignoring AFK soft-order request because the XFG payout path is not trustless";
    return false;
  }
  m_logger(Logging::INFO) << "Received swap request for offer " << offerId << " amount " << amount;

  if (!CryptoNote::SwapOfferRelay::isValidSwapRequestInput(
          offerId, takerPubKey, proofOfFunds)) {
    m_logger(Logging::WARNING) << "Rejecting malformed swap request input";
    return false;
  }

  if (isTakerRateLimited(takerPubKey)) {
    m_logger(Logging::WARNING) << "Taker " << takerPubKey.substr(0, 16) << "... is rate-limited — rejecting";
    return false;
  }

  if (!m_swapRelay) {
    m_logger(Logging::ERROR) << "Swap relay not configured, cannot handle swap request";
    return false;
  }

  CryptoNote::SwapOfferMsg targetOffer;
  bool found = false;
  for (int pair = 0; pair <= static_cast<int>(MAX_SWAP_PAIR_INDEX); ++pair) {
    auto pairOffers = m_swapRelay->getOffers(pair);
    for (const auto& offer : pairOffers) {
      if (offer.offerId == offerId) {
        targetOffer = offer;
        found = true;
        break;
      }
    }
    if (found) break;
  }

  if (!found) {
    m_logger(Logging::ERROR) << "Offer " << offerId << " not found";
    return false;
  }

  if (!targetOffer.isSoftOrder) {
    m_logger(Logging::ERROR) << "Offer " << offerId << " is not a soft order";
    return false;
  }

  // Only the local maker may lock AFK funds for a soft order. Without this check
  // any gossiped soft offer would cause this node to lock its own XFG.
  if (!m_makerKeysSet ||
      std::memcmp(&targetOffer.makerPubKey, &m_makerPublicKey, sizeof(Crypto::PublicKey)) != 0) {
    m_logger(Logging::WARNING) << "Ignoring soft-order request for non-local maker offer "
                               << offerId;
    return false;
  }

  uint64_t fillAmount = amount;
  uint64_t remaining = targetOffer.xfgAmount - targetOffer.filledAmount;
  if (fillAmount == 0 || fillAmount > remaining) {
    fillAmount = remaining;
  }
  if (fillAmount == 0) {
    m_logger(Logging::ERROR) << "Offer " << offerId << " has no remaining amount";
    return false;
  }

  std::string amountRefusal =
      swapAmountRefusal(fillAmount, m_currency.minimumFee(CryptoNote::BLOCK_MAJOR_VERSION_11, MAX_SWAP_NOTES));
  if (amountRefusal.empty()) amountRefusal = noteClaimRefusal(fillAmount);
  if (!amountRefusal.empty()) {
    m_logger(Logging::ERROR) << amountRefusal;
    return false;
  }

  SwapPair pair = static_cast<SwapPair>(targetOffer.pair);
  std::lock_guard<SwapLock> sale(m_saleMutex);
  const SwapFundingState outputs = checkSwapFunding(fillAmount, "");
  if (!outputs.ready()) {
    m_logger(Logging::ERROR) << "Not locking funds for offer " << offerId << ": " << outputs.refusal;
    return false;
  }
  if (!canStartNewSwap(pair, SwapRole::BOB, nullptr, true)) {
    m_logger(Logging::ERROR) << "Chain not ready for new offer fills: " << (int)targetOffer.pair;
    return false;
  }
  IChainClient* client = m_chainRegistry.getClient(pair);

  AtomicAmount requiredCtrAmount = 0;
  {
    if (targetOffer.rateNum == 0) {
      m_logger(Logging::ERROR) << "Invalid (zero) rate for offer " << offerId;
      return false;
    }
    // Integer math — avoid double precision loss on large 1e18-divisor chains.
    //   requiredCtr = fillAmount(atomic XFG) * ctrDivisor / rateNum
    // The 1e7 scaling on rateNum and (implicitly) on fillAmount cancels out.
    const auto* amountDescriptor = swapPairDescriptor(pair);
    if (!amountDescriptor || amountDescriptor->decimals > 38) return false;
    AtomicAmount ctrDiv = 1;
    for (uint8_t i = 0; i < amountDescriptor->decimals; ++i) ctrDiv *= 10;
    requiredCtrAmount = (AtomicAmount(fillAmount) * ctrDiv) / targetOffer.rateNum;
    if (requiredCtrAmount == 0) return false;
  }

  // Bind the reserve proof to this offer (proof message must equal offerId).
  ChainClientResult proofResult = client->verifyReserveProofWide(offerId, requiredCtrAmount, proofOfFunds);
  if (!proofResult.success) {
    m_logger(Logging::ERROR) << "Reserve proof failed for offer " << offerId << ": " << proofResult.error;
    recordTakerFailure(takerPubKey);
    return false;
  }

  // Bind expected taker swap pubkey for later KEY_EXCHANGE (anti first-wins).
  Crypto::PublicKey expectedTaker{};
  if (!takerPubKey.empty() && !Common::podFromHex(takerPubKey, expectedTaker)) {
    m_logger(Logging::WARNING) << "takerPubKey is not valid 32-byte hex — KEY_EXCHANGE will be open";
    std::memset(&expectedTaker, 0, sizeof(expectedTaker));
  }

  std::string lockId;
  std::string adaptorPoint;
  std::string preSig;
  std::string hashLock;

  if (!m_rpc.createAfkLock(fillAmount, 1, targetOffer.pair, lockId, adaptorPoint, preSig, hashLock)) {
    m_logger(Logging::ERROR) << "Failed to create AFK lock for offer " << offerId;
    return false;
  }

  // Maker's counterparty receive address (where the taker's HTLC must pay).
  std::string ctrAddress = client->getReceiveAddress();

  // Persist AFK swap record with expected peer identity when possible.
  {
    static const Crypto::PublicKey ZERO{};
    if (std::memcmp(&expectedTaker, &ZERO, sizeof(ZERO)) != 0) {
      SwapParams afkParams;
      afkParams.swapId = lockId;
      afkParams.pair = pair;
      afkParams.role = SwapRole::BOB;
      afkParams.xfgAmount = fillAmount;
      afkParams.ctrAmount = requiredCtrAmount;
      Common::podFromHex(adaptorPoint, afkParams.adaptorPoint);
      Common::podFromHex(hashLock, afkParams.hashLock);
      afkParams.afkPreSigHex = preSig;
      afkParams.ctrAddress = ctrAddress;
      afkParams.expectedPeerSwapPubKey = expectedTaker;
      afkParams.peerSwapPubKey = expectedTaker; // pre-bind offer identity
      SwapStateMachine afkSm(afkParams);
      afkSm.transition(SwapState::AFK_OFFER_LOCKED);
      if (m_db.saveSwap(afkSm)) {
        m_logger(Logging::INFO) << "AFK swap " << lockId
          << " saved with expectedPeerSwapPubKey="
          << Common::podToHex(expectedTaker);
        // Publish the fill result so the taker can learn the lockId, this
        // maker's P2P endpoint, and the pre-lock material needed to lock the
        // counterparty HTLC (polled via /getswaprequests on fuegod).
        if (m_swapRelay) {
          CryptoNote::SwapRequestResult result;
          result.offerId = offerId;
          result.lockId = lockId;
          result.makerEndpoint = m_publicEndpoint;
          result.adaptorPoint = adaptorPoint;
          result.hashLock = hashLock;
          result.preSig = preSig;
          result.ctrAddress = ctrAddress;
          result.ctrClaimPubKey = client->getClaimPubKey();
          result.createdAt = std::time(nullptr);
          Crypto::Signature makerSignature;
          Crypto::generate_signature(CryptoNote::swapRequestResultHash(takerPubKey, result),
                                     m_makerPublicKey, m_makerSecretKey, makerSignature);
          result.makerSignature = Common::podToHex(makerSignature);
          m_swapRelay->recordSwapRequestResult(takerPubKey, result);
          m_logger(Logging::INFO) << "AFK fill result published for taker "
            << takerPubKey.substr(0, 16) << "...";
        }
      }
    }
  }

  m_logger(Logging::INFO) << "AFK lock " << lockId << " created for " << fillAmount
                          << " of " << remaining << " XFG on offer " << offerId;

  uint64_t newRemaining = remaining - fillAmount;
  if (!m_swapRelay->updateOfferAmount(offerId, newRemaining)) {
    m_logger(Logging::WARNING) << "Failed to update offer fill state for " << offerId;
  }

  return true;
}

bool SwapDaemon::isTakerRateLimited(const std::string& takerPubKey) {
  std::lock_guard<std::mutex> lock(m_takerMutex);
  auto it = m_takerHistory.find(takerPubKey);
  if (it == m_takerHistory.end()) return false;

  time_t now = time(nullptr);
  time_t oneHourAgo = now - 3600;
  it->second.requestTimes.erase(
    std::remove_if(it->second.requestTimes.begin(),
                   it->second.requestTimes.end(),
                   [oneHourAgo](time_t t) { return t < oneHourAgo; }),
    it->second.requestTimes.end()
  );

  if (it->second.failedSwaps >= TAKER_BAN_THRESHOLD) return true;
  if (it->second.requestTimes.size() >= MAX_TAKER_REQUESTS_PER_HOUR) return true;
  return false;
}

void SwapDaemon::recordTakerFailure(const std::string& takerPubKey) {
  std::lock_guard<std::mutex> lock(m_takerMutex);
  time_t now = time(nullptr);

  // Hard cap before inserting: a peer can mint unlimited takerPubKeys, so
  // without this the map grows without bound between prune ticks. Evict the
  // least recently active entry to make room.
  if (m_takerHistory.size() >= MAX_TAKER_HISTORY_ENTRIES &&
      m_takerHistory.find(takerPubKey) == m_takerHistory.end()) {
    auto oldest = std::min_element(
        m_takerHistory.begin(), m_takerHistory.end(),
        [](const auto& a, const auto& b) { return a.second.lastSeen < b.second.lastSeen; });
    if (oldest != m_takerHistory.end()) m_takerHistory.erase(oldest);
  }

  auto& record = m_takerHistory[takerPubKey];
  record.requestTimes.push_back(now);
  record.failedSwaps++;
  record.lastSeen = now;
}

void SwapDaemon::pruneTakerHistory() {
  std::lock_guard<std::mutex> lock(m_takerMutex);
  time_t now = std::time(nullptr);
  for (auto it = m_takerHistory.begin(); it != m_takerHistory.end(); ) {
    it->second.requestTimes.erase(
        std::remove_if(it->second.requestTimes.begin(), it->second.requestTimes.end(),
                       [now](time_t t) { return (now - t) > TAKER_RECORD_TTL_SECONDS; }),
        it->second.requestTimes.end());
    // Expire on inactivity regardless of failedSwaps. Keying the old
    // failedSwaps == 0 condition on a counter that never decreased made every
    // entry that ever failed permanent.
    if (it->second.requestTimes.empty() &&
        (now - it->second.lastSeen) > TAKER_RECORD_TTL_SECONDS) {
      it = m_takerHistory.erase(it);
    } else {
      ++it;
    }
  }
}

void SwapDaemon::setWalletRpc(const std::string& host, uint16_t port, const std::string& user,
                              const std::string& password) {
  m_rpc.setWalletRpc(host, port);
  m_rpc.setWalletAuth(user, password);
}

void SwapDaemon::setSocks5Proxy(const std::string& proxy) {
  if (m_p2p) {
    m_p2p->setSocks5Proxy(proxy);
    m_logger(Logging::INFO) << "SOCKS5 proxy set: " << proxy;
  }
}

void SwapDaemon::setMakerKeys(const Crypto::SecretKey& sk, const Crypto::PublicKey& pk) {
  m_makerSecretKey = sk;
  m_makerPublicKey = pk;
  m_makerKeysSet = true;
  // Wire escrow secret encryption immediately so CLI paths (initiate without
  // start()) can persist adaptorSecret / ourSwapSecKey safely.
  std::string keyInput(Common::podToHex(m_makerSecretKey));
  keyInput += "::swap-escrow-enc-key";
  Crypto::cn_context ctx;
  Crypto::Hash derived;
  Crypto::cn_slow_hash(ctx, keyInput.data(), keyInput.size(), derived, 0, 0, 0);
  m_db.setEncryptionKey(std::string(reinterpret_cast<const char*>(derived.data), sizeof(derived.data)));
}

bool SwapDaemon::loadOfferConfig(const std::string& jsonPath) {
  if (!CryptoNote::parameters::AFK_SOFT_ORDER_EXECUTION_ENABLED) {
    m_logger(Logging::ERROR)
      << "Managed soft orders are disabled until the AFK XFG payout path is trustless";
    return false;
  }
  if (!m_swapRelay) {
    m_logger(Logging::ERROR) << "Swap relay not set, cannot initialize OfferManager";
    return false;
  }
  if (!m_makerKeysSet) {
    m_logger(Logging::ERROR) << "Maker keys not set, cannot initialize OfferManager";
    return false;
  }
  m_offerManager.reset(new OfferManager(
    *m_swapRelay, m_makerSecretKey, m_makerPublicKey, m_logger.getLogger(),
    // refresh=false: this is a per-block poll, not a user-initiated check. OfferManager
    // asks once per offer per block, and refresh=true defeats both the 60s chain
    // readiness cache and the 30s funding cache, putting two RPCs per offer on the tick
    // thread. Every other call site is an explicit action (initiate, accept, AFK lock)
    // and keeps its fresh check.
    [this](uint8_t pair, uint64_t xfgAmount) {
      return canStartNewSwap(static_cast<SwapPair>(pair), SwapRole::BOB, nullptr, false) &&
             offerCanBeFunded(xfgAmount);
    },
    [this](uint8_t pair) {
      const PairQuote quote = currentPairQuote(static_cast<SwapPair>(pair), true);
      return quote.managedOffersAllowed ? quote.rateNum : uint64_t{0};
    }));
  if (!m_offerManager->loadConfig(jsonPath)) {
    m_offerManager.reset();
    return false;
  }
  m_logger(Logging::INFO) << "OfferManager initialized with "
                          << m_offerManager->activeOfferCount() << " offers";
  return true;
}

std::string SwapDaemon::buildPriceStatusJson() {
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  const double liveXfgUsd = m_oracle.getLiveXfgUsd();

  Common::JsonValue out(Common::JsonValue::OBJECT);
  out.insert("xfgUsd", Common::JsonValue(liveXfgUsd));
  out.insert("seedXfgUsd", Common::JsonValue(PriceOracle::getSeedXfgUsd()));
  out.insert("xfgUsdSource", std::string(liveXfgUsd > 0.0 ? "hearth" : "seed"));

  PriceSnapshot snapshot;
  const bool haveSnapshot = m_priceWorker.snapshot(snapshot);
  out.insert("snapshotAvailable", Common::JsonValue(haveSnapshot));
  out.insert("snapshotAgeSec",
             haveSnapshot ? std::max<int64_t>(0, now - snapshot.takenAt) : int64_t{-1});
  out.insert("pollCycles", static_cast<int64_t>(m_priceWorker.cycles()));
  out.insert("secondaryFailures", static_cast<int64_t>(m_priceWorker.consecutiveSecondaryFailures()));

  auto feedToJson = [&](const FeedResult& r) {
    Common::JsonValue f(Common::JsonValue::OBJECT);
    int64_t ok = 0;
    int64_t oldest = 0;
    int64_t newest = 0;
    for (const auto& kv : r.assets) {
      if (!kv.second.ok) continue;
      ++ok;
      const int64_t t = kv.second.observation.providerTimestamp;
      if (oldest == 0 || t < oldest) oldest = t;
      if (t > newest) newest = t;
    }
    f.insert("transportOk", Common::JsonValue(r.transportOk));
    f.insert("reason", r.transportReason);
    f.insert("assets", static_cast<int64_t>(r.assets.size()));
    f.insert("ok", ok);
    f.insert("oldestAgeSec", oldest > 0 ? std::max<int64_t>(0, now - oldest) : int64_t{-1});
    f.insert("newestAgeSec", newest > 0 ? std::max<int64_t>(0, now - newest) : int64_t{-1});
    return f;
  };

  Common::JsonValue feeds(Common::JsonValue::OBJECT);
  if (haveSnapshot) {
    feeds.insert("defillama", feedToJson(snapshot.primary));
    feeds.insert(snapshot.secondary.feedName.empty() ? "secondary" : snapshot.secondary.feedName,
                 feedToJson(snapshot.secondary));
  } else {
    FeedResult none;
    none.transportReason = "no snapshot yet";
    feeds.insert("defillama", feedToJson(none));
    feeds.insert("secondary", feedToJson(none));
  }
  out.insert("feeds", feeds);

  const double xfgUsdForQuote =
      liveXfgUsd > 0.0 ? liveXfgUsd : PriceOracle::getSeedXfgUsd();
  Common::JsonValue::Array pairs;
  pairs.reserve(SWAP_PAIR_COUNT);
  for (const auto& descriptor : SWAP_PAIR_CATALOG) {
    PairQuote q;
    if (haveSnapshot) {
      q = buildPairQuote(descriptor.id, snapshot.primary, &snapshot.secondary,
                         xfgUsdForQuote, m_pricePolicy, now);
    } else {
      q.pair = descriptor.id;
      q.status = QuoteStatus::MISSING_DATA;
      q.reason = "price feeds have not produced a snapshot";
    }
    Common::JsonValue e(Common::JsonValue::OBJECT);
    e.insert("id", static_cast<int64_t>(descriptor.id));
    e.insert("symbol", std::string(descriptor.symbol));
    std::string support = swapPairSupportToString(descriptor.support);
    std::transform(support.begin(), support.end(), support.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    e.insert("support", support);
    e.insert("status", std::string(quoteStatusToString(q.status)));
    e.insert("referenceRate", Common::JsonValue(q.referenceRate));
    e.insert("rateNum", static_cast<int64_t>(q.rateNum));
    e.insert("managedOffersAllowed", Common::JsonValue(q.managedOffersAllowed));
    e.insert("newSwapAllowed", Common::JsonValue(q.newSwapAllowed));
    e.insert("reason", q.reason);
    pairs.push_back(e);
  }
  out.insert("pairs", pairs);
  return out.toString();
}

std::string SwapDaemon::buildStatusJson() {
  std::ostringstream json;
  json << "{";

  json << "\"network\":" << Common::JsonValue(m_network).toString() << ",";
  json << "\"profile\":" << Common::JsonValue(m_profile).toString() << ",";
  json << "\"afk_soft_orders_enabled\":"
       << (CryptoNote::parameters::AFK_SOFT_ORDER_EXECUTION_ENABLED ? "true" : "false")
       << ",";

  uint32_t height = 0;
  m_rpc.getHeight(height);
  json << "\"height\":" << height << ",";

  json << "\"chains\":" << buildChainCatalogJson() << ",";

  json << "\"offers\":[";
  if (m_swapRelay) {
    auto offers = m_swapRelay->getAllOffers();
    for (size_t i = 0; i < offers.size(); ++i) {
      if (i > 0) json << ",";
      json << "{\"offerId\":" << Common::JsonValue(offers[i].offerId).toString()
           << ",\"pair\":" << (int)offers[i].pair
           << ",\"xfgAmount\":" << offers[i].xfgAmount
           << ",\"xfgAmountAtomic\":\"" << offers[i].xfgAmount << "\""
           << ",\"filledAmount\":" << offers[i].filledAmount
           << ",\"filledAmountAtomic\":\"" << offers[i].filledAmount << "\""
           << ",\"rateNum\":" << offers[i].rateNum
           << ",\"rateNumAtomic\":\"" << offers[i].rateNum << "\""
           << ",\"postedHeight\":" << offers[i].postedHeight
           << ",\"ttlBlocks\":" << offers[i].ttlBlocks
           << ",\"timestamp\":" << offers[i].timestamp
           << ",\"isSell\":" << (offers[i].isSell ? "true" : "false")
           << ",\"isSoftOrder\":" << (offers[i].isSoftOrder ? "true" : "false")
           << "}";
    }
  }
  json << "],";

  json << "\"swaps\":[";
  {
    auto swapIds = m_db.listSwaps();
    bool first = true;
    for (const auto& id : swapIds) {
      SwapStateMachine sm;
      if (!m_db.loadSwap(id, sm)) continue;
      if (sm.isTerminal()) continue;
      if (!first) json << ",";
      first = false;
      const auto& p = sm.params();
      json << "{\"swapId\":" << Common::JsonValue(id).toString()
           << ",\"state\":"
           << Common::JsonValue(std::string(swapStateToString(sm.currentState()))).toString()
           << ",\"pair\":" << (int)p.pair
           << ",\"timeoutHeight\":" << p.xfgTimeoutHeight
           << "}";
    }
  }
  json << "],";
  json << "\"prices\":" << buildPriceStatusJson();
  json << "}";
  return json.str();
}

std::string SwapDaemon::buildChainCatalogJson() {
  Common::JsonValue::Array chains;
  chains.reserve(SWAP_PAIR_COUNT);
  for (const auto& descriptor : SWAP_PAIR_CATALOG) {
    const ChainReadiness asAlice = getChainReadiness(descriptor.pair, SwapRole::ALICE, false);
    const ChainReadiness asBob = getChainReadiness(descriptor.pair, SwapRole::BOB, false);
    Common::JsonValue entry(Common::JsonValue::OBJECT);
    entry.insert("id", static_cast<int64_t>(descriptor.id));
    entry.insert("key", std::string(descriptor.key));
    entry.insert("symbol", std::string(descriptor.symbol));
    entry.insert("assetTicker", std::string(descriptor.assetTicker));
    entry.insert("name", std::string(descriptor.displayName));
    entry.insert("family", std::string(swapChainFamilyToString(descriptor.family)));
    uint64_t chainId = descriptor.chainId;
    if (IChainClient* client = getChainClient(descriptor.pair)) {
      const uint64_t configuredChainId = client->configuredChainId();
      if (configuredChainId != 0) chainId = configuredChainId;
    }
    if (chainId <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) {
      entry.insert("chainId", static_cast<int64_t>(chainId));
    } else {
      entry.insert("chainId", std::to_string(chainId));
    }
    // Keep blockTimeMs as the ordering-side value for old dashboard clients;
    // new clients can show both safety bounds explicitly.
    entry.insert("blockTimeMs", static_cast<int64_t>(descriptor.maxBlockTimeMs));
    entry.insert("minBlockTimeMs", static_cast<int64_t>(descriptor.minBlockTimeMs));
    entry.insert("maxBlockTimeMs", static_cast<int64_t>(descriptor.maxBlockTimeMs));
    entry.insert("decimals", static_cast<int64_t>(descriptor.decimals));
    entry.insert("implementation", std::string(swapPairSupportToString(descriptor.support)));
    entry.insert("txEnvelope", std::string(evmTxEnvelopeToString(descriptor.txEnvelope)));
    entry.insert("icon", std::string(descriptor.icon));
    entry.insert("color", std::string(descriptor.color));
    entry.insert("protocol", Common::JsonValue(isProtocolSwapPair(descriptor.id)));
    entry.insert("configured", Common::JsonValue(asAlice.configured));
    entry.insert("ready", Common::JsonValue(asAlice.ready && asBob.ready));
    entry.insert("readinessError", asAlice.ready ? asBob.error : asAlice.error);
    Common::JsonValue readyRoles(Common::JsonValue::ARRAY);
    if (asAlice.ready) readyRoles.pushBack(Common::JsonValue(std::string("alice")));
    if (asBob.ready) readyRoles.pushBack(Common::JsonValue(std::string("bob")));
    entry.insert("readyRoles", readyRoles);
    chains.push_back(std::move(entry));
  }
  return Common::JsonValue(std::move(chains)).toString();
}

bool SwapDaemon::startStatusServer(uint16_t port) {
  m_statusServer.reset(new StatusServer(port,
    [this]() { return this->buildStatusJson(); },
    m_logger.getLogger()));
  if (!m_statusServer->start()) {
    m_statusServer.reset();
    return false;
  }
  return true;
}

} // namespace XfgSwap
