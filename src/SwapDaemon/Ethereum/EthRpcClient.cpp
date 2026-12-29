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

#include "EthRpcClient.h"
#include "ContractAbi.h"
#include "Crypto/Secp256k1Signer.h"
#include "Crypto/RlpEncoder.h"
#include "crypto/keccak.h"
#include "crypto/hash.h"
#include "Common/StringTools.h"
#include <HTTP/httplib.h>

#include <atomic>
#include <cctype>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <iomanip>
#include <algorithm>
#include <array>
#include <limits>

namespace XfgSwap {

// ---------------------------------------------------------------------------
// Hex helpers
// ---------------------------------------------------------------------------

// Gas ceilings for the registry calls, about twice the use measured before
// refunds on the pinned HashedTimelock and PointTimelock bytecode (lock 142k,
// claim 108k, refund 85k) so a hardfork repricing state access still fits.
static constexpr uint64_t LOCK_GAS_CEILING = 300000;
static constexpr uint64_t CLAIM_GAS_CEILING = 250000;
static constexpr uint64_t REFUND_GAS_CEILING = 200000;

static uint64_t hexToUint64(const std::string& hex) {
  std::string s = hex;
  if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s = s.substr(2);
  }
  // Empty, malformed, and oversized quantities are not zero.  UINT64_MAX is
  // the parser sentinel and every RPC caller below rejects it.
  if (s.empty() || s.size() > 16) return UINT64_MAX;
  uint64_t result = 0;
  for (char c : s) {
    result <<= 4;
    if (c >= '0' && c <= '9')      result |= static_cast<uint64_t>(c - '0');
    else if (c >= 'a' && c <= 'f') result |= static_cast<uint64_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') result |= static_cast<uint64_t>(c - 'A' + 10);
    else return UINT64_MAX;
  }
  return result;
}

static std::string uint64ToHex(uint64_t val) {
  if (val == 0) return "0x0";
  std::ostringstream oss;
  oss << "0x" << std::hex << val;
  return oss.str();
}

static bool hexToAtomicAmount(const std::string& hex, AtomicAmount& amount) {
  if (hex.size() < 3 || hex[0] != '0' || (hex[1] != 'x' && hex[1] != 'X') ||
      hex.size() > 66) return false;
  AtomicAmount parsed = 0;
  for (size_t i = 2; i < hex.size(); ++i) {
    const char c = hex[i];
    unsigned nibble = 0;
    if (c >= '0' && c <= '9') nibble = static_cast<unsigned>(c - '0');
    else if (c >= 'a' && c <= 'f') nibble = static_cast<unsigned>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') nibble = static_cast<unsigned>(c - 'A' + 10);
    else return false;
    parsed = (parsed << 4) | nibble;
  }
  amount = parsed;
  return true;
}

static std::string atomicAmountToHex(const AtomicAmount& amount) {
  if (amount == 0) return "0x0";
  const auto bytes = atomicAmountToBigEndian(amount);
  static constexpr char digits[] = "0123456789abcdef";
  std::string result = "0x";
  bool started = false;
  for (uint8_t byte : bytes) {
    const unsigned high = byte >> 4;
    const unsigned low = byte & 0x0f;
    if (high || started) { result += digits[high]; started = true; }
    if (low || started) { result += digits[low]; started = true; }
  }
  return result;
}

// ---------------------------------------------------------------------------
// Minimal JSON value extraction helpers (no external JSON library dependency)
// ---------------------------------------------------------------------------

// Extract a string value for a given key from a flat JSON object.
// Returns empty string if not found. Handles null values.
static std::string jsonGetString(const std::string& json, const std::string& key) {
  std::string needle = "\"" + key + "\"";
  auto pos = json.find(needle);
  if (pos == std::string::npos) return "";

  // Skip past key and colon
  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return "";
  ++pos;

  // Skip whitespace
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
                                json[pos] == '\n' || json[pos] == '\r')) {
    ++pos;
  }

  if (pos >= json.size()) return "";

  // Handle null
  if (json.compare(pos, 4, "null") == 0) return "";

  // Must be a quoted string
  if (json[pos] != '"') return "";
  ++pos;

  std::string result;
  while (pos < json.size() && json[pos] != '"') {
    if (json[pos] == '\\' && pos + 1 < json.size()) {
      ++pos; // skip escape
    }
    result += json[pos];
    ++pos;
  }
  return result;
}

// Check if a JSON object has an "error" field that is non-null
static bool jsonHasError(const std::string& json) {
  std::string needle = "\"error\"";
  auto pos = json.find(needle);
  if (pos == std::string::npos) return false;

  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return false;
  ++pos;

  // Skip whitespace
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
                                json[pos] == '\n' || json[pos] == '\r')) {
    ++pos;
  }

  // null means no error
  if (pos + 4 <= json.size() && json.compare(pos, 4, "null") == 0) return false;
  return true;
}

// Extract "result" from top-level JSON-RPC response.
// For string results, strips quotes. For object results, returns the raw substring.
static std::string jsonGetResult(const std::string& json) {
  std::string needle = "\"result\"";
  auto pos = json.find(needle);
  if (pos == std::string::npos) return "";

  pos = json.find(':', pos + needle.size());
  if (pos == std::string::npos) return "";
  ++pos;

  // Skip whitespace
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' ||
                                json[pos] == '\n' || json[pos] == '\r')) {
    ++pos;
  }

  if (pos >= json.size()) return "";

  // null
  if (json.compare(pos, 4, "null") == 0) return "";

  // Quoted string
  if (json[pos] == '"') {
    ++pos;
    std::string result;
    while (pos < json.size() && json[pos] != '"') {
      if (json[pos] == '\\' && pos + 1 < json.size()) {
        ++pos;
      }
      result += json[pos];
      ++pos;
    }
    return result;
  }

  // Object or array — find matching brace/bracket
  if (json[pos] == '{' || json[pos] == '[') {
    char open = json[pos];
    char close = (open == '{') ? '}' : ']';
    int depth = 1;
    size_t start = pos;
    ++pos;
    bool inStr = false;
    while (pos < json.size() && depth > 0) {
      if (json[pos] == '\\' && inStr) {
        ++pos; // skip escaped char
      } else if (json[pos] == '"') {
        inStr = !inStr;
      } else if (!inStr) {
        if (json[pos] == open)  ++depth;
        if (json[pos] == close) --depth;
      }
      ++pos;
    }
    return json.substr(start, pos - start);
  }

  // Number or boolean — read until delimiter
  {
    size_t start = pos;
    while (pos < json.size() && json[pos] != ',' && json[pos] != '}' &&
           json[pos] != ']' && json[pos] != ' ' && json[pos] != '\n') {
      ++pos;
    }
    return json.substr(start, pos - start);
  }
}

// ---------------------------------------------------------------------------
// EthRpcClient
// ---------------------------------------------------------------------------

// ─── hex utilities ─────────────────────────────────────────────────────────

