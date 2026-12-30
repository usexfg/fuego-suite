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

#include "SwapDaemon/SwapLock.h"
#include <functional>
#include <mutex>
#include <string>
#include <cstdint>
#include <vector>
#include <array>
#include "../SwapTypes.h"

namespace XfgSwap {

enum class EthTxType : uint8_t { Legacy = 0, Eip1559 = 2 };

struct EthTxReceipt {
  std::string txHash;
  std::string contractAddress;
  uint64_t blockNumber = 0;
  bool success = false;            // status == 1
  uint64_t gasUsed = 0;
};

// keccak256 of the committed runtime code (PointTimelock_sol_PointTimelock.bin-runtime),
// built by contracts/artifacts-build with solc 0.8.34 (optimizer, 200 runs, EVM paris);
// the contract has no immutables, so the deployed code equals it.
// test_htlc_registry_pin recomputes it from the artifact.
constexpr const char* CANONICAL_PTLC_REGISTRY_CODE_HASH =
    "aca04d42fd5feac12dbad647338ef843bf4c367e2fee6225e45a8bf37a9b0ee1";

// True when `runtimeCodeHex` ("0x..." from eth_getCode) hashes to `codeHashHex`.
bool runtimeCodeMatchesHash(const std::string& runtimeCodeHex, const std::string& codeHashHex);

// The deterministic deployment proxy (CREATE2 factory) deployed at the same
// address on most EVM chains. Calldata = 32-byte salt || init code.
constexpr const char* DETERMINISTIC_DEPLOYMENT_PROXY = "0x4e59b44847b379578588920ca78fbf26c0b4956c";
// The creation artifact deployed through that proxy with a zero salt: the same
// address on every chain that has the proxy, so one address is pinned and
// audited. test_htlc_registry_pin recomputes it.
constexpr const char* CANONICAL_PTLC_REGISTRY_ADDRESS = "0x5dfcff64d98e0e3b32960df72be6200856d37f6b";

// keccak256(0xff || deployer || salt || keccak256(initCode))[12:], "0x" + 40 hex.
std::string create2Address(const std::string& deployerHex, const std::vector<uint8_t>& salt32,
                           const std::vector<uint8_t>& initCode);

class EthRpcClient {
public:
  // Construct with JSON-RPC endpoint.
  EthRpcClient(const std::string& host, uint16_t port);

  // Construct with JSON-RPC endpoint + signer credentials.
  // privKeyHex: 64-char hex of the 32-byte secp256k1 private key.
  // signerAddress: "0x..." Ethereum address derived from privKeyHex (caller must
  //   derive and supply; see Secp256k1Signer::derivePublicKey + keccak256(pubkey[1..]).
  // chainId: EIP-155 chain ID (1 = mainnet, 11155111 = Sepolia, etc.).
  // txType: EIP-1559 (default) or Legacy.
  EthRpcClient(const std::string& host, uint16_t port,
               const std::string& privKeyHex,
               const std::string& signerAddress,
               uint64_t chainId,
               EthTxType txType = EthTxType::Eip1559);

  ~EthRpcClient() { clear(); }

  // Parsed endpoint details. Full http(s) URLs, including provider paths such
  // as Avalanche's /ext/bc/C/rpc, are accepted in the legacy `host` argument.
  const std::string& endpointUrl() const { return m_endpointUrl; }
  const std::string& rpcPath() const { return m_rpcPath; }
  bool usesTls() const { return m_scheme == "https"; }

  bool hasSigner() const { return m_hasSigner; }
  uint64_t expectedChainId() const { return m_chainId; }
  bool getChainId(uint64_t& chainId);
  bool isExpectedChain();

