// From v11 every output key is a point of the prime-order subgroup.

#include <chrono>
#include <cstring>

#include "CoreTestNode.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/OutputTargets.h"
#include "crypto/SwapNote.h"
#include "crypto/crypto.h"

namespace {

constexpr uint32_t V11_HEIGHT = 60;
constexpr uint8_t V10 = BLOCK_MAJOR_VERSION_10;
constexpr uint8_t V11 = BLOCK_MAJOR_VERSION_11;
constexpr const char* TORSION_POINT = "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a";

Crypto::PublicKey freshKey() {
  Crypto::PublicKey key;
  Crypto::SecretKey secret;
  Crypto::generate_keys(key, secret);
  return key;
}

struct BadKey {
  const char* name;
  Crypto::PublicKey key;
};

std::vector<BadKey> badKeys() {
  Crypto::PublicKey offCurve{};
  for (uint8_t candidate = 2; offCurve.data[0] == 0 || Crypto::check_key(offCurve); ++candidate) {
    offCurve.data[0] = candidate;
  }
  Crypto::PublicKey identity{};
  identity.data[0] = 1;
  Crypto::PublicKey torsion{};
  Common::podFromHex(TORSION_POINT, torsion);
  return {{"off the curve", offCurve}, {"identity", identity}, {"of order eight", torsion}};
}

TransactionOutput outputOf(uint64_t amount, const TransactionOutputTarget& target) {
  TransactionOutput output;
  output.amount = amount;
  output.target = target;
  return output;
}

// A spend of a mature coinbase output into notes, its first output paid to `key`.
Transaction spendTo(TestNode& node, uint32_t sourceBlock, const Crypto::PublicKey& key) {
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(sourceBlock);
  Transaction tx = node.signedNoteSpend(source, V11);
  boost::get<KeyOutput>(tx.outputs.front().target).key = key;
  node.signAgain(tx, source);
  return tx;
}

// The next template with its coinbase's first output paid to `key`.
bool coinbaseTo(TestNode& node, const Crypto::PublicKey& key) {
  Block block = node.nextTemplate();
  boost::get<KeyOutput>(block.baseTransaction.outputs.front().target).key = key;
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  const uint32_t height = node.height();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  return node.chain().pushBlock(block, {}, get_block_hash(block), bvc, height) && bvc.m_added_to_main_chain;
}

void popTip(TestNode& node) {
  const Crypto::Hash tip = node.chain().getTailId();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  node.chain().popBlock(tip);
}

void testBlocksPoolAndTemplateAtTheFork() {
  TestNode node(V11_HEIGHT);
  TEST(node.ok);
  TEST(node.mineUpTo(V11_HEIGHT));
  TEST(node.chain().getBlockMajorVersionForHeight(node.height()) == V10);
  for (const BadKey& bad : badKeys()) {
    TEST_NAMED(bad.name, node.blockWithTransactionsConnects({spendTo(node, 1, bad.key)}));
    popTip(node);
    // Coinbase keys were already required to lie on the curve.
    const bool onCurve = Crypto::check_key(bad.key);
    TEST_NAMED(bad.name, coinbaseTo(node, bad.key) == onCurve);
    if (onCurve) popTip(node);
  }
  Transaction leftover;
  size_t blobSize = 0;
  uint64_t fee = 0;
  node.daemonCore->m_mempool.take_tx(getObjectHash(spendTo(node, 1, badKeys()[0].key)), leftover, blobSize, fee);

  TEST(node.mineUpTo(V11_HEIGHT + 1));
  TEST(node.chain().getBlockMajorVersionForHeight(node.height()) == V11);
  uint32_t source = 2;
  for (const BadKey& bad : badKeys()) {
    const Transaction tx = spendTo(node, source++, bad.key);
    TEST_NAMED(bad.name, !node.blockWithTransactionsConnects({tx}));
    TEST_NAMED(bad.name, node.logHolds("has an output key outside the prime-order subgroup"));
    TEST_NAMED(bad.name, !node.poolAccepts(tx));
    TEST_NAMED(bad.name, !coinbaseTo(node, bad.key));
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, 0);
    const Block block = node.nextTemplate();
    TEST_NAMED(bad.name, std::find(block.transactionHashes.begin(), block.transactionHashes.end(), getObjectHash(tx)) ==
                             block.transactionHashes.end());
  }
  TEST_NAMED("a good key connects", node.blockWithTransactionsConnects({spendTo(node, 10, freshKey())}));
  TEST_NAMED("a good coinbase key connects", coinbaseTo(node, freshKey()));
}

