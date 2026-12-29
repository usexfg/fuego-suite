#include <HTTP/httplib.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Common/JsonValue.h"
#include "SwapDaemon/Bitcoin/BtcChainClient.h"
#include "SwapDaemon/Ethereum/EthChainClient.h"
#include "SwapDaemon/Litecoin/LtcChainClient.h"
#include "SwapDaemon/SwapPairCatalog.h"
#include "SwapDaemon/Utxo/UtxoHtlc.h"
#include "SwapDaemon/Utxo/UtxoHtlcSwap.h"
#include "ScriptedPointTimelock.h"
#include "crypto/keccak.h"

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("FAIL: %s\n", what.c_str());
  }
}

class ScriptedNode {
public:
  using Answer = std::function<bool(const std::string&, const Common::JsonValue&, std::string&)>;

  explicit ScriptedNode(Answer answer) : m_answer(std::move(answer)) {
    m_server.Post(".*", [this](const httplib::Request& request, httplib::Response& response) {
      const Common::JsonValue call = Common::JsonValue::fromString(request.body);
      std::string result = "null";
      std::lock_guard<std::mutex> guard(mutex);
      const bool ok = !silent && m_answer(call("method").getString(), call("params"), result);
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
  std::mutex mutex;
  bool silent = false;

private:
  Answer m_answer;
  httplib::Server m_server;
  std::thread m_thread;
};

struct Backend {
  virtual ~Backend() = default;
  virtual IChainClient& client() = 0;
  virtual SwapParams params() = 0;
  virtual void silence(bool silent) = 0;
  virtual void loseNextRefund() = 0;
  virtual unsigned refundsReceived() = 0;
  virtual void mine() = 0;
};

static const char* const LOCK_TXID = "4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b";
static const uint64_t LOCK_VALUE = 1234567;
static const uint32_t TIMEOUT = 850000;
static const uint32_t LOCK_HEIGHT = 849990;

class UtxoBackend : public Backend {
public:
  UtxoBackend(SwapPair pair, const std::string& wif) : m_pair(pair) {
    UtxoHtlcTerms terms;
    terms.hashLock = std::vector<uint8_t>(32, 0x42);
    std::array<uint8_t, 32> key;
    key.fill(0x11);
    compressedPublicKey(key, terms.senderPubKey);
    key.fill(0x22);
    compressedPublicKey(key, terms.recipientPubKey);
    terms.timeoutBlock = TIMEOUT;
    m_script = buildHtlcScript(terms);
    m_node.reset(new ScriptedNode([this](const std::string& method, const Common::JsonValue& args,
                                         std::string& result) { return answer(method, args, result); }));
    if (pair == SwapPair::BTC)
      m_client.reset(new BtcChainClient(std::make_unique<BtcRpcClient>("127.0.0.1", m_node->port, "u", "p"), wif));
    else
      m_client.reset(new LtcChainClient(std::make_unique<LtcRpcClient>("127.0.0.1", m_node->port, "u", "p"), wif));
  }

  IChainClient& client() override { return *m_client; }

  SwapParams params() override {
    SwapParams params{};
    params.pair = m_pair;
    params.role = SwapRole::ALICE;
    params.ctrLockTxId = LOCK_TXID;
    params.ctrLockVout = 1;
    params.chainState = encodeHex(m_script);
    params.ctrAmount = AtomicAmount(std::to_string(LOCK_VALUE));
    params.ctrDeadline = TIMEOUT;
    return params;
  }

  void silence(bool silent) override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    m_node->silent = silent;
  }
  void loseNextRefund() override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    m_lose = true;
  }
  unsigned refundsReceived() override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    return m_received;
  }
  void mine() override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    if (!m_pending.empty()) {
      m_mined = m_pending;
      m_minedAt = m_tip + 1;
      m_pending.clear();
    }
    m_tip += 10;
  }

