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

#include "CryptoNoteCore/SwapFunding.h"
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <cstdint>
#include <utility>
#include <vector>
#include "crypto/hash.h"
#include "crypto/crypto.h"

namespace XfgSwap {

struct NodeInfo {
  uint32_t height;
  uint64_t difficulty;
  uint64_t txCount;
  uint8_t blockMajorVersion;
  std::string status;
};

// What a transaction lookup learned: the node has it, answered that it does not,
// or could not be asked (network or parse failure).
enum class NodeLookup { Found, Missing, Error };

// Whether the node holds a key image as spent, or could not be asked.
enum class SpentState { Unspent, Spent, Unknown };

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
struct TxOutputInfo {
  uint64_t amount;
  Crypto::PublicKey targetKey;  // KeyOutput target public key
};

enum class PaymentResult { SENT, NOTHING_SENT, UNKNOWN };

struct SwapPayment {
  struct Output {
    Crypto::PublicKey key;
    uint64_t amount = 0;
    uint32_t outputIndex = 0;
    uint32_t globalIndex = 0;
  };

  bool inPool = false;
  Crypto::Hash txHash{};
  uint32_t blockHeight = 0;
  std::string blockHash;
  uint32_t confirmations = 0;
  uint8_t blockMajorVersion = 0;
  bool hasUnlockTime = false;
  uint64_t unlockTime = 0;
  std::vector<Output> outputs;
};

// Decoy output for ring signature construction.
struct RandomOutputEntry {
  uint64_t globalIndex;
  Crypto::PublicKey outKey;
  bool unlockKnown = false;
  bool unlocked = false;
};

using DecoyDraw = std::function<bool(uint64_t count, std::vector<RandomOutputEntry>& offered)>;
bool drawNoteDecoys(const DecoyDraw& draw, const std::vector<Crypto::PublicKey>& excluded,
                    std::vector<RandomOutputEntry>& decoys);

std::string fundingLockTimeRefusal(const SwapPayment& payment);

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

  // Run wallet optimize/fusion to consolidate dust outputs.
  // Returns tx_hash + tx_secret_key in TransferResult.
  bool optimizeWallet(uint64_t threshold, TransferResult& result);

  // Convenience: POST to fuegod
  std::string daemonPost(const std::string& path, const std::string& body);

  // Query /getheight
  bool getHeight(uint32_t& height);
  bool nodeHasCaughtUpPast(uint32_t height);
  // False when the wallet does not say which of its sends pay any of the keys.
  bool walletSendsPaying(const std::vector<std::string>& keys, std::vector<std::string>& txHashes);
  bool getUpgradeHeights(std::vector<uint32_t>& heights);
  // Unlocked, spendable XFG in atomic units, from the wallet's /getbalance `available`
  // field. Returns false on any failure so callers can fail closed rather than assume
  // the wallet is funded.
  bool getSpendableBalance(uint64_t& atomic);

  // Relay via /sendrawtransaction
  bool sendRawTransaction(const std::string& txHex);

  // Query /getcurrencyid — returns genesis block hash 
  bool getCurrencyId(std::string& genesisHashHex);

  // Query /getinfo
  bool getInfo(NodeInfo& info);

  // Query /get_fuego_price — live Hearth pool XFG/USD price
  bool getFuegoPrice(FuegoPrice& price);

  // Feed XFG/USD market value back to fuegod (PI controller removed — value is ignored)
  bool setXfgMarketValue(uint64_t val);

  // ── Wallet RPC (talks to fire_wallet --rpc-bind-port) ──

  // Send XFG via wallet RPC "transfer" method.
  // address: base58-encoded destination, amount: atomic units.
  // Returns true on success, fills result with tx hash and secret key.
  // Pays `notes` (key hex, amount) straight to per-note output keys via the
  // wallet RPC swap_funding_check; false when the wallet gives no usable answer.
  bool swapFundingCheck(uint64_t escrowTotal, uint64_t feeTotal, CryptoNote::SwapFundingReport& report);
  // wallet RPC split_for_swap; `error` carries the wallet's refusal.
  // `mayHaveBeenSent` is set unless the answer shows that nothing left the wallet.
  bool splitForSwap(uint64_t escrowTotal, uint64_t feeTotal, uint64_t maxFee, std::string& txHash, uint64_t& fee,
                    std::string& error, bool& mayHaveBeenSent, uint64_t* neededFee = nullptr);
  // wallet RPC fund_swap_notes; txHash and txSecretKey come back in `result`.
  PaymentResult fundSwapNotes(const std::vector<std::pair<std::string, uint64_t>>& notes, uint64_t mixin,
                              TransferResult& result, uint64_t reserve = 0);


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

  // ── Daemon RPC for tx inspection ──

  // Fetch a transaction by hash and extract its outputs.
  // txHashHex: 64-char hex hash. Returns false if tx not found.
  bool getTransactionOutputs(const std::string& txHashHex,
                             std::vector<TxOutputInfo>& outputs);

  // Same lookup, telling "the node does not have it" (Missing) from "could not
  // ask" (Error).
  NodeLookup lookupTransactionOutputs(const std::string& txHashHex,
                                      std::vector<TxOutputInfo>& outputs);

  bool findSwapPayments(const std::string& txHashHex, const std::vector<std::string>& outputKeys,
                        uint32_t fromHeight, std::vector<SwapPayment>& payments);

  SpentState keyImageSpentState(const Crypto::KeyImage& keyImage);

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
  bool reportsUnlockState();
  bool getOutputsAt(uint64_t amount, const std::vector<uint64_t>& indexes,
                    std::vector<RandomOutputEntry>& entries);

  // Resolve an alias name to an XFG address. Returns false if not found.
  bool resolveAlias(const std::string& alias, std::string& addressOut);

  bool checkReserveProof(const std::string& address, const std::string& message,
                         const std::string& signature, bool& good, uint64_t& total);

private:
  // Synchronous HTTP POST to an arbitrary host:port
  std::string httpPost(const std::string& host, uint16_t port,
                       const std::string& path, const std::string& body, const std::string& authorization = "");

  // Convenience: JSON-RPC call to wallet RPC
  std::string walletJsonRpc(const std::string& method, const std::string& params);

  struct ScanProgress {
    uint32_t next = 0;
    std::string lastHash;
    std::vector<SwapPayment> payments;
  };
  std::mutex m_scanMutex;
  std::map<std::string, ScanProgress> m_scans;

  std::string m_host;
  uint16_t m_port;

  // Wallet RPC endpoint (optional, needed for sendTransfer)
  std::string m_walletHost;
  uint16_t m_walletPort = 0;
  std::string m_walletUser;
  std::string m_walletPass;
  std::string m_swapToken;
};

} // namespace XfgSwap
