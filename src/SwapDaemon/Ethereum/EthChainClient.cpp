#include "EthChainClient.h"
#include <ctime>
#include "ContractAbi.h"
#include "Common/StringTools.h"
#include "crypto/keccak.h"
#include "crypto/secp_adaptor.h"
#include "../Crypto/Secp256k1Signer.h"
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

// lockType == PTLC and Bob published T_secp.
bool ptlcNegotiated(const SwapParams& params) {
  return params.lockType == SwapLockType::PTLC && !params.secpPubHex.empty();
}

const char* const FINALIZED = "finalized";
const char* const LATEST = "latest";

const char* const HASH_LOCK_REFUSAL = " swaps use point locks only; a hash lock is not bound to the adaptor point";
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
  switch (pointLockSupport()) {
    case PointLockSupport::AVAILABLE: return finalityError();
    case PointLockSupport::NONE:
      return "EVM swaps need the pinned PointTimelock and there is none at registry '" + m_rpc->ptlcRegistry() + "'";
    case PointLockSupport::UNKNOWN: break;
  }
  return "PointTimelock registry " + m_rpc->ptlcRegistry() +
         " is unreachable or holds code other than the pinned PointTimelock";
}

// A new swap needs a node that says which blocks are final.
std::string EthChainClient::finalityError() {
  EthRpcClient::BlockStamp finalized;
  if (!m_rpc->getBlockStamp(FINALIZED, finalized)) return "RPC node has no \"finalized\" block";
  uint64_t now = 0;
  std::string clockError;
  if (!trustedNow(now, clockError)) return clockError;
  if (now > finalized.timestamp && now - finalized.timestamp > EVM_FINALITY_ALLOWANCE_SECONDS)
    return "the finalized block is " + std::to_string((now - finalized.timestamp) / 60) +
           " minutes old; new swaps allow " + std::to_string(EVM_FINALITY_ALLOWANCE_SECONDS / 60);
  return "";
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
    if (!ptlcNegotiated(params))
      return ChainClientResult::fail(m_chainName + HASH_LOCK_REFUSAL);
    if (!supportsPurePtlc())
      return ChainClientResult::fail(m_chainName + " point lock negotiated but the pinned PointTimelock is not available");
    Crypto::SecpPubKey secpPub;
    if (!Crypto::hexToSecpPubKey(params.secpPubHex, secpPub))
      return ChainClientResult::fail(m_chainName + " lock: malformed secpPubHex");
    std::string pointAddress =
        EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size());
    if (pointAddress.empty())
      return ChainClientResult::fail(m_chainName + " lock: point-address derivation failed");
    const uint64_t conf = params.requiredConfirmations ? params.requiredConfirmations : 6;
    uint64_t window = 0;
    uint64_t minDeadline = 0;
    std::string error;
    if (!minimumCounterpartyWindowTicks(params.pair, conf, window) || !deadlineFloor(window, minDeadline, error))
      return ChainClientResult::notSent(m_chainName + " lock: " + error);
    if (params.ctrDeadline < minDeadline)
      return ChainClientResult::notSent(m_chainName + " lock: the deadline leaves too little time to claim");
    std::string contractId;
    std::string txHash;
    bool mayBeSent = false;
    if (!m_rpc->lockPoint(m_address, params.ctrAddress, pointAddress,
                          params.ctrDeadline, params.ctrAmount, contractId, &mayBeSent, &txHash,
                          params.saveLockSlot)) {
      if (!mayBeSent) return ChainClientResult::notSent(m_chainName + " lockPoint was not sent");
      ChainClientResult unknown = ChainClientResult::fail(
          m_chainName + " lockPoint got no receipt; the lock may have been sent: contract " + contractId +
          ", transaction " + txHash);
      unknown.txId = contractId;
      return unknown;
    }
    return ChainClientResult::ok(contractId);
  } catch (const std::runtime_error& e) {
    auto r = ChainClientResult::fail(m_chainName + " lock error: " + e.what());
    r.fatal = true;
    return r;
  }
}