static std::vector<uint8_t> hexToBytes(const std::string& hex) {
  std::string s = hex;
  if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s = s.substr(2);
  if (s.size() % 2 != 0) s = "0" + s;
  std::vector<uint8_t> out(s.size() / 2);
  for (size_t i = 0; i < out.size(); ++i) {
    unsigned b;
    sscanf(s.c_str() + i * 2, "%02x", &b);
    out[i] = static_cast<uint8_t>(b);
  }
  return out;
}

static std::string bytesToHex(const uint8_t* data, size_t len, bool prefix = true) {
  std::string s = prefix ? "0x" : "";
  char buf[3];
  for (size_t i = 0; i < len; ++i) {
    snprintf(buf, 3, "%02x", data[i]);
    s += buf;
  }
  return s;
}

static std::string bytesToHex(const std::vector<uint8_t>& v, bool prefix = true) {
  return bytesToHex(v.data(), v.size(), prefix);
}

// ─── EthRpcClient constructors ──────────────────────────────────────────────

EthRpcClient::EthRpcClient(const std::string& host, uint16_t port)
  : m_port(0) {
  configureEndpoint(host, port);
  m_privKey.fill(0);
}

EthRpcClient::EthRpcClient(const std::string& host, uint16_t port,
                            const std::string& privKeyHex,
                            const std::string& signerAddress,
                            uint64_t chainId,
                            EthTxType txType)
  : m_port(0), m_signerAddress(signerAddress), m_chainId(chainId),
    m_txType(txType) {
  configureEndpoint(host, port);
  if (privKeyHex.size() != 64 ||
      !std::all_of(privKeyHex.begin(), privKeyHex.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
      })) {
    throw std::invalid_argument("EthRpcClient: privKeyHex must be 32 bytes (64 hex chars)");
  }
  auto nibble = [](char c) -> uint8_t {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return static_cast<uint8_t>(c - 'a' + 10);
  };
  for (size_t i = 0; i < m_privKey.size(); ++i) {
    m_privKey[i] = static_cast<uint8_t>((nibble(privKeyHex[i * 2]) << 4) |
                                        nibble(privKeyHex[i * 2 + 1]));
  }

  try {
    if (!isValidEvmAddress(m_signerAddress)) {
      throw std::invalid_argument("EthRpcClient: signerAddress must be 0x followed by 40 hex chars");
    }
    CryptoNote::SwapDaemon::Crypto::Secp256k1Signer signer;
    const auto pubkey = signer.derivePublicKey(m_privKey);
    uint8_t addressHash[32];
    keccak(pubkey.data() + 1, 64, addressHash, 32);
    const std::string derived = bytesToHex(addressHash + 12, 20);
    auto lower = [](std::string value) {
      for (char& c : value)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return value;
    };
    if (lower(derived) != lower(m_signerAddress)) {
      throw std::invalid_argument("EthRpcClient: signerAddress does not match private key");
    }
    m_hasSigner = true;
  } catch (...) {
    clear();
    throw;
  }
}

// ---------------------------------------------------------------------------
// Endpoint parsing + HTTP(S) transport
// ---------------------------------------------------------------------------

void EthRpcClient::clear() {
  volatile uint8_t* p = m_privKey.data();
  for (size_t i = 0; i < m_privKey.size(); ++i) p[i] = 0;
  m_hasSigner = false;
}

void EthRpcClient::configureEndpoint(const std::string& endpoint, uint16_t fallbackPort) {
  if (endpoint.empty()) throw std::invalid_argument("EthRpcClient: empty RPC endpoint");

  std::string rest = endpoint;
  bool explicitScheme = false;
  if (rest.compare(0, 8, "https://") == 0) {
    m_scheme = "https";
    rest.erase(0, 8);
    explicitScheme = true;
  } else if (rest.compare(0, 7, "http://") == 0) {
    m_scheme = "http";
    rest.erase(0, 7);
    explicitScheme = true;
  } else if (rest.find("://") != std::string::npos) {
    throw std::invalid_argument("EthRpcClient: RPC endpoint must use http or https");
  } else {
    m_scheme = fallbackPort == 443 ? "https" : "http";
  }

  const size_t pathPos = rest.find('/');
  std::string authority = pathPos == std::string::npos ? rest : rest.substr(0, pathPos);
  m_rpcPath = pathPos == std::string::npos ? "/" : rest.substr(pathPos);
  if (m_rpcPath.empty()) m_rpcPath = "/";
  if (authority.empty()) throw std::invalid_argument("EthRpcClient: RPC endpoint has no host");

  auto parsePort = [](const std::string& text) -> uint16_t {
    if (text.empty()) throw std::invalid_argument("EthRpcClient: empty RPC endpoint port");
    size_t consumed = 0;
    unsigned long parsed = 0;
    try {
      parsed = std::stoul(text, &consumed, 10);
    } catch (const std::exception&) {
      throw std::invalid_argument("EthRpcClient: invalid RPC endpoint port");
    }
    if (consumed != text.size() || parsed == 0 || parsed > 65535) {
      throw std::invalid_argument("EthRpcClient: invalid RPC endpoint port");
    }
    return static_cast<uint16_t>(parsed);
  };

  bool explicitPort = false;
  if (authority.front() == '[') {
    const size_t bracket = authority.find(']');
    if (bracket == std::string::npos)
      throw std::invalid_argument("EthRpcClient: malformed IPv6 RPC endpoint");
    m_host = authority.substr(0, bracket + 1);
    if (bracket + 1 < authority.size()) {
      if (authority[bracket + 1] != ':')
        throw std::invalid_argument("EthRpcClient: malformed RPC endpoint port");
      m_port = parsePort(authority.substr(bracket + 2));
      explicitPort = true;
    }
  } else {
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(':') == colon) {
      m_host = authority.substr(0, colon);
      m_port = parsePort(authority.substr(colon + 1));
      explicitPort = true;
    } else {
      m_host = authority;
    }
  }
  if (m_host.empty()) throw std::invalid_argument("EthRpcClient: RPC endpoint has no host");
  if (!explicitPort) {
    m_port = explicitScheme ? (m_scheme == "https" ? 443 : 80) : fallbackPort;
    if (m_port == 0) m_port = m_scheme == "https" ? 443 : 80;
  }
  if (m_port == 0) throw std::invalid_argument("EthRpcClient: invalid RPC endpoint port");

  m_endpointUrl = m_scheme + "://" + m_host + ":" + std::to_string(m_port);
}

std::string EthRpcClient::httpPost(const std::string& path, const std::string& body) {
  try {
    httplib::Client client(m_endpointUrl);
    client.set_connection_timeout(10, 0);
    client.set_read_timeout(10, 0);
    client.set_write_timeout(10, 0);
    client.enable_server_certificate_verification(true);
    const std::string& requestPath = path == "/" ? m_rpcPath : path;
    auto response = client.Post(requestPath, body, "application/json");
    if (!response || response->status < 200 || response->status >= 300) return "";
    return response->body;
  } catch (const std::exception&) {
    return "";
  }
}

// ---------------------------------------------------------------------------
// JSON-RPC wrapper
// ---------------------------------------------------------------------------