  // Basic queries
  bool getBlockNumber(uint64_t& blockNum);
  struct BlockStamp {
    uint64_t number = 0;
    uint64_t timestamp = 0;  // unix seconds
    std::string hash;        // empty when the node does not give one
  };
  // The header at `block_tag`. False when the node does not answer it with a
  // number and a plausible unix time.
  bool getBlockStamp(const std::string& block_tag, BlockStamp& stamp);
  // Reads of the state at exactly `block`: by its hash where the node takes one,
  // otherwise by its number.
  bool readLockAt(const std::string& contractIdHex, const BlockStamp& block, AtomicAmount& amount);
  bool transactionCountAt(const std::string& address, const BlockStamp& block, uint64_t& count);
  bool getBalance(const std::string& address, AtomicAmount& balanceWei);
  bool getTransactionReceipt(const std::string& txHash, EthTxReceipt& receipt);
  bool getNonce(const std::string& address, uint64_t& nonce);
  bool getTransactionCount(const std::string& address, const std::string& tag, uint64_t& count);

  // Contract interaction
  // Deploy the HashedTimelock contract (returns tx hash)
  bool deployContract(const std::string& fromAddress,
                      const std::string& bytecode,
                      uint64_t gasLimit,
                      std::string& txHash);

  // Call a contract method (state-changing; signs and broadcasts raw tx)
  bool sendTransaction(const std::string& from, const std::string& to,
                       const std::string& data, const AtomicAmount& value,
                       uint64_t gasLimit, std::string& txHash);

  bool callContract(const std::string& to, const std::string& data,
                    std::string& result,
                    const std::string& block_tag = "latest");

  // Send raw signed transaction
  bool sendRawTransaction(const std::string& signedTxHex, std::string& txHash, bool* refused = nullptr);

  static bool isValidEvmAddress(const std::string& address);

  enum class RegistryCode { PINNED, NO_CODE, OTHER_CODE, UNREACHABLE };
  // What eth_getCode returns at `address`, judged against `codeHashHex`.
  RegistryCode registryCode(const std::string& address, const std::string& codeHashHex);
  RegistryCode ptlcRegistryCode() { return registryCode(m_ptlcRegistry, CANONICAL_PTLC_REGISTRY_CODE_HASH); }

  // Set the pre-deployed PointTimelock registry address ("0x...").
  // Pure PTLC (EVM side): locks keyed by a secp256k1 point address instead of
  // H(t). Empty => pure PTLC unavailable and the chain stays BRIDGE (HTLC).
  void setPtlcRegistry(const std::string& registryAddress) { m_ptlcRegistry = registryAddress; }
  const std::string& ptlcRegistry() const { return m_ptlcRegistry; }

  // ─── PointTimelock operations (PointTimelock.sol registry model) ──────────
  //
  // The contract is deployed once; locks are keyed by a secp256k1 point address
  // and identified by contractId. The claim secret is the
  // CryptoNote scalar t in canonical BIG-endian form (byte-reversed CryptoNote
  // LE storage) — see PointTimelock.sol claim() and ContractAbi endianness rule.

  // Compute contractId = keccak256(abi.encodePacked(sender, recipient, value,
  // pointAddress, deadline)) matching Solidity PointTimelock.lock().
  static std::string computePointContractId(const std::string& sender,
                                            const std::string& recipient,
                                            const AtomicAmount& valueWei,
                                            const std::string& pointAddress,
                                            uint64_t deadline);

  // Call lock() on the PointTimelock registry. contractIdHex is the id the lock
  // has if it is mined, set even when the call fails after sending; sentTxHash
  // is the hash of the transaction that was sent.
  bool lockPoint(const std::string& fromAddress,
                 const std::string& recipientAddress,
                 const std::string& pointAddress,
                 uint64_t deadline,
                 const AtomicAmount& valueWei,
                 std::string& contractIdHex,
                   bool* mayBeSent = nullptr,
                   std::string* sentTxHash = nullptr,
                 // Given "nonce sender" of the lock before it is sent; false and it is not sent.
                 const std::function<bool(const std::string&)>& saveSender = std::function<bool(const std::string&)>());

  // Transactions of the signer that are sent and not mined.
  bool getWaitingTransactions(uint64_t& waiting);