// The output types a transaction of the test chain cannot pay with a balanced spend.
void testEveryOutputType() {
  TestNode node(V11_HEIGHT);
  TEST(node.ok);
  const auto accepts = [&](const TransactionOutputTarget& target, uint8_t version) {
    Transaction tx = boost::value_initialized<Transaction>();
    tx.version = TRANSACTION_VERSION_2;
    tx.outputs.push_back(outputOf(1000000, target));
    return node.chain().check_tx_outputs(tx, node.height(), version);
  };
  for (const BadKey& bad : badKeys()) {
    TransactionOutputNote note;
    note.scheme = Crypto::SIGNATURE_SCHEME_ED25519;
    note.key = bad.key;
    note.term = parameters::HEAT_TERM;
    TransactionOutputNote good = note;
    good.key = freshKey();
    TEST_NAMED(bad.name, !accepts(note, V11));
    TEST_NAMED(bad.name, accepts(good, V11));
  }
  // Retired types are refused at v11 by their type; a coinbase reaches only the key rule.
  const Crypto::PublicKey torsion = badKeys()[2].key;
  MultisignatureOutput multisignature;
  multisignature.keys = {freshKey(), torsion};
  multisignature.requiredSignatureCount = 1;
  multisignature.term = 0;
  const auto coinbaseAccepts = [&](const TransactionOutputTarget& target) {
    Block block = node.nextTemplate();
    block.majorVersion = V11;
    block.baseTransaction.version = TRANSACTION_VERSION_2;
    block.baseTransaction.outputs.push_back(outputOf(0, target));
    block.baseTransaction.outputs.back().amount = 1000000;
    node.logText.str("");
    node.chain().prevalidate_miner_transaction(block, node.height());
    return !node.logHolds("has an output key outside the prime-order subgroup");
  };
  TEST(!coinbaseAccepts(multisignature));
  multisignature.keys.back() = freshKey();
  TEST(coinbaseAccepts(multisignature));
}

// The keys consensus itself pays on mainnet, and the cost of the check.
void testDevFundKeyAndCost() {
  TestNode node;
  Logging::LoggerGroup log;
  const Currency mainnet = CurrencyBuilder(log).currency();
  AccountPublicAddress devFund;
  TEST(mainnet.parseAccountAddressString(CryptoNote::FUEGO_DEV_FUND_ADDRESS, devFund));
  TEST(Crypto::isPrimeOrderPoint(devFund.spendPublicKey));
  TEST(Crypto::isPrimeOrderPoint(devFund.viewPublicKey));

  constexpr size_t CHECKS = 2000;
  const Crypto::PublicKey key = freshKey();
  const auto start = std::chrono::steady_clock::now();
  size_t valid = 0;
  for (size_t i = 0; i < CHECKS; ++i) valid += Crypto::isPrimeOrderPoint(key);
  const auto micros =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
  TEST(valid == CHECKS);
  printf("prime-order check: %lld us each\n", static_cast<long long>(micros / CHECKS));
}

// A payment of `outputs` notes, funded from coinbase outputs from block `source` on.
Transaction manyOutputs(TestNode& node, size_t outputs, uint32_t& source) {
  constexpr uint64_t NOTE = 1000;
  const uint64_t needed = NOTE * outputs + node.currency.minimumFee(V11, outputs + 16);
  std::vector<TransactionSourceEntry> sources;
  for (uint64_t total = 0; total < needed; ++source) {
    const SpendableOutput spendable = node.largestCoinbaseOutputOfBlock(source);
    sources.push_back(spendable.source);
    total += spendable.amount;
  }
  std::vector<TransactionDestinationEntry> destinations(outputs, TransactionDestinationEntry(NOTE, node.minerAddress()));
  Transaction tx;
  Crypto::SecretKey txSecret;
  constructTransaction(node.minerAccount.getAccountKeys(), sources, destinations, {}, tx, 0, node.log, txSecret);
  return tx;
}

double templateMillis(TestNode& node, Block& block) {
  const auto start = std::chrono::steady_clock::now();
  block = node.nextTemplate();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

bool holds(const Block& block, const Transaction& tx) {
  return std::find(block.transactionHashes.begin(), block.transactionHashes.end(), getObjectHash(tx)) !=
         block.transactionHashes.end();
}

void addToPool(TestNode& node, const Transaction& tx) {
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, 0);
}

constexpr double TEMPLATE_MILLIS = 100;
constexpr size_t TOO_MANY_OUTPUTS = 24000;
constexpr size_t MOST_OUTPUTS = 15000;