std::string EthRpcClient::jsonRpc(const std::string& method, const std::string& params) {
  static std::atomic<int> requestId{1};

  std::ostringstream body;
  body << "{\"jsonrpc\":\"2.0\",\"method\":\"" << method
       << "\",\"params\":" << params
       << ",\"id\":" << requestId++ << "}";

  return httpPost("/", body.str());
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool EthRpcClient::isValidEvmAddress(const std::string& address) {
  if (address.size() != 42 || address.compare(0, 2, "0x") != 0) return false;
  for (size_t i = 2; i < address.size(); ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(address[i]))) return false;
  }
  return true;
}

bool EthRpcClient::getChainId(uint64_t& chainId) {
  const std::string response = jsonRpc("eth_chainId", "[]");
  if (response.empty() || jsonHasError(response)) return false;
  const std::string result = jsonGetResult(response);
  if (result.empty()) return false;
  chainId = hexToUint64(result);
  return chainId != UINT64_MAX;
}

bool EthRpcClient::isExpectedChain() {
  uint64_t actual = 0;
  return m_chainId != 0 && getChainId(actual) && actual == m_chainId;
}

bool runtimeCodeMatchesHash(const std::string& runtimeCodeHex, const std::string& codeHashHex) {
  if (runtimeCodeHex.size() <= 2 || runtimeCodeHex.compare(0, 2, "0x") != 0 ||
      runtimeCodeHex.size() % 2 != 0 || codeHashHex.size() != 64)
    return false;
  std::vector<uint8_t> code;
  code.reserve((runtimeCodeHex.size() - 2) / 2);
  for (size_t i = 2; i < runtimeCodeHex.size(); i += 2) {
    const std::string byteHex = runtimeCodeHex.substr(i, 2);
    if (!std::isxdigit(static_cast<unsigned char>(byteHex[0])) ||
        !std::isxdigit(static_cast<unsigned char>(byteHex[1])))
      return false;
    code.push_back(static_cast<uint8_t>(std::stoul(byteHex, nullptr, 16)));
  }
  Crypto::Hash digest;
  Crypto::cn_fast_hash(code.data(), code.size(), digest);  // CryptoNote fast hash is keccak-256
  std::string lower = codeHashHex;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return Common::podToHex(digest) == lower;
}

std::string create2Address(const std::string& deployerHex, const std::vector<uint8_t>& salt32,
                           const std::vector<uint8_t>& initCode) {
  const std::string deployer = deployerHex.compare(0, 2, "0x") == 0 ? deployerHex.substr(2) : deployerHex;
  if (deployer.size() != 40 || salt32.size() != 32) return "";
  std::vector<uint8_t> preimage = {0xff};
  for (size_t i = 0; i < deployer.size(); i += 2) {
    const std::string byteHex = deployer.substr(i, 2);
    if (!std::isxdigit(static_cast<unsigned char>(byteHex[0])) ||
        !std::isxdigit(static_cast<unsigned char>(byteHex[1])))
      return "";
    preimage.push_back(static_cast<uint8_t>(std::stoul(byteHex, nullptr, 16)));
  }
  preimage.insert(preimage.end(), salt32.begin(), salt32.end());
  Crypto::Hash initCodeHash;
  Crypto::cn_fast_hash(initCode.data(), initCode.size(), initCodeHash);
  const uint8_t* initHashBytes = reinterpret_cast<const uint8_t*>(&initCodeHash);
  preimage.insert(preimage.end(), initHashBytes, initHashBytes + sizeof(initCodeHash));
  Crypto::Hash addressHash;
  Crypto::cn_fast_hash(preimage.data(), preimage.size(), addressHash);
  return "0x" + Common::podToHex(addressHash).substr(24);
}

EthRpcClient::RegistryCode EthRpcClient::registryCode(const std::string& address, const std::string& codeHashHex) {
  if (!isValidEvmAddress(address)) return RegistryCode::NO_CODE;
  const std::string response = jsonRpc("eth_getCode", "[\"" + address + "\",\"latest\"]");
  if (response.empty() || jsonHasError(response)) return RegistryCode::UNREACHABLE;
  const std::string code = jsonGetResult(response);
  if (code.size() < 2 || code.compare(0, 2, "0x") != 0 || (code.size() - 2) % 2 != 0) return RegistryCode::UNREACHABLE;
  bool hasNonzeroByte = false;
  for (size_t i = 2; i < code.size(); ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(code[i]))) return RegistryCode::UNREACHABLE;
    hasNonzeroByte |= code[i] != '0';
  }
  if (!hasNonzeroByte) return RegistryCode::NO_CODE;
  return runtimeCodeMatchesHash(code, codeHashHex) ? RegistryCode::PINNED : RegistryCode::OTHER_CODE;
}

bool EthRpcClient::hasDeployedHtlcRegistry() {
  if (registryCode(m_htlcRegistry, m_htlcRegistryCodeHash) != RegistryCode::PINNED) return false;

  // A deployed address is not necessarily our HTLC registry. Query the
  // read-only getContract ABI with an unused id before enabling new swaps.
  // The expected registry returns a zero-filled 8-word tuple for that id.
  const std::string probeId(64, '0');
  std::string contractData;
  if (!callContract(m_htlcRegistry, EthAbi::encodeGetContract(probeId),
                    contractData)) return false;
  EthAbi::ContractInfo ignored{};
  return EthAbi::decodeGetContract(contractData, ignored);
}

bool EthRpcClient::getBlockNumber(uint64_t& blockNum) {
  std::string resp = jsonRpc("eth_blockNumber", "[]");
  if (resp.empty() || jsonHasError(resp)) return false;

  std::string result = jsonGetResult(resp);
  if (result.empty()) return false;

  blockNum = hexToUint64(result);
  return blockNum != UINT64_MAX;
}

bool EthRpcClient::getBalance(const std::string& address, AtomicAmount& balanceWei) {
  std::string params = "[\"" + address + "\",\"latest\"]";
  std::string resp = jsonRpc("eth_getBalance", params);
  if (resp.empty() || jsonHasError(resp)) return false;

  std::string result = jsonGetResult(resp);
  if (result.empty()) return false;

  return hexToAtomicAmount(result, balanceWei);
}

bool EthRpcClient::getTransactionReceipt(const std::string& txHash, EthTxReceipt& receipt) {
  std::string params = "[\"" + txHash + "\"]";
  std::string resp = jsonRpc("eth_getTransactionReceipt", params);
  if (resp.empty() || jsonHasError(resp)) return false;

  std::string result = jsonGetResult(resp);
  if (result.empty()) return false;

  receipt.txHash          = jsonGetString(result, "transactionHash");
  receipt.contractAddress = jsonGetString(result, "contractAddress");
  receipt.gasUsed         = hexToUint64(jsonGetString(result, "gasUsed"));
  receipt.blockNumber     = hexToUint64(jsonGetString(result, "blockNumber"));
  if (receipt.gasUsed == UINT64_MAX || receipt.blockNumber == UINT64_MAX)
    return false;

  std::string status = jsonGetString(result, "status");
  receipt.success = (status == "0x1" || status == "0x01");

  return true;
}

bool EthRpcClient::getNonce(const std::string& address, uint64_t& nonce) {
  return getTransactionCount(address, "pending", nonce);
}

