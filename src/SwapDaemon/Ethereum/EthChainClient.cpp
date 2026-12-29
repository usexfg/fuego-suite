#include "EthChainClient.h"
#include "ContractAbi.h"
#include "Common/StringTools.h"
#include "crypto/keccak.h"
#include "crypto/secp_adaptor.h"
#include "../Crypto/Secp256k1Signer.h"
#include "../SwapHashLock.h"
#include "../SwapTimelock.h"
#include <limits>
#include <stdexcept>
#include <cctype>
#include <cstring>
#include <sstream>
#include <iomanip>
#include <limits>

namespace XfgSwap {

namespace {
bool isZeroSecret(const Crypto::SecretKey& s) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
  for (size_t i = 0; i < sizeof(Crypto::SecretKey); ++i) {
    if (p[i]) return false;
  }
  return true;
}

// True when the swap negotiated a PURE point lock on this chain (not the
// PTLC_HTLC_BRIDGE hybrid): lockType == PTLC and Bob published T_secp.
bool ptlcNegotiated(const SwapParams& params) {
  return params.lockType == SwapLockType::PTLC && !params.secpPubHex.empty();
}
} // namespace

// Canonical endian rule (see PointTimelock.sol claim() and ContractAbi):
// Solidity uint256 / libsecp256k1 read scalars BIG-endian; CryptoNote stores
// scalars LITTLE-endian. secp-domain secret bytes = byte-reversed CryptoNote
// scalar bytes. Cross-curve scalar reuse is sound: t < l_ed25519 < n_secp.
std::string EthChainClient::secretBeHex(const Crypto::SecretKey& t) {
  const auto* le = reinterpret_cast<const uint8_t*>(&t);
  std::string hex;
  hex.reserve(64);
  static const char* kDigits = "0123456789abcdef";
  for (int i = 31; i >= 0; --i) {   // reverse => canonical big-endian
    hex.push_back(kDigits[le[i] >> 4]);
    hex.push_back(kDigits[le[i] & 0x0F]);
  }
  return hex;
}

// Inverse of secretBeHex: on-chain revealed BE scalar -> CryptoNote LE
// scalar bytes, ready for XFG adaptor-sig completion.
std::string EthChainClient::secretLeHexFromBe(const std::string& beHex64) {
  if (beHex64.size() != 64) return {};
  std::string out;
  out.reserve(64);
  for (int byte = 31; byte >= 0; --byte) {
    out.push_back(beHex64[2 * byte]);
    out.push_back(beHex64[2 * byte + 1]);
  }
  return out;
}

EthChainClient::EthChainClient(std::unique_ptr<EthRpcClient> rpc, const std::string& address,
                               const std::string& chainName)
  : m_rpc(std::move(rpc)), m_address(address), m_chainName(chainName) {}

std::string EthChainClient::readinessError() {
  if (!m_rpc) return "RPC client is not configured";
  if (!m_rpc->hasSigner()) return "signer is not configured";
  if (!EthRpcClient::isValidEvmAddress(m_address)) return "signer address is invalid";

  uint64_t actualChainId = 0;
  if (!m_rpc->getChainId(actualChainId)) return "RPC chain id query failed";
  if (actualChainId != m_rpc->expectedChainId()) {
    return "RPC chain id mismatch (expected " +
        std::to_string(m_rpc->expectedChainId()) + ", got " +
        std::to_string(actualChainId) + ")";
  }
  if (!EthRpcClient::isValidEvmAddress(m_rpc->htlcRegistry()))
    return "HTLC registry address is not configured";
  if (!m_rpc->hasDeployedHtlcRegistry())
    return "HTLC registry runtime code does not match the pinned HashedTimelock hash, or its ABI probe failed";
  if (pointLockSupport() == PointLockSupport::UNKNOWN)
    return "PointTimelock registry " + m_rpc->ptlcRegistry() +
           " is unreachable or holds code other than the pinned PointTimelock";
  return "";
}


bool EthChainClient::hasDeployedHtlcRegistry() {
  return m_rpc && m_rpc->hasDeployedHtlcRegistry();
}

