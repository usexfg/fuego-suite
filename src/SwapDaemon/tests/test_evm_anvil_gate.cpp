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

// Live gate for one EVM chain: the real EthChainClient and the pinned
// PointTimelock. See docs/dexfg/OPENING_AN_EVM_PAIR.md.
//
//   test_evm_anvil_gate <rpc url> <registry address>
//
// EVM_GATE_ALICE_KEY and EVM_GATE_BOB_KEY hold two funded keys. Against anvil
// they may be left unset and its published development accounts are used.

#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "SwapDaemon/Crypto/Secp256k1Signer.h"
#include "SwapDaemon/Ethereum/ContractAbi.h"
#include "SwapDaemon/Ethereum/EthChainClient.h"
#include "SwapDaemon/Ethereum/EthRpcClient.h"
#include "SwapDaemon/SwapTimelock.h"
#include "crypto/crypto.h"
#include "crypto/cross_dleq.h"
#include "crypto/hash.h"
#include "crypto/secp_adaptor.h"
#include <HTTP/httplib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static bool check(bool condition, const std::string& label) {
  ++g_checks;
  std::printf("%s  %s\n", condition ? "PASS" : "FAIL", label.c_str());
  std::fflush(stdout);
  if (!condition) ++g_failures;
  return condition;
}

static const char* const ANVIL_ALICE_KEY = "ac0974bec39a17e36ba4a6b4d238ff944bacb478cbed5efcae784d7bf4f2ff80";
static const char* const ANVIL_BOB_KEY = "59c6995e998f97a5a0044966f0945389dc9e86dae88c7a8412f4603b6b78690d";
static const char* const DEPLOYER = "0x4e59b44847b379578588920ca78fbf26c0b4956c";
static const char* const LOCK_WEI = "100000000000000";  // 0.0001 ether
static const uint64_t DEPLOY_GAS_CEILING = 15000000;
static const uint64_t SHORT_LOCK_SECONDS = 300;
static const uint64_t LONG_LOCK_SECONDS = 4 * 3600;

static std::string addressOf(const std::string& keyHex) {
  std::array<uint8_t, 32> key{};
  std::vector<uint8_t> raw;
  if (!Common::fromHex(keyHex, raw) || raw.size() != key.size()) return "";
  std::copy(raw.begin(), raw.end(), key.begin());
  CryptoNote::SwapDaemon::Crypto::Secp256k1Signer signer;
  const std::vector<uint8_t> pub = signer.derivePublicKey(key);
  Crypto::Hash digest;
  Crypto::cn_fast_hash(pub.data() + 1, 64, digest);
  return "0x" + Common::toHex(reinterpret_cast<const uint8_t*>(&digest) + 12, 20);
}

// Only anvil's own methods, over plain http; a live network is never asked.
class Node {
public:
  explicit Node(const std::string& url) {
    if (url.compare(0, 7, "http://") != 0) return;
    const size_t path = url.find('/', 7);
    m_path = path == std::string::npos ? "/" : url.substr(path);
    m_client = std::make_unique<httplib::Client>(url.substr(0, path));
    m_client->set_read_timeout(900);
  }

  Common::JsonValue call(const std::string& method, const std::string& params) {
    const std::string body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" + method + "\",\"params\":" + params + "}";
    if (!m_client) return Common::JsonValue();
    auto response = m_client->Post(m_path.c_str(), body, "application/json");
    if (!response || response->status != 200) return Common::JsonValue();
    const Common::JsonValue answer = Common::JsonValue::fromString(response->body);
    return answer.contains("result") ? answer("result") : Common::JsonValue();
  }
  bool isAnvil() {
    const Common::JsonValue version = call("web3_clientVersion", "[]");
    return version.isString() && version.getString().compare(0, 5, "anvil") == 0;
  }
  // Blocks share one timestamp, so only the block number moves.
  void mine(uint64_t blocks) { call("anvil_mine", "[\"0x" + hex(blocks) + "\",\"0x0\"]"); }
  void passTime(uint64_t seconds) {
    call("evm_increaseTime", "[\"0x" + hex(seconds) + "\"]");
    call("evm_mine", "[]");
  }
  uint64_t blockNumber() {
    const Common::JsonValue result = call("eth_blockNumber", "[]");
    return result.isString() ? std::stoull(result.getString(), nullptr, 16) : 0;
  }

private:
  static std::string hex(uint64_t value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%llx", static_cast<unsigned long long>(value));
    return buffer;
  }
  std::unique_ptr<httplib::Client> m_client;
  std::string m_path;
};