private:
  static std::string blockHash(uint64_t height) {
    char text[65];
    std::snprintf(text, sizeof(text), "%064llx", static_cast<unsigned long long>(height));
    return text;
  }
  static std::string spendingTx(const std::string& raw) {
    return "{\"txid\":\"" + std::string(64, 'f') + "\",\"hex\":\"" + raw + "\",\"vin\":[{\"txid\":\"" + LOCK_TXID +
           "\",\"vout\":1}]}";
  }

  bool answer(const std::string& method, const Common::JsonValue& args, std::string& result) {
    if (method == "getblockcount") {
      result = std::to_string(m_tip);
    } else if (method == "getblockhash") {
      if (static_cast<uint64_t>(args[0].getInteger()) > m_tip) return false;
      result = "\"" + blockHash(args[0].getInteger()) + "\"";
    } else if (method == "getblockheader") {
      result = "{\"height\":" + std::to_string(std::stoull(args[0].getString(), nullptr, 16)) + "}";
    } else if (method == "getblock") {
      const uint64_t height = std::stoull(args[0].getString(), nullptr, 16);
      result = "{\"tx\":[" + (height == m_minedAt ? spendingTx(m_mined) : std::string()) + "]}";
    } else if (method == "gettransaction") {
      result = "{\"blockhash\":\"" + blockHash(LOCK_HEIGHT) + "\"}";
    } else if (method == "gettxout") {
      const bool withMempool = args.size() > 2 && args[2].getBool();
      if (!m_mined.empty() || (withMempool && !m_pending.empty())) return true;
      result = "{\"value\":0.01234567,\"confirmations\":11,\"scriptPubKey\":{\"hex\":\"" +
               encodeHex(htlcScriptPubKey(UtxoHtlcEncoding::P2WSH, m_script)) + "\"}}";
    } else if (method == "getrawmempool") {
      result = m_pending.empty() ? "[]" : "[\"" + std::string(64, 'f') + "\"]";
    } else if (method == "getrawtransaction") {
      if (m_pending.empty()) return false;
      result = spendingTx(m_pending);
    } else if (method == "sendrawtransaction") {
      if (m_lose) {
        m_lose = false;
        return false;
      }
      if (!m_mined.empty()) return false;
      ++m_received;
      m_pending = args[0].getString();
      result = "\"" + std::string(64, 'f') + "\"";
    } else {
      return false;
    }
    return true;
  }

  SwapPair m_pair;
  std::vector<uint8_t> m_script;
  uint64_t m_tip = TIMEOUT + 5;
  uint64_t m_minedAt = 0;
  std::string m_pending;
  std::string m_mined;
  bool m_lose = false;
  unsigned m_received = 0;
  std::unique_ptr<ScriptedNode> m_node;
  std::unique_ptr<IChainClient> m_client;
};

static std::string abiWord(uint64_t value) {
  std::ostringstream out;
  out << std::hex << value;
  return std::string(64 - out.str().size(), '0') + out.str();
}

class EvmBackend : public Backend {
public:
  explicit EvmBackend(SwapPair pair) : m_pair(pair) {
    m_node.reset(new ScriptedNode([this](const std::string& method, const Common::JsonValue&, std::string& result) {
      return answer(method, result);
    }));
    auto rpc = std::make_unique<EthRpcClient>("http://127.0.0.1:" + std::to_string(m_node->port), 0,
                                              std::string(64, '1'), "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A", 1);
    rpc->setPtlcRegistry(CANONICAL_PTLC_REGISTRY_ADDRESS);
    m_client.reset(new EthChainClient(std::move(rpc), "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A", "ETH"));
  }

  IChainClient& client() override { return *m_client; }

  SwapParams params() override {
    SwapParams params{};
    params.pair = m_pair;
    params.role = SwapRole::ALICE;
    params.ctrLockTxId = std::string(64, 'c');
    params.ctrAmount = AtomicAmount("1000000");
    params.ctrDeadline = TIMEOUT;
    ScriptedEvm::usePointLock(params);
    return params;
  }