IChainClient::PointLockSupport EthChainClient::pointLockSupport() const {
  if (!m_rpc || !EthRpcClient::isValidEvmAddress(m_rpc->ptlcRegistry())) return PointLockSupport::NONE;
  std::lock_guard<std::mutex> lock(m_pointLockMutex);
  if (m_pointLockConfirmed) return PointLockSupport::AVAILABLE;
  switch (m_rpc->ptlcRegistryCode()) {
    case EthRpcClient::RegistryCode::PINNED:
      m_pointLockConfirmed = true;
      return PointLockSupport::AVAILABLE;
    case EthRpcClient::RegistryCode::NO_CODE:
      return PointLockSupport::NONE;
    case EthRpcClient::RegistryCode::OTHER_CODE:
    case EthRpcClient::RegistryCode::UNREACHABLE:
      break;
  }
  return PointLockSupport::UNKNOWN;
}

ChainClientResult EthChainClient::lock(const SwapParams& params) {
  try {
    // ── Pure PTLC routing (PointTimelock registry model) ────────────────────
    // lockType == PTLC + published T_secp + registry configured => fund the
    // point lock. Fail-closed: when pure PTLC was negotiated but the registry
    // is missing we must NOT silently fall back to an HTLC deploy — the
    // counterparty verified a point lock and the adaptor equation binds to it.
    if (ptlcNegotiated(params)) {
      if (!supportsPurePtlc())
        return ChainClientResult::fail(m_chainName +
            " point lock negotiated but the pinned PointTimelock is not available");
      Crypto::SecpPubKey secpPub;
      if (!Crypto::hexToSecpPubKey(params.secpPubHex, secpPub))
        return ChainClientResult::fail(m_chainName + " lock: malformed secpPubHex");
      std::string pointAddress =
          EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size());
      if (pointAddress.empty())
        return ChainClientResult::fail(m_chainName + " lock: point-address derivation failed");
      std::string contractId;
      if (!m_rpc->lockPoint(m_address, params.ctrAddress, pointAddress,
                            params.ctrTimeoutBlock, params.ctrAmount, contractId))
        return ChainClientResult::fail(m_chainName + " lockPoint failed");
      return ChainClientResult::ok(contractId);
    }

    // Hashlock MUST be keccak256(adaptorSecret) / params.hashLock from Bob.
    // Alice-locks model: Alice has hashLock (H(t)) but not t; Bob has t for claim.
    std::string hashHex;
    if (!isZeroSecret(params.adaptorSecret)) {
      hashHex = ethHashLockHex(params.adaptorSecret);
    } else {
      // Use Bob's published H(t)
      bool nonzero = false;
      for (size_t i = 0; i < sizeof(params.hashLock); ++i)
        if (reinterpret_cast<const uint8_t*>(&params.hashLock)[i]) { nonzero = true; break; }
      if (!nonzero)
        return ChainClientResult::fail(m_chainName + " lock: no adaptor secret or hashLock");
      hashHex = Common::podToHex(params.hashLock);
    }

    std::string contractAddress;
    bool ok = m_rpc->deployHtlc(
        m_address,
        params.ctrAddress,
        hashHex,
        params.ctrTimeoutBlock,
        params.ctrAmount,
        contractAddress);
    if (!ok) return ChainClientResult::fail(m_chainName + " deployHtlc failed");
    return ChainClientResult::ok(contractAddress);
  } catch (const std::runtime_error& e) {
    auto r = ChainClientResult::fail(m_chainName + " lock error: " + e.what());
    r.fatal = true;
    return r;
  }
}

