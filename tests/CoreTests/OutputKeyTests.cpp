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
    note.term = 0;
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

}  // namespace

int main() {
  testBlocksPoolAndTemplateAtTheFork();
  testEveryOutputType();
  testDevFundKeyAndCost();
  printf("%d/%d passed\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