  void silence(bool silent) override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    m_node->silent = silent;
  }
  void loseNextRefund() override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    m_lose = true;
  }
  unsigned refundsReceived() override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    return m_received;
  }
  void mine() override {
    std::lock_guard<std::mutex> guard(m_node->mutex);
    if (m_received) m_refunded = true;
    m_tip += 10;
  }

private:
  bool answer(const std::string& method, std::string& result) {
    if (method == "eth_blockNumber") result = "\"0xf4240\"";
    else if (method == "eth_getCode") result = "\"" + ScriptedEvm::pinnedRuntimeCode() + "\"";
    else if (method == "eth_call")
      result = "\"0x" + std::string(24, '0') + std::string(38, '0') + "bb" + std::string(24, '0') +
               std::string(38, '0') + "aa" + abiWord(1000000) + ScriptedEvm::addressWord(ScriptedEvm::GENERATOR_ADDRESS) + abiWord(TIMEOUT) +
               abiWord(0) + abiWord(m_refunded ? 1 : 0) + std::string(64, '0') + "\"";
    else if (method == "eth_maxPriorityFeePerGas") result = "\"0x3b9aca00\"";
    else if (method == "eth_getBlockByNumber") result = "{\"number\":\"0xf4240\",\"timestamp\":\"0x6b49d200\",\"baseFeePerGas\":\"0x3b9aca00\"}";
    else if (method == "eth_estimateGas") result = "\"0x10000\"";
    else if (method == "eth_getBalance") result = "\"0xde0b6b3a7640000\"";
    else if (method == "eth_getTransactionCount") result = "\"0x7\"";
    else if (method == "eth_getTransactionByHash") result = "null";
    else if (method == "eth_sendRawTransaction") {
      if (m_lose) {
        m_lose = false;
        return false;
      }
      ++m_received;
      result = "\"0x" + std::string(64, 'f') + "\"";
    } else
      return false;
    return true;
  }

  SwapPair m_pair;
  uint64_t m_tip = 1000000;
  bool m_refunded = false;
  bool m_lose = false;
  unsigned m_received = 0;
  std::unique_ptr<ScriptedNode> m_node;
  std::unique_ptr<IChainClient> m_client;
};

struct SignedTx {
  std::string hash;
  uint64_t nonce = 0;
  uint64_t tip = 0;
  uint64_t maxFee = 0;
};

static SignedTx readSignedTx(const std::string& hex) {
  const std::vector<uint8_t> raw = [&] {
    std::vector<uint8_t> bytes;
    decodeHex(hex.substr(2), bytes);
    return bytes;
  }();
  size_t at = 1;
  if (raw.at(at) >= 0xf8)
    at += 1 + raw.at(at) - 0xf7;
  else
    at += 1;
  uint64_t fields[4] = {};
  for (uint64_t& field : fields) {
    const uint8_t head = raw.at(at++);
    if (head < 0x80) {
      field = head;
      continue;
    }
    for (int i = 0; i < head - 0x80; ++i) field = field << 8 | raw.at(at++);
  }
  std::array<uint8_t, 32> digest;
  keccak(raw.data(), static_cast<int>(raw.size()), digest.data(), 32);
  SignedTx tx;
  tx.hash = "0x" + encodeHex(std::vector<uint8_t>(digest.begin(), digest.end()));
  tx.nonce = fields[1];
  tx.tip = fields[2];
  tx.maxFee = fields[3];
  return tx;
}

class StuckEvm {
public:
  StuckEvm() {
    m_node.reset(new ScriptedNode([this](const std::string& method, const Common::JsonValue& args,
                                         std::string& result) { return answer(method, args, result); }));
    auto rpc = std::make_unique<EthRpcClient>("http://127.0.0.1:" + std::to_string(m_node->port), 0,
                                              std::string(64, '1'), "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A", 1);
    rpc->setPtlcRegistry(CANONICAL_PTLC_REGISTRY_ADDRESS);
    m_client.reset(new EthChainClient(std::move(rpc), "0x19E7E376E7C213B7E7e7e46cc70A5dD086DAff2A", "ETH"));
  }