// True when the lock is open on chain with exactly the agreed amount,
// recipient and hash (or point) and a timeout no earlier than minTimeoutBlock.
bool EthChainClient::lockOpenUntil(const SwapParams& params, uint64_t minTimeoutBlock, std::string& error) {
  // Pure PTLC: verify amount + recipient + pointAddress + not claimed/refunded
  // against the PointTimelock registry. Fail-closed on missing registry.
  if (ptlcNegotiated(params)) {
    if (!supportsPurePtlc()) {
      error = "point lock negotiated but the pinned PointTimelock is not available";
      return false;
    }
    Crypto::SecpPubKey secpPub;
    if (!Crypto::hexToSecpPubKey(params.secpPubHex, secpPub)) {
      error = "malformed secpPubHex";
      return false;
    }
    const std::string expectedPointAddress =
        EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size());
    if (m_rpc->verifyPointLock(params.ctrLockTxId, params.ctrAmount, params.ctrAddress,
                               expectedPointAddress, minTimeoutBlock))
      return true;
    error = "lock not verified (amount/recipient/point/timeout)";
    return false;
  }

  // Prefer H(t) from adaptorSecret; Alice has only published hashLock — use that.
  std::string expectedHash;
  if (!isZeroSecret(params.adaptorSecret)) {
    expectedHash = ethHashLockHex(params.adaptorSecret);
  } else {
    bool nonzero = false;
    for (size_t i = 0; i < sizeof(params.hashLock); ++i)
      if (reinterpret_cast<const uint8_t*>(&params.hashLock)[i]) { nonzero = true; break; }
    if (nonzero)
      expectedHash = Common::podToHex(params.hashLock);
  }
  if (expectedHash.empty()) {
    error = "no hashLock or adaptorSecret";
    return false;
  }
  if (m_rpc->verifyLock(params.ctrLockTxId, params.ctrAmount, params.ctrAddress, expectedHash,
                        minTimeoutBlock))
    return true;
  error = "lock not verified (amount/recipient/hashlock/timeout)";
  return false;
}

// The earliest timeout a lock may have for this tip plus `blocks`; false on a
// missing tip or an overflowing bound.
bool EthChainClient::timeoutFloor(uint64_t blocks, uint64_t& floor, std::string& error) {
  uint64_t tip = 0;
  if (!m_rpc || !m_rpc->getBlockNumber(tip)) {
    error = "chain tip unavailable for timeout safety check";
    return false;
  }
  if (blocks == 0 || tip > std::numeric_limits<uint64_t>::max() - blocks) {
    error = "invalid catalog block-time bound";
    return false;
  }
  floor = tip + blocks;
  return true;
}

bool EthChainClient::settledBlock(const SwapParams& params, uint64_t& block, std::string& tag) {
  const uint32_t required = params.requiredConfirmations ? params.requiredConfirmations : 6;
  uint64_t tip = 0;
  if (!m_rpc || !m_rpc->getBlockNumber(tip) || tip < required) return false;
  block = tip - required + 1;
  std::ostringstream hex;
  hex << "0x" << std::hex << block;
  tag = hex.str();
  return true;
}

// A registry's contract id commits to the sender, the recipient, the amount, the
// hash or point and the timeout, so the lock this side sent is found by its terms.
IChainClient::LockSearch EthChainClient::findLock(const SwapParams& params, ChainClientResult& lock) {
  const bool point = ptlcNegotiated(params);
  std::string contractId;
  if (point) {
    Crypto::SecpPubKey secpPub;
    if (!Crypto::hexToSecpPubKey(params.secpPubHex, secpPub)) return LockSearch::UNKNOWN;
    contractId = EthRpcClient::computePointContractId(
        m_address, params.ctrAddress, params.ctrAmount,
        EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size()), params.ctrTimeoutBlock);
  } else {
    contractId = EthRpcClient::computeContractId(m_address, params.ctrAddress, params.ctrAmount,
                                                 Common::podToHex(params.hashLock), params.ctrTimeoutBlock);
  }
  AtomicAmount amount;
  bool refunded = false;
  if (!m_rpc || contractId.empty() || !m_rpc->readLock(contractId, point, "latest", amount, refunded))
    return LockSearch::UNKNOWN;
  if (amount != 0) {
    lock = ChainClientResult::ok(contractId);
    return LockSearch::FOUND;
  }
  // Both registries refuse a lock whose timeout is not ahead, so one that a
  // settled block at or past the timeout does not hold can never appear.
  uint64_t settled = 0;
  std::string settledTag;
  const bool tooLateToAppear = settledBlock(params, settled, settledTag) && settled >= params.ctrTimeoutBlock &&
                               m_rpc->readLock(contractId, point, settledTag, amount, refunded) && amount == 0;
  return tooLateToAppear ? LockSearch::ABSENT : LockSearch::UNKNOWN;
}

