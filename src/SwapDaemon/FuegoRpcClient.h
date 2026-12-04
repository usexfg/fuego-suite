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

#include <map>
#include <string>
#include <cstdint>
#include <vector>
#include "crypto/hash.h"
#include "crypto/crypto.h"
#include "FuegoRpcWire.h"

namespace CryptoNote { struct Transaction; }

namespace XfgSwap {

struct NodeInfo {
  uint32_t height;
  uint64_t difficulty;
  uint64_t txCount;
  uint8_t blockMajorVersion;
  std::string status;
};

// Live Hearth pool price from fuegod /get_fuego_price
struct FuegoPrice {
  uint64_t reserveXfg;
  uint64_t reserveHeat;
  uint64_t spotPrice;           // XFG/HEAT × 10^18
  uint64_t redemptionPriceNum;
  uint64_t redemptionPriceDenom;
  double   xfgHeatRatio;        // parsed from string
  double   hearthstoneUsd;      // parsed from string
  double   xfgSpotUsd;          // parsed from string
};

// Result from a wallet RPC transfer call.
struct TransferResult {
  std::string txHash;       // hex-encoded transaction hash
  std::string txSecretKey;  // hex-encoded tx secret key
};

// Minimal parsed output from a fetched transaction.
enum class TxPresence { PRESENT, ABSENT, UNKNOWN };

struct TxOutputInfo {
  uint64_t amount;
  Crypto::PublicKey targetKey;  // KeyOutput target public key
  bool isSwapEscrow = false;    // TransactionOutputSwapEscrow
  Crypto::PublicKey escrowClaimKey;
  Crypto::PublicKey escrowRefundKey;
  Crypto::PublicKey escrowAdaptorPoint;
  uint32_t escrowRefundTimeout = 0;
};

// Decoy output for ring signature construction.
struct RandomOutputEntry {
  uint64_t globalIndex;
  Crypto::PublicKey outKey;
};

class FuegoRpcClient {
public:
  FuegoRpcClient(const std::string& host, uint16_t port);

  // Configure the wallet RPC endpoint (separate from fuegod).
  // Must be called before sendTransfer().
  void setWalletRpc(const std::string& host, uint16_t port);

  // Set authentication credentials for wallet RPC.
  void setWalletAuth(const std::string& user, const std::string& pass) {
    m_walletUser = user; m_walletPass = pass;
  }

  // Token required by fuegod swap-control RPC (X-Swap-Token / Bearer) when configured.
  void setSwapControlToken(const std::string& token) { m_swapToken = token; }

  // Bounds on one HTTP reply: body bytes and total wall-clock time across every recv.
  void setResponseLimits(uint64_t maxBodyBytes, uint64_t totalTimeoutMs) {
    m_maxResponseBodyBytes = maxBodyBytes;
    m_totalTimeoutMs = totalTimeoutMs;
  }

  // Convenience: POST to fuegod
  std::string daemonPost(const std::string& path, const std::string& body);

  // Query /getheight
  bool getHeight(uint32_t& height);
  // Unlocked, spendable XFG in atomic units, from the wallet RPC "getbalance"
  // `available_balance` field. Returns false on any failure so callers can fail closed rather than assume
  // the wallet is funded.
  bool getSpendableBalance(uint64_t& atomic);

  // Relay via /sendrawtransaction
  bool sendRawTransaction(const std::string& txHex);

  // Query /getinfo
  bool getInfo(NodeInfo& info);

  // Query /get_fuego_price — live Hearth pool XFG/USD price
  bool getFuegoPrice(FuegoPrice& price);

  // ── Wallet RPC (talks to fire_wallet --rpc-bind-port) ──

  // Send XFG via wallet RPC "transfer" method.
  // address: base58-encoded destination, amount: atomic units.
  // Returns true on success, fills result with tx hash and secret key.
  bool sendTransfer(const std::string& address, uint64_t amount,
                    uint64_t mixin, TransferResult& result);

  // Call create_afk_lock on the wallet RPC
  bool createAfkLock(uint64_t amount, uint32_t timeout_hours, uint8_t pair, std::string& lockId, std::string& adaptorPoint, std::string& preSig, std::string& hashLock);