std::string EthRpcClient::encodeSlot(const SentSlot& slot) {
  std::ostringstream text;
  text << slot.nonce << ' ' << slot.maxFee << ' ' << slot.priorityFee << ' ' << slot.acknowledged;
  for (const std::string& hash : slot.hashes) text << ' ' << hash;
  return text.str();
}

bool EthRpcClient::decodeSlot(const std::string& text, SentSlot& slot) {
  std::istringstream in(text);
  if (!(in >> slot.nonce >> slot.maxFee >> slot.priorityFee >> slot.acknowledged)) return false;
  slot.hashes.clear();
  for (std::string hash; in >> hash;) slot.hashes.push_back(hash);
  return !slot.hashes.empty();
}

EthRpcClient::TxLookup EthRpcClient::lookUpTransaction(const std::string& txHash) {
  const std::string resp = jsonRpc("eth_getTransactionByHash", "[\"" + txHash + "\"]");
  if (resp.empty() || jsonHasError(resp) || resp.find("\"result\"") == std::string::npos) return TxLookup::UNKNOWN;
  return jsonGetResult(resp).empty() ? TxLookup::NOT_FOUND : TxLookup::FOUND;
}

bool EthRpcClient::getTransactionCount(const std::string& address, const std::string& tag, uint64_t& nonce) {
  std::string params = "[\"" + address + "\",\"" + tag + "\"]";
  std::string resp = jsonRpc("eth_getTransactionCount", params);
  if (resp.empty() || jsonHasError(resp)) return false;
  std::string result = jsonGetResult(resp);
  if (result.empty()) return false;
  nonce = hexToUint64(result);
  return nonce != UINT64_MAX;
}

// ─── EIP-155 signing internals ──────────────────────────────────────────────

std::vector<uint8_t> EthRpcClient::buildLegacySignedTx(uint64_t nonce,
                                                        uint64_t gasPriceWei,
                                                        uint64_t gasLimit,
                                                        const std::vector<uint8_t>& to,
                                                        const AtomicAmount& valueWei,
                                                        const std::vector<uint8_t>& data) {
  if (!m_hasSigner) {
    throw std::runtime_error("EthRpcClient::buildLegacySignedTx: no signer configured");
  }

  using namespace CryptoNote::SwapDaemon::Crypto;
  const auto valueBytes = atomicAmountToBigEndian(valueWei);

  // Step 1: RLP-encode the pre-sign payload: [nonce, gasPrice, gasLimit, to, value, data, chainId, 0, 0]
  RlpEncoder preSig;
  preSig.beginList();
  preSig.writeUint(nonce);
  preSig.writeUint(gasPriceWei);
  preSig.writeUint(gasLimit);
  preSig.writeBytes(to);            // empty = contract deploy
  preSig.writeUint256(valueBytes.data());
  preSig.writeBytes(data);
  preSig.writeUint(m_chainId);      // EIP-155: chain ID
  preSig.writeBytes({});            // r = 0
  preSig.writeBytes({});            // s = 0
  preSig.endList();
  auto preSigBytes = preSig.finalize();

  // Step 2: keccak256 of the pre-sign encoding
  std::array<uint8_t, 32> msgHash;
  keccak(preSigBytes.data(), static_cast<int>(preSigBytes.size()), msgHash.data(), 32);

  // Step 3: sign with secp256k1
  Secp256k1Signer signer;
  auto sig = signer.signRecoverable(msgHash, m_privKey);

  // Step 4: EIP-155 v = chainId * 2 + 35 + recid
  uint64_t v = m_chainId * 2 + 35 + sig.recid;

  // Step 5: RLP-encode the signed transaction: [nonce, gasPrice, gasLimit, to, value, data, v, r, s]
  RlpEncoder signedEnc;
  signedEnc.beginList();
  signedEnc.writeUint(nonce);
  signedEnc.writeUint(gasPriceWei);
  signedEnc.writeUint(gasLimit);
  signedEnc.writeBytes(to);
  signedEnc.writeUint256(valueBytes.data());
  signedEnc.writeBytes(data);
  signedEnc.writeUint(v);
  signedEnc.writeUint256(sig.r.data());
  signedEnc.writeUint256(sig.s.data());
  signedEnc.endList();
  return signedEnc.finalize();
}

// ─── EIP-1559 signing ─────────────────────────────────────────────────────

std::vector<uint8_t> EthRpcClient::buildEip1559SignedTx(uint64_t nonce,
                                                         uint64_t maxPriorityFeePerGas,
                                                         uint64_t maxFeePerGas,
                                                         uint64_t gasLimit,
                                                         const std::vector<uint8_t>& to,
                                                         const AtomicAmount& valueWei,
                                                         const std::vector<uint8_t>& data) {
  if (!m_hasSigner) {
    throw std::runtime_error("EthRpcClient::buildEip1559SignedTx: no signer configured");
  }

  using namespace CryptoNote::SwapDaemon::Crypto;
  const auto valueBytes = atomicAmountToBigEndian(valueWei);

  // Pre-sign payload: 0x02 || rlp([chainId, nonce, maxPriorityFeePerGas, maxFeePerGas,
  //                                 gasLimit, to, value, data, accessList])
  RlpEncoder preSig;
  preSig.beginList();
  preSig.writeUint(m_chainId);
  preSig.writeUint(nonce);
  preSig.writeUint(maxPriorityFeePerGas);
  preSig.writeUint(maxFeePerGas);
  preSig.writeUint(gasLimit);
  preSig.writeBytes(to);
  preSig.writeUint256(valueBytes.data());
  preSig.writeBytes(data);
  preSig.writeEmptyList();          // empty access list MUST be RLP list 0xc0, not empty string 0x80
  preSig.endList();
  auto preSigBytes = preSig.finalize();

  // Prepend 0x02 type prefix
  std::vector<uint8_t> sigInput = {0x02};
  sigInput.insert(sigInput.end(), preSigBytes.begin(), preSigBytes.end());

  // keccak256 of the signing payload
  std::array<uint8_t, 32> msgHash;
  keccak(sigInput.data(), static_cast<int>(sigInput.size()), msgHash.data(), 32);

  // sign with secp256k1
  Secp256k1Signer signer;
  auto sig = signer.signRecoverable(msgHash, m_privKey);

  // yParity for EIP-1559 is the recid (0 or 1).
  // Signed payload: 0x02 || rlp([chainId, nonce, maxPriorityFeePerGas, maxFeePerGas,
  //                              gasLimit, to, value, data, accessList, yParity, r, s])
  RlpEncoder signedEnc;
  signedEnc.beginList();
  signedEnc.writeUint(m_chainId);
  signedEnc.writeUint(nonce);
  signedEnc.writeUint(maxPriorityFeePerGas);
  signedEnc.writeUint(maxFeePerGas);
  signedEnc.writeUint(gasLimit);
  signedEnc.writeBytes(to);
  signedEnc.writeUint256(valueBytes.data());
  signedEnc.writeBytes(data);
  signedEnc.writeEmptyList();       // accessList (must match pre-image)
  signedEnc.writeUint(sig.recid);   // yParity
  signedEnc.writeUint256(sig.r.data());
  signedEnc.writeUint256(sig.s.data());
  signedEnc.endList();
  auto signedRlp = signedEnc.finalize();

  // Prepend 0x02 type prefix
  std::vector<uint8_t> result = {0x02};
  result.insert(result.end(), signedRlp.begin(), signedRlp.end());
  return result;
}