ChainClientResult EthChainClient::matchOwnLock(const SwapParams& params) {
  std::string error;
  if (!lockOpenUntil(params, params.ctrTimeoutBlock, error))
    return ChainClientResult::fail(m_chainName + " " + error);
  return ChainClientResult::ok(params.ctrLockTxId);
}

ChainClientResult EthChainClient::verifyLock(const SwapParams& params) {
  // ctrLockTxId holds the registry contractId (not a tx hash).
  // The counterparty timeout must leave enough blocks to observe the lock,
  // wait confirmations, and claim, at the catalog's fastest credible block
  // interval. A lock whose remaining runway cannot be measured fails closed.
  const uint64_t conf = params.requiredConfirmations ? params.requiredConfirmations : 6;
  uint64_t window = 0;
  uint64_t minTimeoutBlock = 0;
  std::string error;
  if (!minimumCounterpartyWindowBlocks(params.pair, conf, window) ||
      !timeoutFloor(window, minTimeoutBlock, error) || !lockOpenUntil(params, minTimeoutBlock, error))
    return ChainClientResult::fail(m_chainName + " verifyLock: " +
                                   (error.empty() ? std::string("invalid catalog block-time bound") : error));
  return ChainClientResult::ok(params.ctrLockTxId);
}

std::string EthChainClient::claimDeadlineError(const SwapParams& params) {
  uint64_t minTimeoutBlock = 0;
  std::string error;
  if (!timeoutFloor(claimRunwayBlocks(params.pair), minTimeoutBlock, error))
    return m_chainName + " claim check: " + error;
  if (!lockOpenUntil(params, minTimeoutBlock, error))
    return m_chainName + " claim check: the lock is no longer open with a timeout beyond the " +
           std::to_string(claimRunwayBlocks(params.pair)) + "-block claim runway (" + error +
           "); publishing t now could let the locker refund and claim";
  return "";
}

ChainClientResult EthChainClient::claim(const SwapParams& params) {
  try {
    std::string claimTxHash;
    // Pure PTLC: reveal the canonical BIG-endian scalar t via
    // claim(contractId, secret) on the PointTimelock registry.
    if (ptlcNegotiated(params)) {
      if (!supportsPurePtlc())
        return ChainClientResult::fail(m_chainName +
            " point lock negotiated but the pinned PointTimelock is not available");
      bool ok = m_rpc->claimPoint(
          m_address,
          params.ctrLockTxId,
          secretBeHex(params.adaptorSecret),
          claimTxHash);
      if (!ok) return ChainClientResult::fail(m_chainName + " claimPoint failed");
      return ChainClientResult::ok(claimTxHash);
    }

    bool ok = m_rpc->claimHtlc(
        m_address,
        params.ctrLockTxId,
        Common::podToHex(params.adaptorSecret),
        claimTxHash);
    if (!ok) return ChainClientResult::fail(m_chainName + " claimHtlc failed");
    return ChainClientResult::ok(claimTxHash);
  } catch (const std::runtime_error& e) {
    auto r = ChainClientResult::fail(m_chainName + " claim error: " + e.what());
    r.fatal = true;
    return r;
  }
}