  // Pay out an AFK swap: wallet verifies the taker's proof-of-claim
  // (final signature over the maker's pre-sig), extracts the secret, and
  // sends XFG to the payout address. lockId == the AFK swap record id.
  bool claimAfkSwap(const std::string& lockId,
                    const std::string& finalSigHex,
                    const std::string& targetChain,
                    const std::string& feeAddress,
                    const std::string& payoutAddress,
                    std::string& txHash);

  // The local wallet's primary XFG address (taker's AFK payout address).
  bool getWalletAddress(std::string& address);

  // Confirmed wallet transactions (wallet RPC get_transfers), in wallet order.
  bool getWalletTransfers(std::vector<FuegoRpcWire::WalletTransferRef>& refs);

  // ── Daemon RPC for tx inspection ──

  // Fetch and parse a full transaction (chain or pool) by hash.
  bool getTransaction(const std::string& txHashHex, CryptoNote::Transaction& tx);

  // Per-amount global output indexes of a confirmed transaction's outputs, in output order.
  bool getTransactionGlobalIndexes(const std::string& txHashHex, std::vector<uint64_t>& indexes);

  // Whether the node already has this key image spent on chain. Pool spends are not included;
  // getPoolSpentKeyImages covers those.
  bool isKeyImageSpent(const Crypto::KeyImage& keyImage, bool& spent);

  // ABSENT only on an explicit missed_tx answer; any transport or parse failure is UNKNOWN.
  // The pool is not consulted.
  TxPresence probeTransactionOnChain(const std::string& txHashHex);

  // Key images spent by every transaction in the node's pool (one /get_pool_changes.bin call).
  bool getPoolSpentKeyImages(std::vector<Crypto::KeyImage>& keyImages);

  // Chain transactions by hash in as few calls as the node's per-request cap allows. Fails if
  // any hash is missing. The result is keyed by the transaction hash as lowercase hex.
  bool getTransactionsByHash(const std::vector<std::string>& txHashesHex,
                             std::map<std::string, CryptoNote::Transaction>& transactions);

  // Fetch a transaction by hash and extract its outputs.
  // txHashHex: 64-char hex hash. Returns false if tx not found.
  bool getTransactionOutputs(const std::string& txHashHex,
                             std::vector<TxOutputInfo>& outputs);

  // Main-chain confirmations for a transaction. Pool transactions return zero.
  // Returns false when the transaction or chain status cannot be verified.
  bool getTransactionConfirmations(const std::string& txHashHex,
                                   uint32_t& confirmations);

  // Get random outputs for ring decoys at a given amount.
  // Returns `count` random {global_index, public_key} pairs via the JSON endpoint.
  bool getRandomOutputs(uint64_t amount, uint64_t count,
                        std::vector<RandomOutputEntry>& entries);
  // Lookup output keys at explicit per-amount global indexes (descriptor
  // verification for the shared swap ring). Returns false on RPC failure;
  // entries missing on-chain keep their globalIndex with a zeroed key.
  bool getOutputsAt(uint64_t amount, const std::vector<uint64_t>& indexes,
                    std::vector<RandomOutputEntry>& entries);

  // Resolve an alias name to an XFG address. Returns false if not found.
  bool resolveAlias(const std::string& alias, std::string& addressOut);

  bool checkReserveProof(const std::string& address, const std::string& message,
                         const std::string& signature, bool& good, uint64_t& total);

private:
  // Synchronous HTTP POST to an arbitrary host:port
  std::string httpPost(const std::string& host, uint16_t port,
                       const std::string& path, const std::string& body,
                       const std::string& basicCredentials = "", bool sendSwapToken = false);

  // Convenience: JSON-RPC call to wallet RPC
  std::string walletJsonRpc(const std::string& method, const std::string& params);

  std::string m_host;
  uint16_t m_port;

  // Wallet RPC endpoint (optional, needed for sendTransfer)
  std::string m_walletHost;
  uint16_t m_walletPort = 0;
  std::string m_walletUser;
  std::string m_walletPass;
  std::string m_swapToken;
  uint64_t m_maxResponseBodyBytes = 16ULL * 1024 * 1024;
  uint64_t m_totalTimeoutMs = 30000;
};

} // namespace XfgSwap
