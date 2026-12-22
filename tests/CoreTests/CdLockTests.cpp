// From v11 the commitment transfer input (tag 0x8) is refused: a CD stays with its owner until it
// matures.

#include <cstring>
#include <limits>

#include <System/Dispatcher.h>

#include "CoreTestNode.h"
#include "CryptoNoteCore/OutputTargets.h"
#include "CryptoNoteProtocol/CryptoNoteProtocolHandler.h"
#include "P2p/LevinProtocol.h"
#include "P2p/P2pProtocolDefinitions.h"
#include "crypto/crypto.h"

namespace {

constexpr uint32_t V11_HEIGHT = 60;
constexpr uint8_t V10 = BLOCK_MAJOR_VERSION_10;
constexpr uint8_t V11 = BLOCK_MAJOR_VERSION_11;
constexpr uint8_t V12 = BLOCK_MAJOR_VERSION_12;
constexpr uint64_t AMOUNT = 5000000;
constexpr const char* REFUSAL = "Retired input or output type refused";

struct OwnedCommitment {
  KeyPair keys;
  uint32_t globalIndex = 0;
};

// Commitment outputs of AMOUNT whose keys the test holds, funded from coinbase outputs below v11.
std::vector<OwnedCommitment> fund(TestNode& node, size_t count) {
  std::vector<SpendableOutput> spent;
  std::vector<TransactionSourceEntry> sources;
  uint64_t total = 0;
  for (uint32_t block = 1; total < AMOUNT * count + node.currency.minimumFee(V11, count) * 2; ++block) {
    spent.push_back(node.largestCoinbaseOutputOfBlock(block));
    sources.push_back(spent.back().source);
    total += spent.back().amount;
  }
  std::vector<TransactionDestinationEntry> destinations(count, TransactionDestinationEntry(AMOUNT, node.minerAddress()));
  Transaction tx;
  Crypto::SecretKey txSecret;
  constructTransaction(node.minerAccount.getAccountKeys(), sources, destinations, {}, tx, 0, node.log, txSecret);
  std::vector<OwnedCommitment> owned(count);
  for (size_t i = 0; i < count; ++i) {
    Crypto::generate_keys(owned[i].keys.publicKey, owned[i].keys.secretKey);
    TransactionOutputCommitment output{};
    output.commitKey = owned[i].keys.publicKey;
    output.term = 0;
    tx.outputs[i].target = output;
  }
  node.signAgain(tx, spent);
  if (!node.blockWithTransactionsConnects({tx})) return {};
  std::vector<uint32_t> globalIndexes;
  node.chain().getTransactionOutputGlobalIndexes(getObjectHash(tx), globalIndexes);
  for (size_t i = 0; i < count; ++i) owned[i].globalIndex = globalIndexes[i];
  return owned;
}

// A signed transfer that moves a commitment to another key.
Transaction transferOf(TestNode& node, const OwnedCommitment& owned) {
  TransactionInputCommitmentTransfer input{};
  input.amount = AMOUNT;
  input.outputIndexes = {owned.globalIndex};
  Crypto::generate_key_image(owned.keys.publicKey, owned.keys.secretKey, input.keyImage);
  input.newTerm = 5;

  Transaction tx = boost::value_initialized<Transaction>();
  tx.version = TRANSACTION_VERSION_2;
  tx.inputs.push_back(input);
  KeyOutput payout;
  Crypto::SecretKey unused;
  Crypto::generate_keys(payout.key, unused);
  tx.outputs.push_back(TransactionOutput{AMOUNT - node.currency.minimumFee(V11, 1) * 10, payout});

  const Crypto::Hash prefixHash = getObjectHash(*static_cast<const TransactionPrefix*>(&tx));
  const std::vector<const Crypto::PublicKey*> ring = {&owned.keys.publicKey};
  tx.signatures.assign(1, std::vector<Crypto::Signature>(1));
  Crypto::generate_ring_signature(prefixHash, input.keyImage, ring, owned.keys.secretKey, 0, tx.signatures[0].data());
  return tx;
}

bool templateHolds(TestNode& node, const Transaction& tx) {
  const Block block = node.nextTemplate();
  return std::find(block.transactionHashes.begin(), block.transactionHashes.end(), getObjectHash(tx)) !=
         block.transactionHashes.end();
}

struct LockNode {
  TestNode node{V11_HEIGHT};
  LockNode() {
    node.currency.m_v10HeatwaveRefusalHeight = std::numeric_limits<uint32_t>::max();
  }
};

void testRefusedFromV11() {
  LockNode lock;
  TestNode& node = lock.node;
  TEST(node.ok);
  TEST(node.mineUpTo(30));
  const std::vector<OwnedCommitment> owned = fund(node, 4);
  TEST(owned.size() == 4);
  if (owned.size() != 4) return;

  TEST(node.chain().getBlockMajorVersionForHeight(node.height()) == V10);
  TEST_NAMED("a v10 block keeps its verdict", node.blockWithTransactionsConnects({transferOf(node, owned[0])}));
  TEST(!node.logHolds(REFUSAL));

  TEST(node.mineUpTo(V11_HEIGHT + 1));
  TEST(node.chain().getBlockMajorVersionForHeight(node.height()) == V11);
  const Transaction tx = transferOf(node, owned[1]);
  node.logText.str("");
  TEST_NAMED("block", !node.blockWithTransactionsConnects({tx}));
  TEST_NAMED("block says why", node.logHolds("carries a retired input or output type"));
  node.logText.str("");
  TEST_NAMED("pool", !node.poolAccepts(tx));
  TEST_NAMED("pool says why", node.logHolds(REFUSAL));
  node.logText.str("");
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, 0);
  TEST_NAMED("kept by block says why", node.logHolds(REFUSAL));
  TEST_NAMED("template", !templateHolds(node, tx));
  TEST_NAMED("output check at v10", node.chain().check_tx_outputs(tx, node.height(), V10));
  TEST_NAMED("output check at v11", !node.chain().check_tx_outputs(tx, node.height(), V11));
  TEST_NAMED("output check at v12", !node.chain().check_tx_outputs(tx, node.height(), V12));
  TEST_NAMED("type rule at v10", transactionRetiredTypesAllowedAt(tx, V10));
  TEST_NAMED("type rule at v11", !transactionRetiredTypesAllowedAt(tx, V11));
  TEST_NAMED("type rule at v12", !transactionRetiredTypesAllowedAt(tx, V12));