ChainClientResult EthChainClient::refund(const SwapParams& params) {
  try {
    std::string refundTxHash;
    std::string slot = params.ctrRefundSlot;
    const auto answered = [&slot](ChainClientResult result) {
      result.chainState = slot;
      return result;
    };
    // Pure PTLC: refund(contractId) on the PointTimelock registry. Selector is
    // identical to the HTLC path (refund(bytes32) — verified in both .sol
    // files), so we route to the shared encoding with the PointTimelock registry as target.
    if (ptlcNegotiated(params)) {
      if (!supportsPurePtlc())
        return ChainClientResult::fail(m_chainName +
            " point lock negotiated but the pinned PointTimelock is not available");
      bool ok = m_rpc->refundPoint(
          m_address,
          params.ctrLockTxId,
          refundTxHash, &slot, params.saveRefundSlot);
      if (!ok) return answered(ChainClientResult::fail(m_chainName + " refundPoint failed"));
      return answered(ChainClientResult::ok(refundTxHash));
    }

    bool ok = m_rpc->refundHtlc(
        m_address,
        params.ctrLockTxId,
        refundTxHash, &slot, params.saveRefundSlot);
    if (!ok) return answered(ChainClientResult::fail(m_chainName + " refundHtlc failed"));
    return answered(ChainClientResult::ok(refundTxHash));
  } catch (const std::runtime_error& e) {
    auto r = ChainClientResult::fail(m_chainName + " refund error: " + e.what());
    r.fatal = true;
    return r;
  }
}

ChainClientResult EthChainClient::getTransactionDetails(
    const std::string& txId, ChainClientResult& result) {
  result = ChainClientResult::fail(m_chainName + " transaction receipt unavailable");
  if (!m_rpc || txId.size() != 66 || txId.substr(0, 2) != "0x") return result;
  EthTxReceipt receipt{};
  uint64_t tip = 0;
  if (!m_rpc->getTransactionReceipt(txId, receipt) || !receipt.success ||
      receipt.blockNumber == 0 || !m_rpc->getBlockNumber(tip) ||
      tip < receipt.blockNumber) return result;
  auto lower = [](std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  };
  if (lower(receipt.txHash) != lower(txId)) return result;
  const uint64_t depth = tip - receipt.blockNumber + 1;
  if (depth > std::numeric_limits<uint32_t>::max()) return result;
  result = ChainClientResult::ok(txId);
  result.confirmed = true;
  result.blockHeight = receipt.blockNumber;
  result.confirmations = static_cast<uint32_t>(depth);
  return result;
}

ChainClientResult EthChainClient::verifyReserveProof(const std::string& expectedMessage,
    uint64_t minAmount, const std::string& proof) {
  return verifyReserveProofWide(expectedMessage, AtomicAmount(minAmount), proof);
}