  ChainClientResult refund() {
    SwapParams params{};
    params.pair = SwapPair::ETH;
    params.ctrLockTxId = std::string(64, 'c');
    params.ctrRefundSlot = slot;
    ScriptedEvm::usePointLock(params);
    params.saveRefundSlot = [this](const std::string& next) {
      if (diskFull) return false;
      saved = next;
      sentWhenSaved = sends;
      return true;
    };
    const ChainClientResult result = m_client->refund(params);
    if (!result.chainState.empty()) slot = result.chainState;
    return result;
  }

  std::string saved;
  unsigned sentWhenSaved = 0;
  bool diskFull = false;

  std::string slot;
  uint64_t mined = 7;
  unsigned sends = 0;
  bool dropAnswer = false;
  std::map<uint64_t, SignedTx> pool;

private:
  bool answer(const std::string& method, const Common::JsonValue& args, std::string& result) {
    if (method == "eth_maxPriorityFeePerGas") result = "\"0x3b9aca00\"";
    else if (method == "eth_getCode") result = "\"" + ScriptedEvm::pinnedRuntimeCode() + "\"";
    else if (method == "eth_getBlockByNumber") result = "{\"number\":\"0xf4240\",\"timestamp\":\"0x6b49d200\",\"baseFeePerGas\":\"0x3b9aca00\"}";
    else if (method == "eth_estimateGas") result = "\"0x10000\"";
    else if (method == "eth_getBalance") result = "\"0xde0b6b3a7640000\"";
    else if (method == "eth_getTransactionCount") {
      uint64_t count = mined;
      if (args[1].getString() == "pending")
        while (pool.count(count)) ++count;
      result = "\"0x" + std::string(1, "0123456789abcdef"[count]) + "\"";
    } else if (method == "eth_getTransactionByHash") {
      result = "null";
      for (const auto& entry : pool)
        if (entry.second.hash == args[0].getString()) result = "{\"hash\":\"" + entry.second.hash + "\"}";
    } else if (method == "eth_sendRawTransaction") {
      const SignedTx tx = readSignedTx(args[0].getString());
      const auto held = pool.find(tx.nonce);
      if (held != pool.end() && (tx.maxFee < held->second.maxFee + held->second.maxFee / 10 ||
                                 tx.tip < held->second.tip + held->second.tip / 10))
        return false;
      pool[tx.nonce] = tx;
      ++sends;
      if (dropAnswer) {
        dropAnswer = false;
        return false;
      }
      result = "\"" + tx.hash + "\"";
    } else
      return false;
    return true;
  }

  std::unique_ptr<ScriptedNode> m_node;
  std::unique_ptr<EthChainClient> m_client;
};

static void testAStuckRefundIsReplaced() {
  StuckEvm node;
  const ChainClientResult first = node.refund();
  check(first.success && node.pool.size() == 1 && node.pool.begin()->first == 7, "the first refund takes the next nonce");
  const SignedTx stuck = node.pool[7];
  check(first.txId == stuck.hash, "under the hash of what was signed");
  const ChainClientResult second = node.refund();
  check(second.success && node.pool.size() == 1 && second.txId != first.txId && node.pool[7].maxFee > stuck.maxFee,
        "a retry replaces it at the same nonce with a higher fee (" + second.error + ")");
}

static void testALostAnswerDoesNotRaiseTheFee() {
  StuckEvm node;
  node.dropAnswer = true;
  check(!node.refund().success && node.sends == 1, "the answer is lost after the node took the refund");
  const std::string held = node.pool[7].hash;
  const ChainClientResult found = node.refund();
  check(found.success && found.txId == held && node.sends == 1, "the pending refund is taken up without another");
  const ChainClientResult later = node.refund();
  check(later.success && node.sends == 2 && node.pool.size() == 1 && later.txId != held, "and replaced after that");
}