  // Verify via getContract(contractId): amount, recipient, pointAddress,
  // not claimed/refunded. Empty expected* args skip that comparison.
  // AUDIT 6.1: minDeadline (0 = skip) rejects a lock whose on-chain timeout
  // is too near: the locker could refund before we can safely claim.
  bool verifyPointLock(const std::string& contractIdHex,
                       const AtomicAmount& expectedWei,
                       const std::string& expectedRecipient = "",
                       const std::string& expectedPointAddress = "",
                       uint64_t minDeadline = 0,
                       const std::string& block_tag = "latest", bool evenIfSpent = false);

  // If claimed, returns 64-char hex of the canonical big-endian scalar t;
  // empty if not claimed / error.
  std::string getClaimedPointSecret(const std::string& contractIdHex,
                                    const std::string& block_tag = "latest");

  // Reads what the registry holds for `contractId` at `block_tag`. The amount
  // is zero when it holds no such lock; false only when it cannot be read.
  bool readLock(const std::string& contractIdHex, const std::string& block_tag, AtomicAmount& amount,
                bool& refunded);

  // Reads whether the registry holds `contractId` as refunded at `block_tag`.
  // False when that cannot be read or the registry holds no such lock.
  bool getLockRefunded(const std::string& contractIdHex, const std::string& block_tag,
                       bool& refunded);

  // Claim ETH via PointTimelock: claim(contractId, secret) on the
  // PointTimelock registry. secretHex32 is the canonical BIG-endian scalar t
  // (byte-reversed CryptoNote LE storage — see ContractAbi endian rule).
  bool claimPoint(const std::string& fromAddress,
                  const std::string& contractIdHex,
                  const std::string& secretHex32,
                  std::string& claimTxHash,
                  std::string* slot = nullptr,
                  const std::function<bool(const std::string&)>& save = std::function<bool(const std::string&)>(),
                  bool* mayBeSent = nullptr,
                  uint64_t* waiting = nullptr);

  using SlotSaver = std::function<bool(const std::string&)>;

  // True when the transaction in `slot` already pays the most a fee may be raised to.
  static bool slotAtFeeCap(const std::string& slot);

  // Refund ETH after timeout via PointTimelock: refund(contractId) on the
  // PointTimelock registry.
  bool refundPoint(const std::string& fromAddress,
                   const std::string& contractIdHex,
                   std::string& refundTxHash,
                  std::string* slot = nullptr,
                  const SlotSaver& save = SlotSaver(),
                   bool* mayBeSent = nullptr);

  // Estimate gas for a transaction (eth_estimateGas).
  bool estimateGas(const std::string& to, const std::string& data,
                   const AtomicAmount& valueWei, uint64_t& gasEstimate);

private:
  bool sendClaim(const std::string& registry, const std::string& contractIdHex, const std::string& secretHex32,
                 std::string& claimTxHash, std::string* slot, const SlotSaver& save, bool* mayBeSent,
                 uint64_t* waiting);
  // Test access for offline transaction-envelope vectors. Production callers
  // use sendTransaction(), which estimates fees and broadcasts the result.
  friend struct EthRpcClientTestAccess;

  std::string httpPost(const std::string& path, const std::string& body);
  std::string jsonRpc(const std::string& method, const std::string& params);

  // Sign an EIP-155 transaction and broadcast it via eth_sendRawTransaction.
  // to: 20-byte address (empty for contract deploy).
  // data: calldata bytes.
  // valueWei: ETH value to send.
  // gasCeiling: the most gas the buffered estimate may set as the limit.
  // Returns the tx hash on success.
  // Throws std::runtime_error if the signer private key is not configured.
  // With a slot, a transaction still pending from an earlier call is replaced
  // at its nonce instead of being queued behind. The new slot is saved before
  // the transaction is sent; if it cannot be saved nothing is sent.
  // With `waiting`, nothing is sent while earlier transactions of this account
  // are pending, and their number is stored there.
  bool signAndSend(const std::vector<uint8_t>& to,
                   const std::vector<uint8_t>& data,
                   const AtomicAmount& valueWei,
                   uint64_t gasCeiling,
                   std::string& txHash,
                   std::string* slot = nullptr,
                   const SlotSaver& save = SlotSaver(),
                   bool* mayBeSent = nullptr,
                   uint64_t* waiting = nullptr,
                   uint64_t gasFloor = 0);