// ─── Dynamic fee estimation (EIP-1559) ────────────────────────────────────

bool EthRpcClient::estimateFees(uint64_t& maxPriorityFeePerGas, uint64_t& maxFeePerGas) {
  // Query suggested tip from RPC
  std::string tipResp = jsonRpc("eth_maxPriorityFeePerGas", "[]");
  if (tipResp.empty() || jsonHasError(tipResp)) return false;
  std::string tipStr = jsonGetResult(tipResp);
  if (tipStr.empty()) return false;
  uint64_t suggestedTip = hexToUint64(tipStr);
  if (suggestedTip == UINT64_MAX) return false;

  // Query latest block to get base fee
  std::string blockResp = jsonRpc("eth_getBlockByNumber",
                                   "[\"latest\",false]");
  if (blockResp.empty() || jsonHasError(blockResp)) {
    return false;
  }
  std::string blockResult = jsonGetResult(blockResp);
  if (blockResult.empty()) return false;

  std::string baseFeeStr = jsonGetString(blockResult, "baseFeePerGas");
  if (baseFeeStr.empty()) return false;
  uint64_t baseFee = hexToUint64(baseFeeStr);
  if (baseFee == UINT64_MAX) return false;

  return calculateCappedEip1559Fees(suggestedTip, baseFee,
                                     maxPriorityFeePerGas, maxFeePerGas);
}

bool EthRpcClient::calculateCappedEip1559Fees(uint64_t suggestedTipWei,
                                               uint64_t baseFeeWei,
                                               uint64_t& maxPriorityFeePerGas,
                                               uint64_t& maxFeePerGas) {
  // maxFeePerGas = 2 * baseFee + maxPriorityFeePerGas. A quote above the
  // operator ceiling fails closed rather than exposing the signer to an
  // unexpectedly expensive RPC suggestion.
  constexpr uint64_t minTipWei = 1000000000ULL; // 1 gwei
  const uint64_t priority = (suggestedTipWei > minTipWei)
      ? suggestedTipWei : minTipWei;
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  if (priority > MAX_FEE_PER_GAS_WEI ||
      baseFeeWei > (max - priority) / 2) return false;
  const uint64_t candidate = baseFeeWei * 2 + priority;
  if (candidate > MAX_FEE_PER_GAS_WEI) return false;
  maxPriorityFeePerGas = priority;
  maxFeePerGas = candidate;
  return true;
}

bool EthRpcClient::queryGasPrice(uint64_t& gasPriceWei) {
  std::string resp = jsonRpc("eth_gasPrice", "[]");
  if (resp.empty() || jsonHasError(resp)) return false;
  std::string priceStr = jsonGetResult(resp);
  if (priceStr.empty()) return false;
  uint64_t rawPrice = hexToUint64(priceStr);
  if (rawPrice == 0 || rawPrice == UINT64_MAX) return false;
  if (rawPrice > MAX_FEE_PER_GAS_WEI) {
    rawPrice = MAX_FEE_PER_GAS_WEI;
  }
  gasPriceWei = rawPrice;
  return true;
}

bool EthRpcClient::estimateGas(const std::string& to, const std::string& data,
                                const AtomicAmount& valueWei, uint64_t& gasEstimate) {
  // Simulate as the configured signer: some RPC nodes apply sender-specific
  // balance, nonce, or authorization rules during eth_estimateGas. Contract
  // creation omits `to` per JSON-RPC.
  const std::string params = buildEstimateGasParams(
      m_signerAddress, to, data, valueWei);
  std::string resp = jsonRpc("eth_estimateGas", params);
  if (resp.empty() || jsonHasError(resp)) return false;
  std::string result = jsonGetResult(resp);
  if (result.empty()) return false;
  gasEstimate = hexToUint64(result);
  if (gasEstimate == 0 || gasEstimate == UINT64_MAX ||
      gasEstimate > std::numeric_limits<uint64_t>::max() - gasEstimate / 5)
    return false;
  // Add 20% buffer
  gasEstimate = gasEstimate + gasEstimate / 5;
  return true;
}

std::string EthRpcClient::buildEstimateGasParams(const std::string& from,
                                                 const std::string& to,
                                                 const std::string& data,
                                                 const AtomicAmount& valueWei) {
  // Contract creation omits `to` per JSON-RPC. Include a sender when the
  // client has one configured; public read-only estimateGas callers may not.
  std::string txObject = "{";
  if (!from.empty()) txObject += "\"from\":\"" + from + "\",";
  if (!to.empty()) txObject += "\"to\":\"" + to + "\",";
  txObject += "\"data\":\"" + data + "\",\"value\":\"" +
      atomicAmountToHex(valueWei) + "\"}";
  return "[" + txObject + ",\"latest\"]";
}

bool EthRpcClient::transactionFundingSufficient(const AtomicAmount& balanceWei,
                                                  const AtomicAmount& valueWei,
                                                  uint64_t gasLimit,
                                                  uint64_t feePerGasWei,
                                                  uint64_t estimatedGas) {
  if (estimatedGas == 0 || estimatedGas > gasLimit) return false;
  // Both fee inputs are bounded uint64 quantities. Their exact product fits
  // uint128, but adding an arbitrary uint256 lock value still needs a guard.
  const AtomicAmount feeWei = AtomicAmount(gasLimit) * feePerGasWei;
  const AtomicAmount maxAmount = (std::numeric_limits<AtomicAmount>::max)();
  if (valueWei > maxAmount - feeWei) return false;
  return balanceWei >= valueWei + feeWei;
}

static constexpr size_t MAX_SLOT_HASHES = 4;