// True when the lock is open on chain with exactly the agreed amount,
// recipient and point and a deadline no earlier than minDeadline.
bool EthChainClient::lockOpenUntil(const SwapParams& params, uint64_t minDeadline, std::string& error,
                                  const std::string& blockTag, bool evenIfSpent) {
  if (!ptlcNegotiated(params)) {
    error = m_chainName + HASH_LOCK_REFUSAL;
    return false;
  }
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
                             expectedPointAddress, minDeadline, blockTag, evenIfSpent))
    return true;
  error = "lock not verified at the " + blockTag + " block (amount/recipient/point/deadline)";
  return false;
}

// The earliest deadline a lock may have for now plus `ticks` seconds; false when
// the time cannot be read or the bound overflows.
bool EthChainClient::deadlineFloor(uint64_t ticks, uint64_t& floor, std::string& error) {
  uint64_t now = 0;
  if (!trustedNow(now, error)) return false;
  if (ticks == 0 || now > std::numeric_limits<uint64_t>::max() - ticks) {
    error = "invalid catalog block-time bound";
    return false;
  }
  floor = now + ticks;
  return true;
}

// The registry's contract id commits to the sender, the recipient, the amount, the
// point and the deadline, so the lock this side sent is found by its
// terms. One the seller has claimed, or that was refunded, was still sent.
IChainClient::LockSearch EthChainClient::findLock(const SwapParams& params, ChainClientResult& lock) {
  Crypto::SecpPubKey secpPub;
  if (!m_rpc || !ptlcNegotiated(params) || !supportsPurePtlc() || params.ctrDeadline == 0 ||
      !Crypto::hexToSecpPubKey(params.secpPubHex, secpPub))
    return LockSearch::UNKNOWN;
  std::istringstream saved(params.ctrLockSlot);
  uint64_t nonce = 0;
  std::string sender;
  const bool slotSaved = static_cast<bool>(saved >> nonce >> sender) && EthRpcClient::isValidEvmAddress(sender);
  const std::string contractId = EthRpcClient::computePointContractId(
      slotSaved ? sender : m_address, params.ctrAddress, params.ctrAmount,
      EthAbi::derivePointAddressFromSecpBytes(secpPub.data.data(), secpPub.data.size()), params.ctrDeadline);
  // The id is the caller's to show even when the lock is not seen.
  lock = ChainClientResult::fail("");
  lock.txId = contractId;
  AtomicAmount amount;
  bool refunded = false;
  if (!m_rpc->readLock(contractId, LATEST, amount, refunded)) return LockSearch::UNKNOWN;
  if (amount != 0) {
    // What the registry holds is checked against the terms, not taken from the id.
    SwapParams terms = params;
    terms.ctrLockTxId = contractId;
    std::string unused;
    if (!lockOpenUntil(terms, params.ctrDeadline, unused, LATEST, true)) return LockSearch::UNKNOWN;
    lock = ChainClientResult::ok(contractId);
    return LockSearch::FOUND;
  }
  // Every other read is at this one block, so no two nodes' views are mixed.
  EthRpcClient::BlockStamp finalized;
  if (!m_rpc->getBlockStamp(FINALIZED, finalized) || !m_rpc->readLockAt(contractId, finalized, amount) || amount != 0)
    return LockSearch::UNKNOWN;
  // The registry refuses a lock whose deadline is not ahead.
  if (finalized.timestamp >= params.ctrDeadline) return LockSearch::ABSENT;
  // The nonce it was sent with is used up, and not by a lock under this id.
  uint64_t used = 0;
  return slotSaved && m_rpc->transactionCountAt(sender, finalized, used) && used > nonce ? LockSearch::ABSENT
                                                                                        : LockSearch::UNKNOWN;
}

ChainClientResult EthChainClient::matchOwnLock(const SwapParams& params) {
  std::string error;
  if (!lockOpenUntil(params, params.ctrDeadline, error, LATEST, true))
    return ChainClientResult::fail(m_chainName + " " + error);
  return ChainClientResult::ok(params.ctrLockTxId);
}