// A template checks the keys of the transactions it has room for, each of them once.
void testTemplateKeyChecks() {
  Block block;
  {
    TestNode node(V11_HEIGHT);
    node.currency.m_testnetMinMixin = 0;  // spends in rings of one
    TEST(node.mineUpTo(200));
    uint32_t source = 1;
    std::vector<Transaction> large;
    for (int i = 0; i < 4; ++i) large.push_back(manyOutputs(node, TOO_MANY_OUTPUTS, source));
    printf("%zu bytes for %zu outputs\n", toBinaryArray(large[0]).size(), large[0].outputs.size());
    for (const Transaction& tx : large) {
      node.logText.str("");
      TEST(!node.poolAccepts(tx));
      TEST(node.logHolds("too big for a block template"));
    }
    TEST(node.daemonCore->get_pool_transactions_count() == 0);
    for (const Transaction& tx : large) addToPool(node, tx);
    TEST(node.daemonCore->get_pool_transactions_count() == large.size());
    const double millis = templateMillis(node, block);
    printf("template beside 4 large transactions: %.0f ms\n", millis);
    TEST(millis < TEMPLATE_MILLIS);
    TEST(block.transactionHashes.empty());
  }
  {
    TestNode node(V11_HEIGHT);
    node.currency.m_testnetMinMixin = 0;  // spends in rings of one
    TEST(node.mineUpTo(200));
    uint32_t source = 1;
    std::vector<Transaction> fitting;
    for (int i = 0; i < 4; ++i) fitting.push_back(manyOutputs(node, MOST_OUTPUTS, source));
    printf("%zu bytes for %zu outputs\n", toBinaryArray(fitting[0]).size(), fitting[0].outputs.size());
    for (const Transaction& tx : fitting) TEST(node.poolAccepts(tx));
    for (int i = 0; i < 2; ++i) {
      const double millis = templateMillis(node, block);
      printf("template over 4 admitted transactions: %.0f ms\n", millis);
      TEST(millis < TEMPLATE_MILLIS);
      TEST(block.transactionHashes.size() == 1);
    }
  }
  {
    TestNode node(V11_HEIGHT);
    node.currency.m_testnetMinMixin = 0;  // spends in rings of one
    TEST(node.mineUpTo(200));
    uint32_t source = 1;
    const Transaction large = manyOutputs(node, MOST_OUTPUTS, source);
    addToPool(node, large);
    const double first = templateMillis(node, block);
    TEST(holds(block, large));
    const double second = templateMillis(node, block);
    TEST(holds(block, large));
    printf("template with a large transaction: %.0f ms, then %.0f ms\n", first, second);
    TEST(second < TEMPLATE_MILLIS);
  }
}

// A transaction the pool took while the next block was v10 is judged again by v11's key rule.
void testPooledTorsionKeyAcrossTheFork() {
  TestNode node(V11_HEIGHT);
  TEST(node.mineUpTo(40));
  const SpendableOutput spendable = node.largestCoinbaseOutputOfBlock(1);
  // The v11 minimum fee, so that only the key separates it from the control.
  Transaction tx = node.signedNoteSpend(spendable, V11);
  tx.outputs.front().target = KeyOutput{badKeys()[2].key};
  node.signAgain(tx, {spendable});
  const Transaction control = node.signedNoteSpend(node.largestCoinbaseOutputOfBlock(2), V11);
  TEST(node.mineUpTo(V11_HEIGHT));
  const Block without = node.nextTemplate();
  TEST(node.poolAccepts(tx));
  TEST(node.poolAccepts(control));
  TEST(node.submitBlock(without));
  TEST(node.chain().getBlockMajorVersionForHeight(node.height()) == V11);
  TEST(node.daemonCore->m_mempool.have_tx(getObjectHash(tx)));
  const Block next = node.nextTemplate();
  TEST(holds(next, control));
  TEST_NAMED("not templated", !holds(next, tx));
  TEST_NAMED("not accepted in a block", !node.blockWithTransactionsConnects({tx}));
}

// The template size limit, set to the transaction's own size and to one byte less.
void testSizeLimitsAtTheByte() {
  TestNode node(V11_HEIGHT);
  node.currency.m_testnetMinMixin = 0;  // spends in rings of one
  TEST(node.mineUpTo(40));
  uint32_t source = 1;
  const Transaction tx = manyOutputs(node, 4, source);
  const size_t blobSize = toBinaryArray(tx).size();
  size_t median = 0, maxCumulative = 0;
  TEST(node.chain().templateSizes(median, maxCumulative));
  const size_t reserveForExactFit = 125 * median / 100 - blobSize;
  TEST(blobSize <= maxCumulative);
  const size_t ordinary = node.currency.m_minerTxBlobReservedSize;

  node.currency.m_minerTxBlobReservedSize = reserveForExactFit + 1;
  node.logText.str("");
  TEST_NAMED("admission: one byte over", !node.poolAccepts(tx) && node.logHolds("too big for a block template"));
  node.currency.m_minerTxBlobReservedSize = reserveForExactFit;
  TEST_NAMED("admission: at the limit", node.poolAccepts(tx));

  TEST_NAMED("template: at the limit", holds(node.nextTemplate(), tx));
  node.currency.m_minerTxBlobReservedSize = reserveForExactFit + 1;
  TEST_NAMED("template: one byte over", !holds(node.nextTemplate(), tx));
  node.currency.m_minerTxBlobReservedSize = ordinary;
}

}  // namespace

int main() {
  testTemplateKeyChecks();
  testPooledTorsionKeyAcrossTheFork();
  testSizeLimitsAtTheByte();
  testBlocksPoolAndTemplateAtTheFork();
  testEveryOutputType();
  testDevFundKeyAndCost();
  printf("%d/%d passed\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