bool EthRpcClient::signAndSend(const std::vector<uint8_t>& to,
                                const std::vector<uint8_t>& data,
                                const AtomicAmount& valueWei,
                                uint64_t gasCeiling,
                                std::string& txHash,
                                std::string* slot,
                                const SlotSaver& save) {
  if (!m_hasSigner) {
    throw std::runtime_error("EthRpcClient::signAndSend: no signer configured — "
                             "construct with EthRpcClient(host, port, privKeyHex, address, chainId)");
  }

  // Collect bounded fee rates before signing. `valueWei` remains uint256; gas
  // limit and wei-per-gas stay uint64 throughout fee estimation and encoding.
  uint64_t maxPriorityFeePerGas = 0;
  uint64_t maxFeePerGas = 0;
  uint64_t gasPriceWei = m_gasPriceFallback;
  if (m_txType == EthTxType::Eip1559) {
    if (!estimateFees(maxPriorityFeePerGas, maxFeePerGas)) return false;
    gasPriceWei = maxFeePerGas;
  } else {
    queryGasPrice(gasPriceWei); // use dynamic if available, fallback otherwise
  }

  // The buffered estimate is the transaction's gas limit; `gasCeiling` bounds
  // what a misreporting RPC can make the signer commit to.
  uint64_t gasLimit = 0;
  const std::string toHexValue = to.empty() ? std::string() : bytesToHex(to);
  if (!estimateGas(toHexValue, bytesToHex(data), valueWei, gasLimit) ||
      gasLimit > gasCeiling) return false;

  SentSlot sent;
  bool replacing = false;
  if (slot && decodeSlot(*slot, sent)) {
    uint64_t mined = 0;
    if (!getTransactionCount(m_signerAddress, "latest", mined)) return false;
    if (sent.nonce >= mined) {
      for (auto hash = sent.hashes.rbegin(); !replacing && hash != sent.hashes.rend(); ++hash) {
        const TxLookup found = lookUpTransaction(*hash);
        if (found == TxLookup::UNKNOWN) return false;
        if (found != TxLookup::FOUND) continue;
        if (!sent.acknowledged) {
          sent.acknowledged = true;
          txHash = *hash;
          *slot = encodeSlot(sent);
          return true;
        }
        replacing = true;
      }
    }
  }
  if (replacing) {
    const auto raised = [](uint64_t previous) { return previous + previous / 8 + 1; };
    if (raised(sent.maxFee) > MAX_FEE_PER_GAS_WEI) return false;
    gasPriceWei = std::max(gasPriceWei, raised(sent.maxFee));
    maxFeePerGas = gasPriceWei;
    maxPriorityFeePerGas = std::min(std::max(maxPriorityFeePerGas, raised(sent.priorityFee)), maxFeePerGas);
  } else {
    sent = SentSlot();
  }

  // Balance includes both the native lock value and the maximum transaction
  // fee. No transaction signature or broadcast is produced on an RPC failure,
  // insufficient balance, or uint256 addition overflow.
  AtomicAmount balanceWei = 0;
  if (!getBalance(m_signerAddress, balanceWei) ||
      !transactionFundingSufficient(balanceWei, valueWei, gasLimit,
                                    gasPriceWei, gasLimit)) return false;

  // Fetch nonce only after funding preflight, then sign and broadcast.
  uint64_t nonce = sent.nonce;
  if (!replacing && !getNonce(m_signerAddress, nonce)) return false;

  std::vector<uint8_t> rawTx;

  if (m_txType == EthTxType::Eip1559) {
    rawTx = buildEip1559SignedTx(nonce, maxPriorityFeePerGas, maxFeePerGas,
                                  gasLimit, to, valueWei, data);
  } else {
    rawTx = buildLegacySignedTx(nonce, gasPriceWei, gasLimit, to, valueWei, data);
  }

  std::string rawHex = bytesToHex(rawTx);
  if (slot) {
    std::array<uint8_t, 32> digest;
    keccak(rawTx.data(), static_cast<int>(rawTx.size()), digest.data(), static_cast<int>(digest.size()));
    sent.nonce = nonce;
    sent.maxFee = gasPriceWei;
    sent.priorityFee = maxPriorityFeePerGas;
    sent.acknowledged = false;
    sent.hashes.push_back(bytesToHex(digest.data(), digest.size()));
    if (sent.hashes.size() > MAX_SLOT_HASHES) sent.hashes.erase(sent.hashes.begin());
    *slot = encodeSlot(sent);
    if (save && !save(*slot)) return false;
  }
  if (!sendRawTransaction(rawHex, txHash)) return false;
  if (slot) {
    sent.acknowledged = true;
    *slot = encodeSlot(sent);
  }
  return true;
}

bool EthRpcClient::deployContract(const std::string& /*fromAddress*/,
                                  const std::string& bytecode,
                                  uint64_t gasLimit,
                                  std::string& txHash) {
  auto bytecodeBytes = hexToBytes(bytecode);
  return signAndSend(/*to=*/{}, bytecodeBytes, /*valueWei=*/0, gasLimit, txHash);
}

bool EthRpcClient::sendTransaction(const std::string& /*from*/, const std::string& to,
                                   const std::string& data, const AtomicAmount& value,
                                   uint64_t gasLimit, std::string& txHash) {
  auto toBytes   = hexToBytes(to);
  auto dataBytes = hexToBytes(data);
  return signAndSend(toBytes, dataBytes, value, gasLimit, txHash);
}

bool EthRpcClient::callContract(const std::string& to, const std::string& data,
                                std::string& result,
                                const std::string& block_tag) {
  std::ostringstream params;
  params << "[{\"to\":\"" << to
         << "\",\"data\":\"" << data
         << "\"},\"" << block_tag << "\"]";

  std::string resp = jsonRpc("eth_call", params.str());
  if (resp.empty() || jsonHasError(resp)) return false;

  result = jsonGetResult(resp);
  return !result.empty();
}

// ─── HTLC operations (HashedTimelock.sol registry) ──────────────────────────

static std::string normalizeAddr20(const std::string& addr) {
  std::string a = addr;
  if (a.size() >= 2 && a[0] == '0' && (a[1] == 'x' || a[1] == 'X')) a = a.substr(2);
  // lowercase for consistency
  for (char& c : a) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
  return a;
}

std::string EthRpcClient::computeContractId(const std::string& sender,
                                            const std::string& recipient,
                                            const AtomicAmount& valueWei,
                                            const std::string& hashLockHex,
                                            uint64_t timeoutBlock) {
  // abi.encodePacked(address, address, uint256, bytes32, uint256)
  // addresses are 20 bytes (not left-padded), uint256/bytes32 are 32 bytes.
  auto sendBytes = hexToBytes(sender);
  auto recvBytes = hexToBytes(recipient);
  auto hashBytes = hexToBytes(hashLockHex);
  if (sendBytes.size() != 20 || recvBytes.size() != 20 || hashBytes.size() != 32)
    return {};

  std::vector<uint8_t> packed;
  packed.reserve(20 + 20 + 32 + 32 + 32);
  packed.insert(packed.end(), sendBytes.begin(), sendBytes.end());
  packed.insert(packed.end(), recvBytes.begin(), recvBytes.end());

  // valueWei as big-endian uint256 (32 bytes)
  const auto valueBytes = atomicAmountToBigEndian(valueWei);
  packed.insert(packed.end(), valueBytes.begin(), valueBytes.end());

  packed.insert(packed.end(), hashBytes.begin(), hashBytes.end());

  // timeout as big-endian uint256 (32 bytes)
  {
    std::vector<uint8_t> toBuf(32, 0);
    for (int i = 0; i < 8; ++i)
      toBuf[31 - i] = static_cast<uint8_t>((timeoutBlock >> (i * 8)) & 0xFF);
    packed.insert(packed.end(), toBuf.begin(), toBuf.end());
  }

  uint8_t digest[32];
  keccak(packed.data(), static_cast<int>(packed.size()), digest, 32);
  return bytesToHex(digest, 32, /*prefix=*/false);
}