ChainClientResult EthChainClient::verifyLock(const SwapParams& params) {
  // ctrLockTxId holds the registry contractId (not a tx hash). The deadline must
  // leave time to see the lock become final and then claim it.
  const uint64_t conf = params.requiredConfirmations ? params.requiredConfirmations : 6;
  uint64_t window = 0;
  uint64_t minDeadline = 0;
  std::string error;
  if (!minimumCounterpartyWindowTicks(params.pair, conf, window) ||
      !deadlineFloor(window, minDeadline, error) || !lockOpenUntil(params, minDeadline, error))
    return ChainClientResult::fail(m_chainName + " verifyLock: " +
                                   (error.empty() ? std::string("invalid catalog block-time bound") : error));
  return ChainClientResult::ok(params.ctrLockTxId);
}

// t is published only for a lock that is final and still open with the whole
// runway left. Once t is public, any claim that can still land is worth sending,
// and the contract's rule, the block time, alone says which can.
std::string EthChainClient::claimDeadlineError(const SwapParams& params) {
  const uint64_t runway = params.claimSecretIsPublic ? 1 : claimRunwayTicks(params.pair);
  uint64_t minDeadline = 0;
  std::string error;
  if (params.claimSecretIsPublic) {
    uint64_t blockTime = 0;
    if (!getRefundClockNow(blockTime))
      return m_chainName + " claim check: the node did not answer with a latest block time";
    minDeadline = blockTime + 1;
  } else if (!deadlineFloor(runway, minDeadline, error)) {
    return m_chainName + " claim check: " + error;
  }
  if ((!params.claimSecretIsPublic && !lockOpenUntil(params, minDeadline, error, FINALIZED)) ||
      !lockOpenUntil(params, minDeadline, error, LATEST))
    return m_chainName + " claim check: the lock is not open with a deadline beyond the " +
           std::to_string(runway) + "-second claim runway (" + error +
           "); publishing t now could let the locker refund and claim";
  return "";
}

ChainClientResult EthChainClient::claim(const SwapParams& params) {
  try {
    std::string claimTxHash;
    if (!ptlcNegotiated(params))
      return ChainClientResult::fail(m_chainName + HASH_LOCK_REFUSAL);
    if (!supportsPurePtlc())
      return ChainClientResult::fail(m_chainName + " point lock negotiated but the pinned PointTimelock is not available");
    const std::string late = claimDeadlineError(params);
    if (!late.empty()) return ChainClientResult::notSent(late);
    bool mayBeSent = false;
    std::string slot = params.ctrClaimSlot;
    uint64_t waiting = 0;
    const bool sent = m_rpc->claimPoint(m_address, params.ctrLockTxId, secretBeHex(params.adaptorSecret), claimTxHash,
                                        &slot, params.saveClaimSlot, &mayBeSent,
                                        params.claimSecretIsPublic ? nullptr : &waiting);
    if (waiting > 0)
      return ChainClientResult::notSent(m_chainName + " claim: " + std::to_string(waiting) + " older transactions of " +
                                        m_address + " are waiting to be mined; a claim sent now would publish t " +
                                        "and wait behind them");
    ChainClientResult result = sent        ? ChainClientResult::ok(claimTxHash)
                               : mayBeSent ? ChainClientResult::fail(m_chainName + " claimPoint failed")
                                           : ChainClientResult::notSent(m_chainName + " claimPoint was not sent");
    result.chainState = slot;
    return result;
  } catch (const std::runtime_error& e) {
    auto r = ChainClientResult::fail(m_chainName + " claim error: " + e.what());
    r.fatal = true;
    return r;
  }
}

ChainClientResult EthChainClient::bumpClaim(const SwapParams& params) {
  if (!ptlcNegotiated(params)) return ChainClientResult::notSent(m_chainName + HASH_LOCK_REFUSAL);
  SwapParams terms = params;
  terms.claimSecretIsPublic = true;
  std::string slot = params.ctrClaimSlot;
  terms.saveClaimSlot = [&slot, &params](const std::string& next) {
    slot = next;
    return !params.saveClaimSlot || params.saveClaimSlot(next);
  };
  ChainClientResult result = claim(terms);
  if (!result.success && EthRpcClient::slotAtFeeCap(slot))
    result.error += "; its fee is at the 500 gwei ceiling and is not raised further";
  return result;
}