  struct SentSlot {
    uint64_t nonce = 0;
    uint64_t maxFee = 0;
    uint64_t priorityFee = 0;
    bool acknowledged = false;
    std::vector<std::string> hashes;
  };
  static std::string encodeSlot(const SentSlot& slot);
  static bool decodeSlot(const std::string& text, SentSlot& slot);
  enum class TxLookup { FOUND, NOT_FOUND, UNKNOWN };
  TxLookup lookUpTransaction(const std::string& txHash);

  // The gas estimate is already buffered by estimateGas(). Fees remain
  // uint64 wei-per-gas and uint64 gas units; only their product and total are
  // widened for exact, overflow-safe balance comparison.
  static bool transactionFundingSufficient(const AtomicAmount& balanceWei,
                                            const AtomicAmount& valueWei,
                                            uint64_t gasLimit,
                                            uint64_t feePerGasWei,
                                            uint64_t estimatedGas);

  // Keep the eth_estimateGas request envelope shared with offline tests so
  // the sender used for simulation cannot silently diverge from the signer.
  static std::string buildEstimateGasParams(const std::string& from,
                                             const std::string& to,
                                             const std::string& data,
                                             const AtomicAmount& valueWei);

  // Build a signed raw EIP-155 (type-0) transaction.
  std::vector<uint8_t> buildLegacySignedTx(uint64_t nonce,
                                           uint64_t gasPriceWei,
                                           uint64_t gasLimit,
                                           const std::vector<uint8_t>& to,
                                           const AtomicAmount& valueWei,
                                           const std::vector<uint8_t>& data);

  // Build a signed raw EIP-1559 (type-2) transaction.
  std::vector<uint8_t> buildEip1559SignedTx(uint64_t nonce,
                                            uint64_t maxPriorityFeePerGas,
                                            uint64_t maxFeePerGas,
                                            uint64_t gasLimit,
                                            const std::vector<uint8_t>& to,
                                            const AtomicAmount& valueWei,
                                            const std::vector<uint8_t>& data);

  // Estimate dynamic fees for EIP-1559.
  bool estimateFees(uint64_t& maxPriorityFeePerGas, uint64_t& maxFeePerGas);

  // Refuse RPC-suggested fee envelopes above the same 500 gwei ceiling used
  // for legacy transactions. Never silently turn a high quote into a signed
  // transaction with an operator-unapproved maximum fee.
  static bool calculateCappedEip1559Fees(uint64_t suggestedTipWei,
                                          uint64_t baseFeeWei,
                                          uint64_t& maxPriorityFeePerGas,
                                          uint64_t& maxFeePerGas);
  static constexpr uint64_t MAX_FEE_PER_GAS_WEI = 500000000000ULL;

  // Query eth_gasPrice for legacy (type-0) transactions.
  // Returns false if the RPC call fails; caller should use m_gasPriceFallback.
  bool queryGasPrice(uint64_t& gasPriceWei);

  void configureEndpoint(const std::string& endpoint, uint16_t fallbackPort);

  std::string m_scheme;
  std::string m_host;
  uint16_t    m_port;
  std::string m_rpcPath;
  std::string m_endpointUrl;

  // Signing credentials — empty if not configured.
  std::array<uint8_t, 32> m_privKey;   // zeroed if not configured
  std::string              m_signerAddress;
  uint64_t                 m_chainId = 0;
  bool                     m_hasSigner = false;
  // One transaction of this account is made and sent at a time.
  SwapLock                 m_sendMutex{LockRank::SEND};

  // Pre-deployed PointTimelock registry address ("0x..." + 40 hex).
  // Empty => this chain cannot start a swap.
  std::string m_ptlcRegistry;

  // Transaction type: EIP-1559 (default) or Legacy.
  EthTxType m_txType = EthTxType::Eip1559;

  // Fallback gas price for legacy transactions (wei).
  // Used when eth_gasPrice RPC call fails.
  uint64_t m_gasPriceFallback = 20000000000ULL; // 20 gwei

  void clear();
};

} // namespace XfgSwap