bool EthRpcClient::lockHtlc(const std::string& fromAddress,
                            const std::string& recipientAddress,
                            const std::string& hashLockHex,
                            uint64_t timeoutBlock,
                            const AtomicAmount& valueWei,
                            std::string& contractIdHex) {
  if (m_htlcRegistry.empty()) {
    throw std::runtime_error("EthRpcClient::lockHtlc: HTLC registry address not set — "
                             "call setHtlcRegistry() with the deployed HashedTimelock address");
  }
  auto hashBytes = hexToBytes(hashLockHex);
  if (hashBytes.size() != 32) return false;

  Crypto::Hash hashLock;
  std::memcpy(&hashLock, hashBytes.data(), 32);
  std::string calldata = EthAbi::encodeLock(recipientAddress, hashLock, timeoutBlock);
  auto toBytes   = hexToBytes(m_htlcRegistry);
  auto dataBytes = hexToBytes(calldata.substr(2));

  std::string txHash;
  if (!signAndSend(toBytes, dataBytes, valueWei, LOCK_GAS_CEILING, txHash))
    return false;

  // Wait for success receipt (lock does not create a new contract address)
  EthTxReceipt receipt;
  for (int i = 0; i < 60; ++i) {
    if (getTransactionReceipt(txHash, receipt) && receipt.success) break;
#ifdef _WIN32
    Sleep(1000);
#else
    usleep(1000000);
#endif
  }
  if (!receipt.success) return false;

  contractIdHex = computeContractId(fromAddress, recipientAddress, valueWei,
                                    hashLockHex, timeoutBlock);
  return !contractIdHex.empty();
}

bool EthRpcClient::deployHtlc(const std::string& fromAddress,
                               const std::string& recipientAddress,
                               const std::string& hashLockHex,
                               uint64_t timeoutBlock,
                               const AtomicAmount& valueWei,
                               std::string& contractAddressOrId) {
  // Prefer registry lock() path (matches HashedTimelock.sol).
  if (!m_htlcRegistry.empty()) {
    return lockHtlc(fromAddress, recipientAddress, hashLockHex,
                    timeoutBlock, valueWei, contractAddressOrId);
  }
  throw std::runtime_error(
      "EthRpcClient::deployHtlc: set HTLC registry via setHtlcRegistry() "
      "(HashedTimelock is a single registry, not a per-swap constructor deploy)");
}

bool EthRpcClient::verifyLock(const std::string& contractIdHex,
                               const AtomicAmount& expectedWei,
                               const std::string& expectedRecipient,
                               const std::string& expectedHashLockHex,
                               uint64_t minTimeoutBlock) {
  if (m_htlcRegistry.empty()) return false;

  std::string calldata = EthAbi::encodeGetContract(contractIdHex);
  std::string result;
  if (!callContract(m_htlcRegistry, calldata, result)) return false;

  EthAbi::ContractInfo info;
  if (!EthAbi::decodeGetContract(result, info)) return false;
  if (info.amount < expectedWei) return false;
  if (info.claimed || info.refunded) return false;
  // AUDIT 6.1: reject a lock whose on-chain timeout is too soon — otherwise the
  // counterparty can refund before we can safely claim after revealing t.
  if (minTimeoutBlock != 0 && info.timeoutBlock < minTimeoutBlock) return false;

  if (!expectedRecipient.empty()) {
    std::string er = normalizeAddr20(expectedRecipient);
    std::string ir = normalizeAddr20(info.recipient);
    if (er != ir) return false;
  }
  if (!expectedHashLockHex.empty()) {
    std::string eh = expectedHashLockHex;
    if (eh.size() >= 2 && eh[0] == '0' && (eh[1] == 'x' || eh[1] == 'X')) eh = eh.substr(2);
    std::string ih = bytesToHex(reinterpret_cast<const uint8_t*>(&info.hashLock), 32, false);
    if (eh != ih) return false;
  }
  return true;
}

std::string EthRpcClient::getClaimedPreimage(const std::string& contractIdHex,
                                            const std::string& block_tag) {
  if (m_htlcRegistry.empty() || contractIdHex.empty()) return {};
  std::string calldata = EthAbi::encodeGetContract(contractIdHex);
  std::string result;
  if (!callContract(m_htlcRegistry, calldata, result, block_tag)) return {};
  EthAbi::ContractInfo info;
  if (!EthAbi::decodeGetContract(result, info)) return {};
  if (!info.claimed) return {};
  // Zero preimage means not set
  bool nonzero = false;
  for (int i = 0; i < 32; ++i) if (info.preimage.data[i]) { nonzero = true; break; }
  if (!nonzero) return {};
  return bytesToHex(reinterpret_cast<const uint8_t*>(&info.preimage), 32, /*prefix=*/false);
}

bool EthRpcClient::getLockRefunded(const std::string& contractIdHex, bool pointLock, const std::string& block_tag,
                                   bool& refunded) {
  AtomicAmount amount;
  return readLock(contractIdHex, pointLock, block_tag, amount, refunded) && amount != 0;
}

bool EthRpcClient::readLock(const std::string& contractIdHex, bool pointLock, const std::string& block_tag,
                            AtomicAmount& amount, bool& refunded) {
  const std::string& registry = pointLock ? m_ptlcRegistry : m_htlcRegistry;
  std::string result;
  if (registry.empty() || contractIdHex.empty() ||
      !callContract(registry, EthAbi::encodeGetContract(contractIdHex), result, block_tag))
    return false;
  if (pointLock) {
    EthAbi::PointContractInfo info;
    if (!EthAbi::decodeGetContractPoint(result, info)) return false;
    amount = info.amount;
    refunded = info.refunded && !info.claimed;
  } else {
    EthAbi::ContractInfo info;
    if (!EthAbi::decodeGetContract(result, info)) return false;
    amount = info.amount;
    refunded = info.refunded && !info.claimed;
  }
  return true;
}

bool EthRpcClient::sendClaim(const std::string& registry, const std::string& contractIdHex,
                             const std::string& secretHex32, std::string& claimTxHash) {
  if (registry.empty()) return false;
  const std::vector<uint8_t> secretBytes = hexToBytes(secretHex32);
  if (secretBytes.size() != 32) return false;
  Crypto::Hash secret;
  std::copy(secretBytes.begin(), secretBytes.end(), reinterpret_cast<uint8_t*>(&secret));
  const std::string calldata = EthAbi::encodeClaim(contractIdHex, secret);
  return signAndSend(hexToBytes(registry), hexToBytes(calldata.substr(2)), /*valueWei=*/0, CLAIM_GAS_CEILING,
                     claimTxHash);
}

bool EthRpcClient::claimHtlc(const std::string& /*fromAddress*/, const std::string& contractIdHex,
                             const std::string& preimageHex, std::string& claimTxHash) {
  return sendClaim(m_htlcRegistry, contractIdHex, preimageHex, claimTxHash);
}

// PointTimelock.claim(bytes32,bytes32) takes the canonical big-endian scalar t.
bool EthRpcClient::claimPoint(const std::string& /*fromAddress*/, const std::string& contractIdHex,
                              const std::string& secretHex32, std::string& claimTxHash) {
  return sendClaim(m_ptlcRegistry, contractIdHex, secretHex32, claimTxHash);
}