  // Old blocks still parse: the wire type is unchanged.
  const BinaryArray blob = toBinaryArray(tx);
  Transaction parsed;
  TEST(fromBinaryArray(parsed, blob));
  TEST(parsed.inputs.size() == 1 && parsed.inputs[0].type() == typeid(TransactionInputCommitmentTransfer));
  TEST(toBinaryArray(parsed) == blob);
}

void testOfferMessagesAreLeftUnhandled() {
  TestNode node(V11_HEIGHT);
  TEST(node.ok);
  System::Dispatcher dispatcher;
  CryptoNoteProtocolHandler handler(node.currency, dispatcher, *node.daemonCore, nullptr, node.log);
  CryptoNoteConnectionContext context;
  const std::vector<std::pair<int, BinaryArray>> messages = {
      {COMMAND_CD_OFFER::ID, LevinProtocol::encode(COMMAND_CD_OFFER::request{})},
      {COMMAND_CD_CANCEL::ID, LevinProtocol::encode(COMMAND_CD_CANCEL::request{})}};
  for (const auto& message : messages) {
    BinaryArray out;
    bool handled = true;
    TEST(handler.handleCommand(true, message.first, message.second, out, context, handled) == 0);
    TEST(!handled);
    TEST(out.empty());
    TEST(context.m_state != CryptoNoteConnectionContext::state_shutdown);
  }
}

}  // namespace

int main() {
  testRefusedFromV11();
  testOfferMessagesAreLeftUnhandled();
  printf("%d/%d passed\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
