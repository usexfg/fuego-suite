#include <HTTP/httplib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "ScriptedPointTimelock.h"
#include "SwapDaemon/Bitcoin/BtcChainClient.h"
#include "SwapDaemon/Ethereum/EthChainClient.h"
#include "SwapDaemon/Litecoin/LtcChainClient.h"
#include "SwapDaemon/SwapPairCatalog.h"
#include "SwapDaemon/Utxo/UtxoHtlc.h"
#include "SwapDaemon/Utxo/UtxoPointLock.h"
#include "crypto/keccak.h"

using namespace XfgSwap;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const std::string& what) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  std::printf("FAIL: %s\n", what.c_str());
}

class ScriptedNode {
public:
  using Answer = std::function<bool(const std::string&, const Common::JsonValue&, std::string&)>;

  explicit ScriptedNode(Answer answer) : m_answer(std::move(answer)) {
    m_server.Post(".*", [this](const httplib::Request& request, httplib::Response& response) {
      const Common::JsonValue call = Common::JsonValue::fromString(request.body);
      std::string result = "null";
      std::lock_guard<std::mutex> guard(m_mutex);
      const bool ok = m_answer(call("method").getString(), call("params"), result);
      response.set_content("{\"jsonrpc\":\"2.0\",\"id\":" + call("id").toString() +
                               (ok ? ",\"error\":null,\"result\":" + result
                                   : ",\"result\":null,\"error\":{\"code\":-1,\"message\":\"no answer\"}") +
                               "}",
                           "application/json");
    });
    port = static_cast<uint16_t>(m_server.bind_to_any_port("127.0.0.1"));
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    while (!m_server.is_running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ~ScriptedNode() {
    m_server.stop();
    if (m_thread.joinable()) m_thread.join();
  }

  uint16_t port = 0;

private:
  Answer m_answer;
  std::mutex m_mutex;
  httplib::Server m_server;
  std::thread m_thread;
};

constexpr uint32_t TIMEOUT = 850000;
constexpr uint64_t EVM_DEADLINE = 1900000000;
constexpr uint64_t LOCK_VALUE = 1234567;
const char* const LOCK_TXID = "4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b";
const char* const EVM_ADDRESS = "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A";
const char* const SELLER_EVM_ADDRESS = "0x00000000000000000000000000000000000000aa";

std::string compressedKeyHex(uint8_t fill) {
  std::array<uint8_t, 32> secret;
  secret.fill(fill);
  std::vector<uint8_t> key;
  compressedPublicKey(secret, key);
  return encodeHex(key);
}

std::string littleEndianHex(uint64_t value, size_t bytes) {
  std::vector<uint8_t> out(bytes);
  for (size_t i = 0; i < bytes; ++i) out[i] = static_cast<uint8_t>(value >> (8 * i));
  return encodeHex(out);
}

std::string outputHex(uint64_t value, const std::vector<uint8_t>& script) {
  return littleEndianHex(value, 8) + littleEndianHex(script.size(), 1) + encodeHex(script);
}

struct UtxoWallet {
  bool readable = true;
  std::string deadSendMark;
  unsigned sends = 0;
  std::vector<uint8_t> lockScript;

  std::string fundingHex() const {
    const std::vector<uint8_t> change(22, 0x00);
    return "02000000" "01" + std::string(64, '7') + "00000000" "00" "ffffffff" "02" + outputHex(9999, change) +
           outputHex(LOCK_VALUE, lockScript) + "00000000";
  }

  bool answer(const std::string& method, std::string& result) {
    if (!readable) return false;
    if (method == "listtransactions") {
      const std::string send = "{\"category\":\"send\",\"amount\":-0.01234567,\"txid\":\"";
      const std::string dead = deadSendMark.empty() ? "" : send + std::string(64, 'd') + "\"," + deadSendMark + "},";
      result = sends == 0 ? "[]" : "[" + dead + send + LOCK_TXID + "\",\"confirmations\":0}]";
    } else if (method == "gettransaction") {
      if (sends == 0) return false;
      result = "{\"hex\":\"" + fundingHex() + "\"}";
    } else if (method == "sendtoaddress") {
      ++sends;
      return false;
    } else {
      return false;
    }
    return true;
  }
};

void testUtxoLock(SwapPair pair, const std::string& wif) {
  const std::string name = swapPairToString(pair);
  UtxoWallet wallet;
  ScriptedNode node([&](const std::string& method, const Common::JsonValue&, std::string& result) {
    return wallet.answer(method, result);
  });
  std::unique_ptr<IChainClient> client;
  if (pair == SwapPair::BTC)
    client.reset(new BtcChainClient(std::make_unique<BtcRpcClient>("127.0.0.1", node.port, "u", "p"), wif));
  else
    client.reset(new LtcChainClient(std::make_unique<LtcRpcClient>("127.0.0.1", node.port, "u", "p"), wif));

  SwapParams params{};
  params.pair = pair;
  params.role = SwapRole::ALICE;
  params.lockType = SwapLockType::PTLC;
  params.ctrPubKey = compressedKeyHex(0x22);
  params.secpPubHex = compressedKeyHex(0x33);
  params.ctrAmount = AtomicAmount(std::to_string(LOCK_VALUE));
  params.ctrDeadline = TIMEOUT;

  PointLockTerms terms;
  std::vector<uint8_t> buyerKey;
  std::vector<uint8_t> sellerKey;
  decodeHex(compressedKeyHex(0x11), buyerKey);
  decodeHex(params.ctrPubKey, sellerKey);
  std::copy(buyerKey.begin() + 1, buyerKey.end(), terms.aliceKey.begin());
  std::copy(sellerKey.begin() + 1, sellerKey.end(), terms.bobKey.begin());
  std::vector<uint8_t> swapPoint;
  decodeHex(params.secpPubHex, swapPoint);
  std::copy(swapPoint.begin(), swapPoint.end(), terms.adaptorPoint.begin());
  terms.timeoutBlock = TIMEOUT;
  check(pointLockScriptPubKey(terms, wallet.lockScript), name + ": the lock script can be built");

  ChainClientResult lock;
  check(client->findLock(params, lock) != IChainClient::LockSearch::FOUND, name + ": nothing is found before a send");
  const ChainClientResult lost = client->lock(params);
  check(!lost.success && !lost.nothingSent && wallet.sends == 1, name + ": the lock was sent and its answer lost");

  check(client->findLock(params, lock) == IChainClient::LockSearch::FOUND, name + ": the sent lock is found");
  check(lock.txId == LOCK_TXID && lock.outputIndex == 1, name + ": it names the output that pays the lock");
  PointLockState state;
  check(decodePointLockState(lock.chainState, state) && state.terms.timeoutBlock == TIMEOUT &&
            state.terms.bobKey == terms.bobKey && !state.claimOffers.empty(),
        name + ": it carries the state the seller needs to claim");
  check(wallet.sends == 1, name + ": the search sends nothing");

  for (const std::string mark : {"\"confirmations\":0,\"replaced_by_txid\":\"" + std::string(LOCK_TXID) + "\"",
                                 std::string("\"confirmations\":-3")}) {
    wallet.deadSendMark = mark;
    check(client->findLock(params, lock) == IChainClient::LockSearch::FOUND && lock.txId == LOCK_TXID,
          name + ": a send that can no longer confirm is passed over (" + mark + ")");
  }
  wallet.deadSendMark.clear();

  SwapParams other = params;
  other.ctrDeadline += 1;
  check(client->findLock(other, lock) != IChainClient::LockSearch::FOUND, name + ": a lock of other terms is not taken");
  other = params;
  other.secpPubHex = compressedKeyHex(0x44);
  check(client->findLock(other, lock) != IChainClient::LockSearch::FOUND,
        name + ": another swap with the same parties, amount and timeout does not take this lock for its own");
  wallet.readable = false;
  check(client->findLock(params, lock) == IChainClient::LockSearch::UNKNOWN, name + ": no verdict without the wallet");
}

std::string word(uint64_t value) {
  std::ostringstream out;
  out << std::hex << value;
  return std::string(64 - out.str().size(), '0') + out.str();
}

std::string contractIdOf(const std::string& condition, uint64_t amount) {
  std::vector<uint8_t> packed;
  decodeHex(std::string(EVM_ADDRESS + 2) + std::string(SELLER_EVM_ADDRESS + 2) + word(amount) + condition + word(EVM_DEADLINE),
            packed);
  std::vector<uint8_t> digest(32);
  keccak(packed.data(), static_cast<int>(packed.size()), digest.data(), static_cast<int>(digest.size()));
  return encodeHex(digest);
}

void testEvmLock() {
  const std::string name = "ETH point lock";
  constexpr uint64_t AMOUNT = 1000000;
  std::string openLock;
  std::string registryAsked;
  bool refunded = false;
  bool readable = true;
  uint64_t finalizedTime = EVM_DEADLINE - 100;
  // The Ethereum address of secret key 1 is a published constant.
  const std::string pointAddress = "7e5f4552091a69125d5dfcb7b8c2659029395bdf";
  ScriptedNode node([&](const std::string& method, const Common::JsonValue& args, std::string& result) {
    if (method == "eth_getCode") {
      result = "\"" + ScriptedEvm::pinnedRuntimeCode() + "\"";
      return true;
    }
    if (readable && method == "eth_getBlockByNumber") {
      std::ostringstream block;
      block << "{\"number\":\"0x1\",\"timestamp\":\"0x" << std::hex << finalizedTime << "\"}";
      result = block.str();
      return true;
    }
    if (!readable || method != "eth_call") return false;
    const std::string data = args[0]("data").getString();
    registryAsked = args[0]("to").getString();
    const bool known = !openLock.empty() && data.size() >= 64 && data.substr(data.size() - 64) == openLock;
    result = "\"0x" + word(0xbb) + word(0xaa) + word(known ? AMOUNT : 0) + std::string(24, '0') + pointAddress +
             word(known ? EVM_DEADLINE : 0) + word(0) + word(known && refunded ? 1 : 0) + word(0) + "\"";
    return true;
  });
  auto rpc = std::make_unique<EthRpcClient>("http://127.0.0.1:" + std::to_string(node.port), 0, std::string(64, '1'),
                                            EVM_ADDRESS, 1);
  rpc->setPtlcRegistry(CANONICAL_PTLC_REGISTRY_ADDRESS);
  EthChainClient client(std::move(rpc), EVM_ADDRESS, "ETH");

  SwapParams params{};
  params.pair = SwapPair::ETH;
  params.role = SwapRole::ALICE;
  params.ctrAddress = SELLER_EVM_ADDRESS;
  params.ctrAmount = AtomicAmount(std::to_string(AMOUNT));
  params.ctrDeadline = EVM_DEADLINE;
  // Swaps here use point locks only, so a hash lock is never taken for one's own.
  ChainClientResult unused;
  check(client.findLock(params, unused) == IChainClient::LockSearch::UNKNOWN && unused.txId.empty(),
        name + ": a hash lock is not searched for");
  params.lockType = SwapLockType::PTLC;
  params.secpPubHex = "0279be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
  const std::string condition = pointAddress;

  ChainClientResult lock;
  check(client.findLock(params, lock) == IChainClient::LockSearch::UNKNOWN, name + ": a lock may still be on its way");
  check(!lock.success && lock.txId == contractIdOf(condition, AMOUNT), name + ": the id it would have is named");
  finalizedTime = EVM_DEADLINE - 1;
  check(client.findLock(params, lock) == IChainClient::LockSearch::UNKNOWN, name + ": the deadline is not final yet");
  finalizedTime = EVM_DEADLINE;
  check(client.findLock(params, lock) == IChainClient::LockSearch::ABSENT, name + ": past the deadline it cannot appear");
  finalizedTime = EVM_DEADLINE - 100;
  openLock = contractIdOf(condition, AMOUNT);
  check(client.findLock(params, lock) == IChainClient::LockSearch::FOUND && lock.success && lock.txId == openLock,
        name + ": the sent lock is found by its terms");
  check(registryAsked == CANONICAL_PTLC_REGISTRY_ADDRESS, name + ": the point-lock registry is asked");
  refunded = true;
  check(client.findLock(params, lock) == IChainClient::LockSearch::FOUND, name + ": a settled lock is still found");
  SwapParams other = params;
  other.ctrDeadline += 1;
  check(client.findLock(other, lock) != IChainClient::LockSearch::FOUND, name + ": a lock of other terms is not taken");
  readable = false;
  finalizedTime = EVM_DEADLINE;
  check(client.findLock(params, lock) == IChainClient::LockSearch::UNKNOWN, name + ": no verdict without the chain");
}

}  // namespace

int main() {
  unsigned open = 0;
  for (const auto& descriptor : SWAP_PAIR_CATALOG) {
    if (!isExecutableSwapPair(descriptor.id)) continue;
    ++open;
    switch (descriptor.pair) {
      case SwapPair::BTC: testUtxoLock(descriptor.pair, "KwntMbt59tTsj8xqpqYqRRWufyjGunvhSyeMo3NTYpFYzZbXJ5Hp"); break;
      case SwapPair::LTC: testUtxoLock(descriptor.pair, "T3d9oMBFZGSUVybiNUVhdn4HcqNayswbGBYcer117nRiWT8Gph6i"); break;
      case SwapPair::ETH: break;
      default: check(false, std::string(descriptor.symbol) + " is open but its lock search is not exercised here");
    }
  }
  check(open > 0, "no pair is open");
  // Ethereum is closed to new swaps; a swap already recorded still needs its lock found.
  testEvmLock();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