bool EthRpcClient::refundHtlc(const std::string& /*fromAddress*/,
                                const std::string& contractIdHex,
                                std::string& refundTxHash,
                              std::string* slot,
                              const SlotSaver& save) {
  if (m_htlcRegistry.empty()) return false;
  std::string calldata = EthAbi::encodeRefund(contractIdHex);
  auto toBytes   = hexToBytes(m_htlcRegistry);
  auto dataBytes = hexToBytes(calldata.substr(2));
  return signAndSend(toBytes, dataBytes, /*valueWei=*/0, REFUND_GAS_CEILING, refundTxHash, slot, save);
}

bool EthRpcClient::refundPoint(const std::string& fromAddress,
                                 const std::string& contractIdHex,
                                 std::string& refundTxHash,
                              std::string* slot,
                              const SlotSaver& save) {
  // Same selector as the HTLC path: refund(bytes32) — verified identical in
  // PointTimelock.sol and HashedTimelock.sol. Only the target registry differs.
  if (m_ptlcRegistry.empty()) return false;
  std::string calldata = EthAbi::encodeRefund(contractIdHex);
  auto toBytes   = hexToBytes(m_ptlcRegistry);
  auto dataBytes = hexToBytes(calldata.substr(2));
  return signAndSend(toBytes, dataBytes, /*valueWei=*/0, REFUND_GAS_CEILING, refundTxHash, slot, save);
}

bool EthRpcClient::sendRawTransaction(const std::string& signedTxHex, std::string& txHash) {
  std::string params = "[\"" + signedTxHex + "\"]";
  std::string resp = jsonRpc("eth_sendRawTransaction", params);
  if (resp.empty() || jsonHasError(resp)) return false;

  txHash = jsonGetResult(resp);
  return !txHash.empty();
}

std::string EthRpcClient::computePointContractId(const std::string& sender,
                                                 const std::string& recipient,
                                                 const AtomicAmount& valueWei,
                                                 const std::string& pointAddress,
                                                 uint64_t timeoutBlock) {
  auto sendBytes  = hexToBytes(sender);
  auto recvBytes  = hexToBytes(recipient);
  auto pointBytes = hexToBytes(pointAddress);
  if (sendBytes.size() != 20 || recvBytes.size() != 20 || pointBytes.size() != 20)
    return {};

  std::vector<uint8_t> packed;
  packed.reserve(20 + 20 + 32 + 20 + 32);
  packed.insert(packed.end(), sendBytes.begin(), sendBytes.end());
  packed.insert(packed.end(), recvBytes.begin(), recvBytes.end());

  const auto valueBytes = atomicAmountToBigEndian(valueWei);
  packed.insert(packed.end(), valueBytes.begin(), valueBytes.end());

  packed.insert(packed.end(), pointBytes.begin(), pointBytes.end());

  {
    std::vector<uint8_t> toBuf(32, 0);
    for (int i = 0; i < 8; ++i)
      toBuf[31 - i] = static_cast<uint8_t>((timeoutBlock >> (i * 8)) & 0xFF);
    packed.insert(packed.end(), toBuf.begin(), toBuf.end());
  }

  uint8_t digest[32];
  keccak(packed.data(), static_cast<int>(packed.size()), digest, 32);
  return bytesToHex(digest, 32, /*prefix=*/false);
}

bool EthRpcClient::lockPoint(const std::string& fromAddress,
                             const std::string& recipientAddress,
                             const std::string& pointAddress,
                             uint64_t timeoutBlock,
                             const AtomicAmount& valueWei,
                             std::string& contractIdHex) {
  // m_ptlcRegistry is the dedicated pre-deployed PointTimelock registry
  // address (kept separate from the HashedTimelock registry so a chain can
  // run BRIDGE and pure-PTLC locks against different deployments).
  if (m_ptlcRegistry.empty()) {
    throw std::runtime_error("EthRpcClient::lockPoint: PointTimelock registry address not set "
                             "(configure setPtlcRegistry() with the deployed PointTimelock address)");
  }

  std::string calldata = EthAbi::encodeLockPoint(recipientAddress, pointAddress, timeoutBlock);
  auto toBytes   = hexToBytes(m_ptlcRegistry);
  auto dataBytes = hexToBytes(calldata.substr(2));

  std::string txHash;
  if (!signAndSend(toBytes, dataBytes, valueWei, LOCK_GAS_CEILING, txHash))
    return false;

  EthTxReceipt receipt;
  for (int i = 0; i < 60; ++i) {
    if (getTransactionReceipt(txHash, receipt) && receipt.success) break;
#ifdef _WIN32
    Sleep(1000);
#else
    usleep(1000000);
#endif
  }
  if (!receipt.success) return false;

  contractIdHex = computePointContractId(fromAddress, recipientAddress, valueWei,
                                        pointAddress, timeoutBlock);
  return !contractIdHex.empty();
}

bool EthRpcClient::verifyPointLock(const std::string& contractIdHex,
                                   const AtomicAmount& expectedWei,
                                   const std::string& expectedRecipient,
                                   const std::string& expectedPointAddress,
                                   uint64_t minTimeoutBlock) {
  if (m_ptlcRegistry.empty()) return false;

  std::string calldata = EthAbi::encodeGetContract(contractIdHex);
  std::string result;
  if (!callContract(m_ptlcRegistry, calldata, result)) return false;

  EthAbi::PointContractInfo info;
  if (!EthAbi::decodeGetContractPoint(result, info)) return false;
  if (info.amount < expectedWei) return false;
  if (info.claimed || info.refunded) return false;
  // AUDIT 6.1: reject a lock whose on-chain timeout is too soon.
  if (minTimeoutBlock != 0 && info.timeoutBlock < minTimeoutBlock) return false;

  if (!expectedRecipient.empty()) {
    std::string er = normalizeAddr20(expectedRecipient);
    std::string ir = normalizeAddr20(info.recipient);
    if (er != ir) return false;
  }
  if (!expectedPointAddress.empty()) {
    std::string ep = normalizeAddr20(expectedPointAddress);
    std::string ip = normalizeAddr20(info.pointAddress);
    if (ep != ip) return false;
  }
  return true;
}

std::string EthRpcClient::getClaimedPointSecret(const std::string& contractIdHex,
                                                const std::string& block_tag) {
  if (m_ptlcRegistry.empty() || contractIdHex.empty()) return {};
  std::string calldata = EthAbi::encodeGetContract(contractIdHex);
  std::string result;
  if (!callContract(m_ptlcRegistry, calldata, result, block_tag)) return {};
  EthAbi::PointContractInfo info;
  if (!EthAbi::decodeGetContractPoint(result, info)) return {};
  if (!info.claimed) return {};
  bool nonzero = false;
  for (int i = 0; i < 32; ++i) if (info.secret.data[i]) { nonzero = true; break; }
  if (!nonzero) return {};
  // Canonical big-endian scalar t as revealed on-chain (see ContractAbi endian rule).
  return bytesToHex(reinterpret_cast<const uint8_t*>(&info.secret), 32, /*prefix=*/false);
}

} // namespace XfgSwap