ChainClientResult EthChainClient::refund(const SwapParams& params) {
  try {
    std::string refundTxHash;
    std::string slot = params.ctrRefundSlot;
    const auto answered = [&slot](ChainClientResult result) {
      result.chainState = slot;
      return result;
    };
    if (!ptlcNegotiated(params))
      return ChainClientResult::fail(m_chainName + HASH_LOCK_REFUSAL);
    if (!supportsPurePtlc())
      return ChainClientResult::fail(m_chainName + " point lock negotiated but the pinned PointTimelock is not available");
    bool mayBeSent = false;
    if (!m_rpc->refundPoint(m_address, params.ctrLockTxId, refundTxHash, &slot, params.saveRefundSlot,
                            &mayBeSent))
      return answered(mayBeSent ? ChainClientResult::fail(m_chainName + " refundPoint failed")
                                : ChainClientResult::notSent(m_chainName + " refundPoint was not sent"));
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

// The latest block time, believed only while it agrees with the local clock.
bool EthChainClient::trustedNow(uint64_t& now, std::string& error) {
  uint64_t blockTime = 0;
  if (!getRefundClockNow(blockTime)) {
    error = "the node did not answer with a latest block time";
    return false;
  }
  const uint64_t local = static_cast<uint64_t>(std::time(nullptr));
  const uint64_t skew = blockTime > local ? blockTime - local : local - blockTime;
  if (skew > EVM_MAX_CLOCK_SKEW_SECONDS) {
    error = "the node's latest block time and this computer's clock differ by " + std::to_string(skew / 60) +
            " minutes; new swaps, locks and claims wait until they agree within " +
            std::to_string(EVM_MAX_CLOCK_SKEW_SECONDS / 60);
    return false;
  }
  now = std::max(blockTime, local);
  return true;
}

bool EthChainClient::getDeadlineClockNow(uint64_t& now) {
  std::string unused;
  return trustedNow(now, unused);
}

// The contract opens a refund by block time, so the local clock has no say.
bool EthChainClient::getRefundClockNow(uint64_t& now) {
  EthRpcClient::BlockStamp latest;
  if (!m_rpc || !m_rpc->getBlockStamp("latest", latest)) return false;
  now = latest.timestamp;
  return true;
}

bool EthChainClient::transactionReverted(const std::string& txId) {
  EthTxReceipt receipt{};
  return m_rpc && m_rpc->getTransactionReceipt(txId, receipt) && receipt.blockNumber != 0 && !receipt.success;
}

std::string EthChainClient::tryExtractClaimedSecret(const SwapParams& params) {
  if (!m_rpc || !ptlcNegotiated(params) || !supportsPurePtlc()) return {};
  return secretLeHexFromBe(m_rpc->getClaimedPointSecret(params.ctrLockTxId, LATEST));
}

// Refunded only once final. Otherwise NOT_REFUNDED while the latest block still
// shows the lock open, so that a lagging "finalized" never stops a refund.
LockRefund EthChainClient::lockRefunded(const SwapParams& params) {
  if (!m_rpc || !ptlcNegotiated(params) || !supportsPurePtlc()) return LockRefund::UNKNOWN;
  bool refunded = false;
  if (m_rpc->getLockRefunded(params.ctrLockTxId, FINALIZED, refunded) && refunded) return LockRefund::REFUNDED;
  std::string unused;
  return lockOpenUntil(params, 0, unused, LATEST) ? LockRefund::NOT_REFUNDED : LockRefund::UNKNOWN;
}

bool EthChainClient::hasConfirmedClaim(const SwapParams& params) {
  if (!m_rpc || !ptlcNegotiated(params) || !supportsPurePtlc()) return false;
  return !m_rpc->getClaimedPointSecret(params.ctrLockTxId, FINALIZED).empty();
}

} // namespace XfgSwap