static void testAFreedNonceIsNotReused() {
  StuckEvm node;
  check(node.refund().success, "a refund goes out");
  node.mined = 8;
  check(node.refund().success && node.pool.size() == 2 && node.pool.count(8) == 1, "a used nonce is left alone");
  node.pool.clear();
  node.pool[8] = SignedTx{"0xsomethingelse", 8, 1000000000, 3000000000};
  check(node.refund().success && node.pool[8].hash == "0xsomethingelse" && node.pool.count(9) == 1,
        "another transaction at the old nonce is not replaced once the refund is gone");
}

// The daemon stops after sending and before it saves what the call returned.
static void testARefundSentBeforeACrashIsFoundAgain() {
  StuckEvm node;
  check(node.refund().success && node.sentWhenSaved == 0 && !node.saved.empty(), "the slot is saved before the send");
  const std::string sent = node.pool[7].hash;
  node.slot = node.saved;
  const ChainClientResult found = node.refund();
  check(found.success && found.txId == sent && node.sends == 1 && node.pool.size() == 1,
        "the restarted daemon takes up the pending refund and queues none behind it");
  const ChainClientResult later = node.refund();
  check(later.success && node.pool.size() == 1 && node.pool[7].hash != sent, "and then replaces it at its nonce");
}

static void testNothingIsSentIfTheSlotCannotBeSaved() {
  StuckEvm node;
  node.diskFull = true;
  check(!node.refund().success && node.sends == 0, "a refund that cannot be recorded is not sent");
}

static std::unique_ptr<Backend> backendFor(SwapPair pair) {
  switch (pair) {
    case SwapPair::BTC:
      return std::make_unique<UtxoBackend>(pair, "KwntMbt59tTsj8xqpqYqRRWufyjGunvhSyeMo3NTYpFYzZbXJ5Hp");
    case SwapPair::LTC:
      return std::make_unique<UtxoBackend>(pair, "T3d9oMBFZGSUVybiNUVhdn4HcqNayswbGBYcer117nRiWT8Gph6i");
    case SwapPair::ETH:
      return std::make_unique<EvmBackend>(pair);
    default:
      return nullptr;
  }
}

int main() {
  unsigned open = 0;
  for (const auto& descriptor : SWAP_PAIR_CATALOG) {
    // Ethereum is closed to new swaps only: one saved on it still refunds.
    if (!isExecutableSwapPair(descriptor.id) && descriptor.pair != SwapPair::ETH) continue;
    ++open;
    const std::string name = descriptor.symbol;
    const std::unique_ptr<Backend> backend = backendFor(descriptor.pair);
    check(backend != nullptr, name + " is open but its adapter's refund answers are not exercised here");
    if (!backend) continue;
    IChainClient& client = backend->client();
    const SwapParams params = backend->params();

    check(client.lockRefunded(params) == LockRefund::NOT_REFUNDED, name + ": an open lock reads as not refunded");
    backend->loseNextRefund();
    const ChainClientResult lost = client.refund(params);
    check(!lost.success && !lost.nothingSent, name + ": a lost answer is not reported as nothing sent");
    backend->silence(true);
    check(client.lockRefunded(params) == LockRefund::UNKNOWN, name + ": no verdict while the chain cannot be read");
    backend->silence(false);
    check(client.lockRefunded(params) == LockRefund::NOT_REFUNDED, name + ": the lock still reads open");
    const ChainClientResult again = client.refund(params);
    check(again.success && backend->refundsReceived() == 1, name + ": the refund goes out again (" + again.error + ")");
    backend->mine();
    check(client.lockRefunded(params) == LockRefund::REFUNDED, name + ": a mined refund is reported");
  }
  check(open > 0, "no pair is open");
  testAStuckRefundIsReplaced();
  testALostAnswerDoesNotRaiseTheFee();
  testAFreedNonceIsNotReused();
  testARefundSentBeforeACrashIsFoundAgain();
  testNothingIsSentIfTheSlotCannotBeSaved();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