ChainClientResult EthChainClient::verifyReserveProofWide(const std::string& expectedMessage,
    const AtomicAmount& minAmount, const std::string& proof) {
  size_t c1 = proof.find(':');
  size_t c2 = proof.find(':', c1 + 1);
  if (c1 == std::string::npos || c2 == std::string::npos)
    return ChainClientResult::fail(m_chainName + " reserve proof: invalid format (expected address:signature:message)");

  std::string address   = proof.substr(0, c1);
  std::string sigHex    = proof.substr(c1 + 1, c2 - c1 - 1);
  std::string message   = proof.substr(c2 + 1);

  // Parse 65-byte recoverable signature: r(32) + s(32) + v(1)
  if (sigHex.size() != 130)
    return ChainClientResult::fail(m_chainName + " reserve proof: signature must be 65 bytes hex (130 chars)");

  auto hexNibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };

  std::array<uint8_t, 32> rBytes;
  std::array<uint8_t, 32> sBytes;
  for (int i = 0; i < 32; ++i) {
    rBytes[i] = static_cast<uint8_t>((hexNibble(sigHex[2*i]) << 4) | hexNibble(sigHex[2*i + 1]));
    sBytes[i] = static_cast<uint8_t>((hexNibble(sigHex[64 + 2*i]) << 4) | hexNibble(sigHex[64 + 2*i + 1]));
  }
  uint8_t v = static_cast<uint8_t>((hexNibble(sigHex[128]) << 4) | hexNibble(sigHex[129]));

  CryptoNote::SwapDaemon::Crypto::RecoverableSignature sig;
  sig.r = rBytes;
  sig.s = sBytes;
  sig.recid = (v >= 27) ? static_cast<uint8_t>(v - 27) : v;

  // Compute EIP-191 personal_sign digest: keccak256("\x19Ethereum Signed Message:\n" + len + message)
  std::string prefix = "\x19" "Ethereum Signed Message:\n" + std::to_string(message.size());
  std::vector<uint8_t> eip191(prefix.size() + message.size());
  std::memcpy(eip191.data(), prefix.data(), prefix.size());
  std::memcpy(eip191.data() + prefix.size(), message.data(), message.size());

  std::array<uint8_t, 32> msgHash;
  keccak(eip191.data(), static_cast<int>(eip191.size()), msgHash.data(), 32);

  CryptoNote::SwapDaemon::Crypto::Secp256k1Signer signer;
  std::vector<uint8_t> pubkey;
  try {
    pubkey = signer.recoverPublicKey(msgHash, sig);
  } catch (const std::runtime_error&) {
    return ChainClientResult::fail(m_chainName + " reserve proof: ecrecover failed");
  }

  // Derive ETH address: last 20 bytes of keccak256(pubkey[1..64])
  uint8_t addrHash[32];
  keccak(pubkey.data() + 1, 64, addrHash, 32);

  std::ostringstream derived;
  derived << "0x";
  for (int i = 12; i < 32; ++i) {
    derived << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(addrHash[i]);
  }

  // Case-insensitive compare
  std::string derivedAddr = derived.str();
  if (address.size() != derivedAddr.size())
    return ChainClientResult::fail(m_chainName + " reserve proof: invalid signature (address mismatch)");
  for (size_t i = 0; i < address.size(); ++i) {
    if (std::tolower(address[i]) != std::tolower(derivedAddr[i]))
      return ChainClientResult::fail(m_chainName + " reserve proof: invalid signature (address mismatch)");
  }

  if (!expectedMessage.empty() && message != expectedMessage)
    return ChainClientResult::fail(m_chainName + " reserve proof: message not bound to this offer");

  AtomicAmount balanceWei = 0;
  if (!m_rpc->getBalance(address, balanceWei))
    return ChainClientResult::fail(m_chainName + " reserve proof: balance check RPC failed");
  if (balanceWei < minAmount)
    return ChainClientResult::fail(m_chainName + " reserve proof: insufficient balance (" +
                                   atomicAmountToString(balanceWei) + " < " + atomicAmountToString(minAmount) + ")");

  return ChainClientResult::ok(address);
}

bool EthChainClient::getCurrentHeight(uint64_t& height) {
  return m_rpc->getBlockNumber(height);
}

std::string EthChainClient::tryExtractClaimedSecret(const SwapParams& params) {
  // Read the registry at a block with the required depth. This proves the
  // claimed state even if Bob withholds his transaction ID, and prevents an
  // unrelated old transaction ID from certifying a shallow claim.
  uint64_t block = 0;
  std::string block_tag;
  if (!settledBlock(params, block, block_tag)) return {};

  // Pure PTLC: ctrLockTxId is the PointTimelock contractId; after claim the
  // canonical BIG-endian scalar t is stored on-chain. Reverse it back to the
  // CryptoNote LITTLE-endian scalar our XFG adaptor consumes.
  if (ptlcNegotiated(params)) {
    if (!supportsPurePtlc()) return {};
    return secretLeHexFromBe(
        m_rpc->getClaimedPointSecret(params.ctrLockTxId, block_tag));
  }
  // BRIDGE/HTLC: after claim, preimage is stored on-chain.
  return m_rpc->getClaimedPreimage(params.ctrLockTxId, block_tag);
}

LockRefund EthChainClient::lockRefunded(const SwapParams& params) {
  const bool point = ptlcNegotiated(params);
  uint64_t block = 0;
  std::string block_tag;
  if ((point && !supportsPurePtlc()) || !settledBlock(params, block, block_tag)) return LockRefund::UNKNOWN;
  bool refunded = false;
  if (!m_rpc->getLockRefunded(params.ctrLockTxId, point, block_tag, refunded)) return LockRefund::UNKNOWN;
  return refunded ? LockRefund::REFUNDED : LockRefund::NOT_REFUNDED;
}

bool EthChainClient::hasConfirmedClaim(const SwapParams& params) {
  return !tryExtractClaimedSecret(params).empty();
}

} // namespace XfgSwap