struct Party {
  std::string address;
  std::unique_ptr<EthRpcClient> rpc;
  std::unique_ptr<EthChainClient> client;
};

struct Gate {
  Node& node;
  bool anvil;
  std::string url;
  std::string registry;
  uint64_t chainId = 0;
  Party alice;
  Party bob;

  std::unique_ptr<EthRpcClient> rpcFor(const std::string& registryAddress, const std::string& keyHex) const {
    auto rpc = std::make_unique<EthRpcClient>(url, 0, keyHex, addressOf(keyHex), chainId);
    rpc->setPtlcRegistry(registryAddress);
    return rpc;
  }
  Party party(const std::string& keyHex) const {
    Party made;
    made.address = addressOf(keyHex);
    made.rpc = rpcFor(registry, keyHex);
    made.client = std::make_unique<EthChainClient>(rpcFor(registry, keyHex), made.address, "ETH");
    return made;
  }

  uint64_t blockTime(const std::string& tag) const {
    EthRpcClient::BlockStamp stamp;
    return alice.rpc->getBlockStamp(tag, stamp) ? stamp.timestamp : 0;
  }
  bool mined(const std::string& txHash) const {
    for (int i = 0; i < 300; ++i) {
      EthTxReceipt receipt{};
      if (alice.rpc->getTransactionReceipt(txHash, receipt) && receipt.blockNumber != 0) return receipt.success;
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    return false;
  }
  // Anvil calls a block final once 64 more are on top of it.
  bool waitUntilFinal(const std::function<bool()>& done) const {
    if (anvil) node.mine(70);
    const auto limit = std::chrono::steady_clock::now() +
                       std::chrono::seconds(EVM_FINALITY_ALLOWANCE_SECONDS);
    while (!done()) {
      if (anvil || std::chrono::steady_clock::now() > limit) return false;
      std::this_thread::sleep_for(std::chrono::seconds(15));
    }
    return true;
  }
  void waitForBlockTime(uint64_t deadline) const {
    if (anvil) {
      const uint64_t now = blockTime("latest");
      node.passTime(deadline > now ? deadline - now + 1 : 1);
      return;
    }
    for (int i = 0; i < 240 && blockTime("latest") < deadline; ++i)
      std::this_thread::sleep_for(std::chrono::seconds(5));
  }
};

struct PointSwap {
  SwapParams alice{};
  SwapParams bob{};
  Crypto::SecretKey secret{};
  std::string pointAddress;
};

static PointSwap newPointSwap(const std::string& bobAddress, uint64_t deadline) {
  PointSwap swap;
  Crypto::cross_dleq_generate_scalar(swap.secret);
  Crypto::SecpPubKey secpPoint;
  Crypto::secp_point_from_ed_secret(swap.secret, secpPoint);
  swap.pointAddress = EthAbi::derivePointAddressFromSecpBytes(secpPoint.data.data(), secpPoint.data.size());
  for (SwapParams* side : {&swap.alice, &swap.bob}) {
    side->pair = SwapPair::ETH;
    side->ctrAmount = AtomicAmount(LOCK_WEI);
    side->ctrAddress = bobAddress;
    side->ctrDeadline = deadline;
    side->requiredConfirmations = 6;
    side->lockType = SwapLockType::PTLC;
    side->secpPubHex = Crypto::secpPubKeyToHex(secpPoint);
  }
  swap.alice.role = SwapRole::ALICE;
  swap.bob.role = SwapRole::BOB;
  swap.bob.adaptorSecret = swap.secret;
  return swap;
}

static std::string bigEndianHex(const Crypto::SecretKey& secret) {
  uint8_t bytes[32];
  std::memcpy(bytes, &secret, sizeof(bytes));
  std::reverse(bytes, bytes + sizeof(bytes));
  return Common::toHex(bytes, sizeof(bytes));
}

static bool deployIfMissing(Gate& gate) {
  const auto present = [&gate] {
    return gate.alice.rpc->registryCode(gate.registry, CANONICAL_PTLC_REGISTRY_CODE_HASH) ==
           EthRpcClient::RegistryCode::PINNED;
  };
  if (present()) return check(true, "PointTimelock is already deployed at " + gate.registry);
  std::ifstream file(FUEGO_EVM_ARTIFACT_DIR "/PointTimelock_sol_PointTimelock.bin");
  std::string bytecode;
  if (!(file >> bytecode)) return check(false, "the PointTimelock bytecode file is readable");
  std::string txHash;
  const bool sent = gate.alice.rpc->sendTransaction(gate.alice.address, DEPLOYER,
                                                    "0x" + std::string(64, '0') + bytecode, 0,
                                                    DEPLOY_GAS_CEILING, txHash);
  return check(sent && gate.mined(txHash) && present(),
               "PointTimelock deploys through the CREATE2 deployer at " + gate.registry);
}

static void testSupport(Gate& gate, const std::string& aliceKey) {
  check(gate.alice.client->pointLockSupport() == IChainClient::PointLockSupport::AVAILABLE,
        "point locks are available with the pinned PointTimelock");
  const std::string ready = gate.alice.client->readinessError();
  check(ready.empty(), "the node is ready for new swaps " + ready);
  EthRpcClient::BlockStamp finalized, latest;
  check(gate.alice.rpc->getBlockStamp("finalized", finalized) && gate.alice.rpc->getBlockStamp("latest", latest) &&
            finalized.number <= latest.number && finalized.timestamp <= latest.timestamp,
        "the finalized tag is answered and does not run ahead of latest");
  EthChainClient wrongCode(gate.rpcFor(DEPLOYER, aliceKey), gate.alice.address, "ETH");
  check(wrongCode.pointLockSupport() == IChainClient::PointLockSupport::UNKNOWN && !wrongCode.readinessError().empty(),
        "a point registry holding other code blocks swaps");
  EthChainClient noCode(gate.rpcFor("0x00000000000000000000000000000000000000aa", aliceKey), gate.alice.address,
                        "ETH");
  check(noCode.pointLockSupport() == IChainClient::PointLockSupport::NONE && !noCode.readinessError().empty(),
        "an address without the PointTimelock cannot swap");
}

static void testLockAndClaim(Gate& gate) {
  PointSwap swap = newPointSwap(gate.bob.address, gate.blockTime("latest") + LONG_LOCK_SECONDS);
  const ChainClientResult locked = gate.alice.client->lock(swap.alice);
  if (!check(locked.success, "lock: Alice locks " + locked.error)) return;
  swap.alice.ctrLockTxId = swap.bob.ctrLockTxId = locked.txId;
  check(gate.bob.client->verifyLock(swap.bob).success, "verify: Bob accepts the lock");
  SwapParams other = swap.bob;
  other.ctrAmount += 1;
  check(!gate.bob.client->verifyLock(other).success, "verify: a larger amount than was locked is refused");
  const bool readsOpen = gate.waitUntilFinal([&] { return gate.bob.client->claimDeadlineError(swap.bob).empty(); });
  // Read after the wait: as an argument beside it, the text could predate it.
  check(readsOpen, "finality: the lock reads as open at finalized " +
                       (readsOpen ? std::string() : gate.bob.client->claimDeadlineError(swap.bob)));
  PointSwap wrong = newPointSwap(gate.bob.address, swap.bob.ctrDeadline);
  SwapParams wrongSecret = swap.bob;
  wrongSecret.adaptorSecret = wrong.secret;
  check(!gate.bob.client->claim(wrongSecret).success, "claim: another scalar is refused");
  const ChainClientResult claimed = gate.bob.client->claim(swap.bob);
  if (!check(claimed.success && gate.mined(claimed.txId), "claim: Bob claims with t " + claimed.error)) return;
  const std::string extracted = gate.alice.client->tryExtractClaimedSecret(swap.alice);
  check(extracted == Common::podToHex(swap.secret), "claim: Alice reads t at latest, without the claim txid");
  check(gate.waitUntilFinal([&] { return gate.alice.client->hasConfirmedClaim(swap.alice); }),
        "finality: the claim reads at finalized");
}

static void testRefundAndLateClaim(Gate& gate) {
  PointSwap swap = newPointSwap(gate.bob.address, gate.blockTime("latest") + SHORT_LOCK_SECONDS);
  std::string contractId;
  if (!check(gate.alice.rpc->lockPoint(gate.alice.address, gate.bob.address, swap.pointAddress,
                                       swap.alice.ctrDeadline, swap.alice.ctrAmount, contractId),
             "refund: Alice locks with a deadline minutes away"))
    return;
  swap.alice.ctrLockTxId = swap.bob.ctrLockTxId = contractId;
  check(!gate.bob.client->verifyLock(swap.bob).success, "refund: Bob refuses a lock without claim runway");
  std::string txHash;
  bool mayBeSent = false;
  check(!gate.alice.rpc->refundPoint(gate.alice.address, contractId, txHash, nullptr, {}, &mayBeSent) && !mayBeSent,
        "refund: the contract reverts a refund before the deadline");
  gate.waitForBlockTime(swap.alice.ctrDeadline);
  check(!gate.bob.client->claim(swap.bob).success, "late claim: the daemon refuses it");
  check(!gate.bob.rpc->claimPoint(gate.bob.address, contractId, bigEndianHex(swap.secret), txHash, nullptr, {}, &mayBeSent) &&
            !mayBeSent,
        "late claim: the contract reverts it");
  const ChainClientResult refunded = gate.alice.client->refund(swap.alice);
  if (!check(refunded.success && gate.mined(refunded.txId), "refund: after the deadline " + refunded.error)) return;
  check(gate.alice.client->tryExtractClaimedSecret(swap.alice).empty(), "refund: reveals no secret");
  check(gate.waitUntilFinal(
            [&] { return gate.alice.client->lockRefunded(swap.alice) == LockRefund::REFUNDED; }),
        "finality: the refund reads at finalized");
}

// Only time may move a deadline: a million blocks must change nothing.
static void testBlockNumberJump(Gate& gate) {
  PointSwap swap = newPointSwap(gate.bob.address, gate.blockTime("latest") + LONG_LOCK_SECONDS);
  const ChainClientResult locked = gate.alice.client->lock(swap.alice);
  if (!check(locked.success, "block jump: Alice locks " + locked.error)) return;
  swap.alice.ctrLockTxId = swap.bob.ctrLockTxId = locked.txId;
  const uint64_t before = gate.node.blockNumber();
  gate.node.mine(1000000);
  check(gate.node.blockNumber() >= before + 1000000, "block jump: the block number moved by a million");
  std::string txHash;
  bool mayBeSent = false;
  check(!gate.alice.rpc->refundPoint(gate.alice.address, locked.txId, txHash, nullptr, {}, &mayBeSent),
        "block jump: the refund is still closed");
  const std::string error = gate.bob.client->claimDeadlineError(swap.bob);
  check(error.empty(), "block jump: the claim still has its time " + error);
}

static void testTimeJump(Gate& gate) {
  PointSwap swap = newPointSwap(gate.bob.address, gate.blockTime("latest") + LONG_LOCK_SECONDS);
  const ChainClientResult locked = gate.alice.client->lock(swap.alice);
  if (!check(locked.success, "time jump: Alice locks " + locked.error)) return;
  swap.alice.ctrLockTxId = swap.bob.ctrLockTxId = locked.txId;
  const uint64_t before = gate.node.blockNumber();
  gate.waitForBlockTime(swap.alice.ctrDeadline);
  check(gate.node.blockNumber() == before + 1, "time jump: one block passed the deadline");
  uint64_t now = 0;
  check(!gate.alice.client->getDeadlineClockNow(now), "time jump: a clock hours from this computer is not trusted");
  const ChainClientResult refunded = gate.alice.client->refund(swap.alice);
  check(refunded.success && gate.mined(refunded.txId), "time jump: the refund opens " + refunded.error);
}

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <rpc url> <registry address>\n", argv[0]);
    return 2;
  }
  const std::string url = argv[1];
  Node node(url);
  Gate gate{node, node.isAnvil(), url, argv[2]};
  const char* aliceEnv = std::getenv("EVM_GATE_ALICE_KEY");
  const char* bobEnv = std::getenv("EVM_GATE_BOB_KEY");
  const std::string aliceKey = aliceEnv ? aliceEnv : gate.anvil ? ANVIL_ALICE_KEY : "";
  const std::string bobKey = bobEnv ? bobEnv : gate.anvil ? ANVIL_BOB_KEY : "";
  if (addressOf(aliceKey).empty() || addressOf(bobKey).empty()) {
    std::fprintf(stderr, "set EVM_GATE_ALICE_KEY and EVM_GATE_BOB_KEY to two funded keys (64 hex digits)\n");
    return 2;
  }
  if (!check(EthRpcClient(url, 0).getChainId(gate.chainId), "the node answers eth_chainId")) return 1;
  std::printf("chain id %llu, %s mode\n", static_cast<unsigned long long>(gate.chainId),
              gate.anvil ? "anvil" : "live network");
  try {
    gate.alice = gate.party(aliceKey);
    gate.bob = gate.party(bobKey);
    if (deployIfMissing(gate)) {
      testSupport(gate, aliceKey);
      testLockAndClaim(gate);
      testRefundAndLateClaim(gate);
      if (gate.anvil) {
        testBlockNumberJump(gate);
        testTimeJump(gate);
      }
    }
  } catch (const std::exception& e) {
    check(false, std::string("the gate ran to the end: ") + e.what());
  }
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
