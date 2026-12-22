#include <algorithm>
#include <cstring>
#include <new>
#include <iterator>
#include <set>

#include "CoreTestNode.h"
#include "../UnitTests/fixtures/Release11013OutputTags.h"

#include "Common/Varint.h"
#include "CryptoNoteCore/OutputTargets.h"
#include "Serialization/KVBinaryInputStreamSerializer.h"
#include "Serialization/KVBinaryOutputStreamSerializer.h"
#include "Serialization/SerializationTools.h"
#include "crypto/crypto.h"

namespace {

constexpr uint8_t NOTE_TAG = 0x8;
constexpr uint8_t COMMITMENT_TAG = 0x4;
constexpr uint8_t POISON = 0xA5;
constexpr size_t LEGACY_PROOF_BYTES = sizeof(Crypto::EllipticCurvePoint) + sizeof(Crypto::MembershipProof);
constexpr uint32_t ROOMY_V11_HEIGHT = 60;
constexpr const char* SEMANTIC_GATE_LOG_MARK = "Output type or scheme refused at block version";
constexpr const char* BLOCK_GATE_LOG_MARK = "carries an output type or scheme that block version";
constexpr const char* TEMPLATE_GATE_LOG_MARK = "no longer meets the output rules";

BinaryArray varintBytes(uint64_t value) {
  BinaryArray bytes;
  Tools::write_varint(std::back_inserter(bytes), value);
  return bytes;
}

void append(BinaryArray& to, const BinaryArray& from) { to.insert(to.end(), from.begin(), from.end()); }

Crypto::PublicKey freshKey() {
  Crypto::PublicKey key;
  Crypto::SecretKey secret;
  Crypto::generate_keys(key, secret);
  return key;
}

BinaryArray expectedNoteOutput(uint64_t amount, uint8_t scheme, const Crypto::PublicKey& key, uint32_t term) {
  BinaryArray bytes = varintBytes(amount);
  bytes.push_back(NOTE_TAG);
  bytes.push_back(scheme);
  bytes.insert(bytes.end(), key.data, key.data + sizeof(key.data));
  append(bytes, varintBytes(term));
  return bytes;
}

TransactionOutputNote noteOf(uint8_t scheme, const Crypto::PublicKey& key, uint32_t term) {
  TransactionOutputNote note;
  note.scheme = scheme;
  note.key = key;
  note.term = term;
  return note;
}

Transaction transactionWithOutput(const TransactionOutput& output) {
  Transaction tx = boost::value_initialized<Transaction>();
  tx.version = TRANSACTION_VERSION_2;
  KeyInput input;
  input.amount = output.amount;
  input.outputIndexes = {1};
  const Crypto::PublicKey imagePoint = freshKey();
  std::memcpy(&input.keyImage, &imagePoint, sizeof(input.keyImage));
  tx.inputs.push_back(input);
  tx.outputs.push_back(output);
  tx.signatures.assign(1, std::vector<Crypto::Signature>(1));
  return tx;
}

size_t offsetOf(const BinaryArray& blob, const BinaryArray& needle) {
  const auto at = std::search(blob.begin(), blob.end(), needle.begin(), needle.end());
  return at == blob.end() ? blob.size() : static_cast<size_t>(at - blob.begin());
}

const uint32_t SAMPLE_TERMS[] = {0, parameters::HEAT_TERM, parameters::DEPOSIT_TERM_LP,
                                 parameters::DEPOSIT_TERM_POOL_XFG, parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG};

void testNoteOutputIsExactlyTheFieldsTheBuilderSet() {
  for (uint32_t term : SAMPLE_TERMS) {
    const Crypto::PublicKey key = freshKey();
    TransactionOutput output;
    output.amount = 1230000;
    output.target = noteOf(Crypto::SIGNATURE_SCHEME_ED25519, key, term);
    const BinaryArray expected = expectedNoteOutput(output.amount, Crypto::SIGNATURE_SCHEME_ED25519, key, term);
    const BinaryArray actual = toBinaryArray(output);
    TEST_NAMED("note bytes", actual == expected);
    TEST_NAMED("note size", actual.size() == varintBytes(output.amount).size() + 1 + 1 + 32 + varintBytes(term).size());

    TransactionOutputCommitment legacy;
    legacy.commitKey = key;
    legacy.term = term;
    TransactionOutput legacyOutput;
    legacyOutput.amount = output.amount;
    legacyOutput.target = legacy;
    TEST_NAMED("287 bytes saved per note", toBinaryArray(legacyOutput).size() == actual.size() + 287);
  }
}

void testNoteOutputBuiltOverPoisonedMemoryHoldsNoPoison() {
  alignas(TransactionOutputNote) unsigned char noteMemory[sizeof(TransactionOutputNote)];
  std::memset(noteMemory, POISON, sizeof(noteMemory));
  TransactionOutputNote* note = new (noteMemory) TransactionOutputNote;
  note->key = freshKey();
  note->term = parameters::HEAT_TERM;
  TEST(note->scheme == Crypto::SIGNATURE_SCHEME_ED25519);
  TransactionOutput output;
  output.amount = 5;
  output.target = *note;
  TEST(toBinaryArray(output) == expectedNoteOutput(5, Crypto::SIGNATURE_SCHEME_ED25519, note->key, parameters::HEAT_TERM));

  alignas(TransactionOutputCommitment) unsigned char legacyMemory[sizeof(TransactionOutputCommitment)];
  std::memset(legacyMemory, POISON, sizeof(legacyMemory));
  TransactionOutputCommitment* legacy = new (legacyMemory) TransactionOutputCommitment;
  const unsigned char* proofBytes = reinterpret_cast<const unsigned char*>(&legacy->amountCommitment);
  size_t nonzero = 0;
  for (size_t i = 0; i < sizeof(legacy->amountCommitment); ++i) nonzero += proofBytes[i] != 0;
  const unsigned char* membership = reinterpret_cast<const unsigned char*>(&legacy->amountProof);
  for (size_t i = 0; i < sizeof(legacy->amountProof); ++i) nonzero += membership[i] != 0;
  TEST(nonzero == 0);
  TEST(legacy->term == 0);
  TEST(sizeof(legacy->amountCommitment) + sizeof(legacy->amountProof) == LEGACY_PROOF_BYTES);
}

void testNoteTransactionRoundTrips() {
  for (uint32_t term : SAMPLE_TERMS) {
    TransactionOutput output;
    output.amount = 77000;
    output.target = noteOf(Crypto::SIGNATURE_SCHEME_ED25519, freshKey(), term);
    const Transaction tx = transactionWithOutput(output);
    const BinaryArray blob = toBinaryArray(tx);
    Transaction parsed;
    TEST_NAMED("binary parse", fromBinaryArray(parsed, blob));
    TEST_NAMED("binary re-serialization", toBinaryArray(parsed) == blob);
    const auto original = termKeyOutputOf(tx.outputs[0].target);
    const auto decoded = termKeyOutputOf(parsed.outputs[0].target);
    TEST_NAMED("fields", original && decoded && original->scheme == decoded->scheme && original->key == decoded->key &&
                             original->term == decoded->term);
    TEST_NAMED("variant", parsed.outputs[0].target.type() == typeid(TransactionOutputNote));

    Transaction fromJson;
    loadFromJsonValue(fromJson, storeToJsonValue(tx));
    TEST_NAMED("json round trip", toBinaryArray(fromJson) == blob);

    TransactionOutput outputFromKv;
    TEST_NAMED("kv parse", loadFromBinaryKeyValue(outputFromKv, storeToBinaryKeyValue(tx.outputs[0])));
    TEST_NAMED("kv round trip", toBinaryArray(outputFromKv) == toBinaryArray(tx.outputs[0]));
  }
}

void testStrictParsing() {
  const Crypto::PublicKey key = freshKey();
  TransactionOutput output;
  output.amount = 9000;
  output.target = noteOf(Crypto::SIGNATURE_SCHEME_ED25519, key, parameters::DEPOSIT_TERM_LP);
  const BinaryArray blob = toBinaryArray(transactionWithOutput(output));
  const BinaryArray outputBytes = expectedNoteOutput(output.amount, Crypto::SIGNATURE_SCHEME_ED25519, key,
                                                     parameters::DEPOSIT_TERM_LP);
  const size_t outputAt = offsetOf(blob, outputBytes);
  TEST(outputAt < blob.size());
  const size_t tagAt = outputAt + varintBytes(output.amount).size();
  const size_t schemeAt = tagAt + 1;
  TEST(blob[tagAt] == NOTE_TAG && blob[schemeAt] == Crypto::SIGNATURE_SCHEME_ED25519);

  Transaction parsed;
  TEST(fromBinaryArray(parsed, blob));

  for (size_t length = 0; length < blob.size(); ++length) {
    Transaction truncated;
    TEST_NAMED("truncated", !fromBinaryArray(truncated, BinaryArray(blob.begin(), blob.begin() + length)));
  }
  for (uint8_t extra : {0x00, 0x01, 0xff}) {
    BinaryArray trailing = blob;
    trailing.push_back(extra);
    Transaction rejected;
    TEST_NAMED("trailing byte", !fromBinaryArray(rejected, trailing));
  }
  for (uint32_t scheme = 0; scheme < 256; ++scheme) {
    if (scheme == Crypto::SIGNATURE_SCHEME_ED25519) continue;
    BinaryArray patched = blob;
    patched[schemeAt] = static_cast<uint8_t>(scheme);
    Transaction rejected;
    TEST_NAMED("unknown scheme", !fromBinaryArray(rejected, patched));
  }
  for (uint8_t tag : {0x00, 0x01, 0x09, 0x0a, 0x7f, 0xff}) {
    BinaryArray patched = blob;
    patched[tagAt] = tag;
    Transaction rejected;
    TEST_NAMED("wrong tag", !fromBinaryArray(rejected, patched));
  }
  BinaryArray asLegacy = blob;
  asLegacy[tagAt] = COMMITMENT_TAG;
  Transaction rejectedLegacy;
  TEST(!fromBinaryArray(rejectedLegacy, asLegacy));
}

void testOutputTagsAgreeWithRelease11013() {
  const std::vector<std::pair<uint8_t, TransactionOutputTarget>> alternatives = {
      {0x2, KeyOutput{}},
      {0x3, MultisignatureOutput{}},
      {0x4, TransactionOutputCommitment{}},
      {0x5, TransactionOutputUnified{}},
      {0x6, TransactionOutputOrder{}},
      {0x7, TransactionOutputSwapEscrow{}},
      {0x8, TransactionOutputNote{}},
  };
  std::set<uint8_t> introducedAfterRelease;
  for (const auto& alternative : alternatives) {
    TransactionOutput output;
    output.amount = 1;
    output.target = alternative.second;
    const uint8_t tagByte = toBinaryArray(output)[1];
    TEST(tagByte == alternative.first);
    if (!Release11013::outputTagParses(tagByte)) introducedAfterRelease.insert(tagByte);
  }
  TEST((introducedAfterRelease == std::set<uint8_t>{0x7, 0x8}));
  for (uint32_t tag = 0; tag < 256; ++tag) {
    const bool released = Release11013::outputTagParses(static_cast<uint8_t>(tag));
    TEST(released == (tag >= 0x2 && tag <= 0x6));
  }
}

void testUnknownSchemeNeverPassesInMemory() {
  for (uint32_t scheme : {0u, 2u, 255u}) {
    TransactionOutput output;
    output.amount = 5;
    output.target = noteOf(static_cast<uint8_t>(scheme), freshKey(), parameters::HEAT_TERM);
    const Transaction tx = transactionWithOutput(output);
    std::string error;
    TEST_NAMED("syntax", !check_outs_valid(tx, &error, 1, 100));
    TEST_NAMED("syntax message", error.find("unknown signature scheme") != std::string::npos);
    TEST_NAMED("v11 rule", !transactionTermKeyOutputsAllowedAt(tx, BLOCK_MAJOR_VERSION_11));
    TEST_NAMED("v10 rule", !transactionTermKeyOutputsAllowedAt(tx, BLOCK_MAJOR_VERSION_10));
    Transaction reparsed;
    TEST_NAMED("wire carries the byte but parsing refuses it", !fromBinaryArray(reparsed, toBinaryArray(tx)));
  }
  TransactionOutput known;
  known.amount = 5;
  known.target = noteOf(Crypto::SIGNATURE_SCHEME_ED25519, freshKey(), parameters::HEAT_TERM);
  const Transaction tx = transactionWithOutput(known);
  std::string error;
  TEST(check_outs_valid(tx, &error, 1, 100));
  TEST(transactionTermKeyOutputsAllowedAt(tx, BLOCK_MAJOR_VERSION_11));
  TEST(!transactionTermKeyOutputsAllowedAt(tx, BLOCK_MAJOR_VERSION_10));
}

void testVersionRuleSeparatesTheTwoTags() {
  const Crypto::PublicKey key = freshKey();
  TransactionOutput note;
  note.amount = 5;
  note.target = noteOf(Crypto::SIGNATURE_SCHEME_ED25519, key, 0);
  TransactionOutputCommitment legacyTarget;
  legacyTarget.commitKey = key;
  TransactionOutput legacy;
  legacy.amount = 5;
  legacy.target = legacyTarget;
  const Transaction noteTx = transactionWithOutput(note);
  const Transaction legacyTx = transactionWithOutput(legacy);
  for (uint8_t version = BLOCK_MAJOR_VERSION_1; version < BLOCK_MAJOR_VERSION_11; ++version) {
    TEST_NAMED("note below v11", !transactionTermKeyOutputsAllowedAt(noteTx, version));
    TEST_NAMED("legacy below v11", transactionTermKeyOutputsAllowedAt(legacyTx, version));
  }
  for (uint8_t version = BLOCK_MAJOR_VERSION_11; version <= BLOCK_MAJOR_VERSION_13; ++version) {
    TEST_NAMED("note from v11", transactionTermKeyOutputsAllowedAt(noteTx, version));
    TEST_NAMED("legacy from v11", !transactionTermKeyOutputsAllowedAt(legacyTx, version));
  }
  TEST(termKeyOutputOf(note.target) && termKeyOutputOf(legacy.target));
  TEST(termKeyOutputOf(note.target)->key == termKeyOutputOf(legacy.target)->key);
  TEST(!termKeyOutputOf(TransactionOutputTarget(KeyOutput{})));
}

enum class TermOutputKind { Note, Legacy };

Transaction spendPayingTermOutput(TestNode& node, const SpendableOutput& source, uint8_t blockVersion,
                                  TermOutputKind kind, uint8_t scheme = Crypto::SIGNATURE_SCHEME_ED25519) {
  Transaction tx = node.signedNoteSpend(source, blockVersion);
  tx.version = TRANSACTION_VERSION_2;
  const Crypto::PublicKey key = freshKey();
  if (kind == TermOutputKind::Note) {
    tx.outputs[0].target = noteOf(scheme, key, parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG);
  } else {
    TransactionOutputCommitment legacy;
    legacy.commitKey = key;
    legacy.term = parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG;
    tx.outputs[0].target = legacy;
  }
  node.signAgain(tx, source);
  return tx;
}

size_t occurrences(TestNode& node, const std::string& text) {
  const std::string log = node.logText.str();
  size_t count = 0;
  for (size_t at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) ++count;
  return count;
}

bool keptByBlockAccepts(TestNode& node, const Transaction& tx, uint8_t containingMajor) {
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  return node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, containingMajor) &&
         !tvc.m_verification_failed;
}

bool blockCarrying(TestNode& node, const std::vector<Transaction>& transactions, Block& block) {
  block = node.nextTemplate();
  block.transactionHashes.clear();
  for (const Transaction& tx : transactions) block.transactionHashes.push_back(getObjectHash(tx));
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  const uint32_t blockHeight = node.height();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  return node.chain().pushBlock(block, transactions, get_block_hash(block), bvc, blockHeight) &&
         bvc.m_added_to_main_chain;
}

bool templateIncludes(TestNode& node, const Transaction& tx, uint8_t containingMajor) {
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  if (!node.daemonCore->m_mempool.add_tx(tx, tvc, true, node.height(), containingMajor)) return false;
  const Block templated = node.nextTemplate();
  const Crypto::Hash hash = getObjectHash(tx);
  const bool included = std::find(templated.transactionHashes.begin(), templated.transactionHashes.end(), hash) !=
                        templated.transactionHashes.end();
  Transaction removed;
  size_t blobSize = 0;
  uint64_t fee = 0;
  node.daemonCore->m_mempool.take_tx(hash, removed, blobSize, fee);
  return included;
}

void testNotesAreAcceptedAtV11InPoolTemplateAndBlock() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height + 2));
  TEST(node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);

  const Transaction tx = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_11, TermOutputKind::Note);
  TEST(templateIncludes(node, tx, BLOCK_MAJOR_VERSION_11));
  TEST(node.chain().outputsValidForBlock(tx, node.height(), BLOCK_MAJOR_VERSION_11));
  TEST(node.poolAccepts(tx));
  TEST(node.mineNext());
  TEST(node.chain().haveTransaction(getObjectHash(tx)));
}

void testLegacyCommitmentIsRefusedAtV11InPoolTemplateAndBlock() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height + 2));
  TEST(node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  const Transaction tx = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_11, TermOutputKind::Legacy);

  size_t semanticHits = occurrences(node, SEMANTIC_GATE_LOG_MARK);
  tx_verification_context poolVerdict = boost::value_initialized<tx_verification_context>();
  TEST(!node.daemonCore->handle_incoming_tx(toBinaryArray(tx), poolVerdict, false, 0));
  TEST(poolVerdict.m_verification_failed && !poolVerdict.m_added_to_pool);
  TEST(occurrences(node, SEMANTIC_GATE_LOG_MARK) == semanticHits + 1);

  semanticHits = occurrences(node, SEMANTIC_GATE_LOG_MARK);
  TEST(!keptByBlockAccepts(node, tx, BLOCK_MAJOR_VERSION_11));
  TEST(occurrences(node, SEMANTIC_GATE_LOG_MARK) == semanticHits + 1);
  TEST(node.daemonCore->m_mempool.get_transactions_count() == 0);

  const size_t templateHits = occurrences(node, TEMPLATE_GATE_LOG_MARK);
  TEST(!templateIncludes(node, tx, BLOCK_MAJOR_VERSION_11));
  TEST(occurrences(node, TEMPLATE_GATE_LOG_MARK) == templateHits + 1);

  const size_t blockHits = occurrences(node, BLOCK_GATE_LOG_MARK);
  const uint32_t heightBefore = node.height();
  Block rejected;
  TEST(!blockCarrying(node, {tx}, rejected));
  TEST(occurrences(node, BLOCK_GATE_LOG_MARK) == blockHits + 1);
  TEST(node.height() == heightBefore);
}

void testNotesAreRefusedBelowV11InPoolTemplateAndBlock() {
  TestNode node(ROOMY_V11_HEIGHT);
  TEST(node.ok);
  TEST(node.mineUpTo(FIRST_V10_HEIGHT + 12));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  const Transaction tx = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_10, TermOutputKind::Note);

  size_t semanticHits = occurrences(node, SEMANTIC_GATE_LOG_MARK);
  tx_verification_context poolVerdict = boost::value_initialized<tx_verification_context>();
  TEST(!node.daemonCore->handle_incoming_tx(toBinaryArray(tx), poolVerdict, false, 0));
  TEST(poolVerdict.m_verification_failed && !poolVerdict.m_added_to_pool);
  TEST(occurrences(node, SEMANTIC_GATE_LOG_MARK) == semanticHits + 1);

  semanticHits = occurrences(node, SEMANTIC_GATE_LOG_MARK);
  TEST(!keptByBlockAccepts(node, tx, BLOCK_MAJOR_VERSION_10));
  TEST(occurrences(node, SEMANTIC_GATE_LOG_MARK) == semanticHits + 1);
  TEST(node.daemonCore->m_mempool.get_transactions_count() == 0);

  const size_t templateHits = occurrences(node, TEMPLATE_GATE_LOG_MARK);
  TEST(!templateIncludes(node, tx, BLOCK_MAJOR_VERSION_10));
  TEST(occurrences(node, TEMPLATE_GATE_LOG_MARK) == templateHits + 1);

  const size_t blockHits = occurrences(node, BLOCK_GATE_LOG_MARK);
  const uint32_t heightBefore = node.height();
  Block rejected;
  TEST(!blockCarrying(node, {tx}, rejected));
  TEST(occurrences(node, BLOCK_GATE_LOG_MARK) == blockHits + 1);
  TEST(node.height() == heightBefore);
}

void testNotesAreRefusedInTheLastBlockBeforeV11AndAcceptedInTheFirstV11Block() {
  TestNode node(ROOMY_V11_HEIGHT);
  TEST(node.ok);
  TEST(node.mineUpTo(ROOMY_V11_HEIGHT - 2));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  const Transaction belowV11 = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_10, TermOutputKind::Note);
  const size_t semanticHits = occurrences(node, SEMANTIC_GATE_LOG_MARK);
  TEST(!node.poolAccepts(belowV11));
  TEST(occurrences(node, SEMANTIC_GATE_LOG_MARK) == semanticHits + 1);

  TEST(node.mineUpTo(ROOMY_V11_HEIGHT + 2));
  TEST(node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);
  const Transaction atV11 = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_11, TermOutputKind::Note);
  TEST(node.poolAccepts(atV11));
  TEST(node.mineNext());
  TEST(node.chain().haveTransaction(getObjectHash(atV11)));
}

void testUnknownSchemeIsRefusedAtV11ByTheLayersBelowParsing() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height + 2));
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  for (uint32_t scheme : {0u, 2u, 255u}) {
    const Transaction tx = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_11, TermOutputKind::Note,
                                                 static_cast<uint8_t>(scheme));
    tx_verification_context parseVerdict = boost::value_initialized<tx_verification_context>();
    TEST_NAMED("pool parse", !node.daemonCore->handle_incoming_tx(toBinaryArray(tx), parseVerdict, false, 0));
    TEST_NAMED("pool parse verdict", parseVerdict.m_verification_failed && !parseVerdict.m_added_to_pool);

    uint32_t height = node.height();
    TEST_NAMED("semantic", !node.daemonCore->check_tx_semantic(tx, false, height, BLOCK_MAJOR_VERSION_11));
    TEST_NAMED("shared output rule", !node.chain().outputsValidForBlock(tx, height, BLOCK_MAJOR_VERSION_11));
    TEST_NAMED("template", !templateIncludes(node, tx, BLOCK_MAJOR_VERSION_11));
    Block rejected;
    const uint32_t heightBefore = node.height();
    TEST_NAMED("block", !blockCarrying(node, {tx}, rejected));
    TEST_NAMED("block height", node.height() == heightBefore);
  }
}

constexpr const char* INVALID_OUTPUT_TYPE_LOG_MARK = "Output with invalid type";
constexpr const char* UNSUPPORTED_INPUT_LOG_MARK = "contains input of unsupported type";

template <class Target>
void checkOutputTypeIsRefusedAtV11(const char* label, const Target& target) {
  TestNode node;
  TEST_NAMED(label, node.ok);
  TEST_NAMED(label, node.mineUpTo(node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2));
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction tx = node.signedNoteSpend(source, BLOCK_MAJOR_VERSION_11);
  tx.version = TRANSACTION_VERSION_2;
  tx.outputs[0].target = target;
  node.signAgain(tx, source);

  const size_t marks = occurrences(node, INVALID_OUTPUT_TYPE_LOG_MARK);
  tx_verification_context poolVerdict = boost::value_initialized<tx_verification_context>();
  TEST_NAMED(label, !node.daemonCore->handle_incoming_tx(toBinaryArray(tx), poolVerdict, false, 0));
  TEST_NAMED(label, poolVerdict.m_verification_failed && !poolVerdict.m_added_to_pool);
  TEST_NAMED(label, occurrences(node, INVALID_OUTPUT_TYPE_LOG_MARK) == marks + 1);
  TEST_NAMED(label, !keptByBlockAccepts(node, tx, BLOCK_MAJOR_VERSION_11));
  TEST_NAMED(label, occurrences(node, INVALID_OUTPUT_TYPE_LOG_MARK) == marks + 2);
  TEST_NAMED(label, node.daemonCore->m_mempool.get_transactions_count() == 0);
  TEST_NAMED(label, !templateIncludes(node, tx, BLOCK_MAJOR_VERSION_11));
  const uint32_t heightBefore = node.height();
  Block rejected;
  TEST_NAMED(label, !blockCarrying(node, {tx}, rejected));
  TEST_NAMED(label, node.height() == heightBefore);
}

void testUnifiedAndOrderOutputsAreRefusedAtV11() {
  checkOutputTypeIsRefusedAtV11("output tag 0x5", TransactionOutputUnified{});
  checkOutputTypeIsRefusedAtV11("output tag 0x6", TransactionOutputOrder{});
}

void testUnifiedInputIsRefusedAtV11() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2));
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction tx = node.signedNoteSpend(source, BLOCK_MAJOR_VERSION_11);
  tx.version = TRANSACTION_VERSION_2;
  TransactionInputUnified unified;
  unified.outputIndexes = {source.source.outputs[0].first};
  std::memcpy(&unified.keyImage, &boost::get<KeyInput>(tx.inputs[0]).keyImage, sizeof(unified.keyImage));
  tx.inputs[0] = unified;
  tx.signatures[0].assign(1, Crypto::Signature{});

  tx_verification_context poolVerdict = boost::value_initialized<tx_verification_context>();
  TEST(!node.daemonCore->handle_incoming_tx(toBinaryArray(tx), poolVerdict, false, 0));
  TEST(poolVerdict.m_verification_failed && !poolVerdict.m_added_to_pool);

  size_t marks = occurrences(node, UNSUPPORTED_INPUT_LOG_MARK);
  TEST(!templateIncludes(node, tx, BLOCK_MAJOR_VERSION_11));
  TEST(occurrences(node, UNSUPPORTED_INPUT_LOG_MARK) > marks);

  marks = occurrences(node, UNSUPPORTED_INPUT_LOG_MARK);
  const uint32_t heightBefore = node.height();
  Block rejected;
  TEST(!blockCarrying(node, {tx}, rejected));
  TEST(occurrences(node, UNSUPPORTED_INPUT_LOG_MARK) > marks);
  TEST(node.height() == heightBefore);
}

std::string indexFingerprint(TestNode& node) {
  Blockchain& chain = node.chain();
  std::ostringstream out;
  std::map<uint64_t, std::vector<std::string>> byAmount;
  for (const auto& entry : chain.m_indexManager.commitmentOutputs().data()) {
    for (const auto& ref : entry.second) {
      byAmount[entry.first].push_back(Common::podToHex(ref.commitKey) + ":" + std::to_string(ref.term) + ":" +
                                      std::to_string(ref.transactionIndex.block));
    }
  }
  for (const auto& entry : byAmount) {
    out << entry.first << '[';
    for (const std::string& ref : entry.second) out << ref << ',';
    out << ']';
  }
  out << "cd=" << chain.m_totalCdLocked << " poolXfg=" << chain.m_poolLockedXfg
      << " poolHeat=" << chain.m_poolLockedHeat << " digm=" << chain.m_digmSupply
      << " onDeposit=" << chain.m_heatOnDeposit << " expiry=" << chain.m_cdExpiryByEpoch.size()
      << " height=" << chain.getCurrentBlockchainHeight();
  return out.str();
}

void popTip(TestNode& node) {
  const Crypto::Hash tip = node.chain().getTailId();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  node.chain().popBlock(tip);
}

constexpr const char* RETIRED_SEMANTIC_LOG_MARK = "Retired input or output type refused at block version";
constexpr const char* RETIRED_CHAIN_LOG_MARK = "carries a retired input or output type";

void expectRetiredTypeRefusedOnEveryPath(TestNode& node, const char* label, const Transaction& tx) {
  const size_t semantic = occurrences(node, RETIRED_SEMANTIC_LOG_MARK);
  tx_verification_context poolVerdict = boost::value_initialized<tx_verification_context>();
  TEST_NAMED(label, !node.daemonCore->handle_incoming_tx(toBinaryArray(tx), poolVerdict, false, 0));
  TEST_NAMED(label, poolVerdict.m_verification_failed && !poolVerdict.m_added_to_pool);
  TEST_NAMED(label, occurrences(node, RETIRED_SEMANTIC_LOG_MARK) == semantic + 1);
  TEST_NAMED(label, !keptByBlockAccepts(node, tx, BLOCK_MAJOR_VERSION_11));
  TEST_NAMED(label, occurrences(node, RETIRED_SEMANTIC_LOG_MARK) == semantic + 2);
  TEST_NAMED(label, node.daemonCore->m_mempool.get_transactions_count() == 0);

  TEST_NAMED(label, !templateIncludes(node, tx, BLOCK_MAJOR_VERSION_11));
  const size_t chainMarks = occurrences(node, RETIRED_CHAIN_LOG_MARK);
  TEST_NAMED(label, !node.chain().outputsValidForBlock(tx, node.height(), BLOCK_MAJOR_VERSION_11));
  TEST_NAMED(label, occurrences(node, RETIRED_CHAIN_LOG_MARK) == chainMarks + 1);
  const uint32_t heightBefore = node.height();
  Block rejected;
  TEST_NAMED(label, !blockCarrying(node, {tx}, rejected));
  TEST_NAMED(label, node.height() == heightBefore);
}

void testSwapEscrowOutputAndInputAreRefusedAtV11() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2));
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);

  Transaction escrowOutput = node.signedNoteSpend(source, BLOCK_MAJOR_VERSION_11);
  escrowOutput.version = TRANSACTION_VERSION_2;
  TransactionOutputSwapEscrow escrow;
  escrow.claimKey = freshKey();
  escrow.refundKey = freshKey();
  escrow.adaptorPoint = freshKey();
  escrow.refundTimeout = node.height() + 100;
  escrowOutput.outputs[0].target = escrow;
  node.signAgain(escrowOutput, source);
  expectRetiredTypeRefusedOnEveryPath(node, "output tag 0x7", escrowOutput);

  Transaction escrowInput = node.signedNoteSpend(source, BLOCK_MAJOR_VERSION_11);
  escrowInput.version = TRANSACTION_VERSION_2;
  TransactionInputSwapEscrow spend;
  spend.amount = boost::get<KeyInput>(escrowInput.inputs[0]).amount;
  spend.escrowTxId = Crypto::Hash{};
  spend.escrowOutputIndex = 0;
  spend.mode = 0;
  spend.keyImage = boost::get<KeyInput>(escrowInput.inputs[0]).keyImage;
  escrowInput.inputs[0] = spend;
  escrowInput.signatures[0].assign(1, Crypto::Signature{});
  expectRetiredTypeRefusedOnEveryPath(node, "input tag 0x6", escrowInput);
}

void testRetiredTypeRuleEndsAtV11() {
  Transaction withOutput = boost::value_initialized<Transaction>();
  TransactionOutput output;
  output.amount = 1;
  Transaction withInput = boost::value_initialized<Transaction>();
  const TransactionOutputTarget retiredOutputs[] = {TransactionOutputUnified{}, TransactionOutputOrder{},
                                                    TransactionOutputSwapEscrow{}};
  const TransactionInput retiredInputs[] = {TransactionInputUnified{}, TransactionInputSwapEscrow{}};
  for (const TransactionOutputTarget& target : retiredOutputs) {
    output.target = target;
    withOutput.outputs = {output};
    for (uint8_t version = BLOCK_MAJOR_VERSION_1; version < BLOCK_MAJOR_VERSION_11; ++version) {
      TEST_NAMED("retired output below v11", transactionRetiredTypesAllowedAt(withOutput, version));
    }
    for (uint8_t version = BLOCK_MAJOR_VERSION_11; version <= BLOCK_MAJOR_VERSION_13; ++version) {
      TEST_NAMED("retired output from v11", !transactionRetiredTypesAllowedAt(withOutput, version));
    }
  }
  for (const TransactionInput& input : retiredInputs) {
    withInput.inputs = {input};
    TEST(transactionRetiredTypesAllowedAt(withInput, BLOCK_MAJOR_VERSION_10));
    TEST(!transactionRetiredTypesAllowedAt(withInput, BLOCK_MAJOR_VERSION_11));
  }
  Transaction ordinary = boost::value_initialized<Transaction>();
  ordinary.inputs = {KeyInput{}};
  output.target = KeyOutput{};
  ordinary.outputs = {output};
  TEST(transactionRetiredTypesAllowedAt(ordinary, BLOCK_MAJOR_VERSION_11));
}

constexpr uint32_t COINBASE_REFUSAL_HEIGHT = 50;
constexpr uint32_t COINBASE_PARENT_HEIGHT = 40;
constexpr const char* COINBASE_GATE_LOG_MARK = "miner transaction carries an output type or scheme";

void retagMergeMining(Block& block) {
  block.parentBlock.baseTransaction.extra.clear();
  TransactionExtraMergeMiningTag tag = boost::value_initialized<TransactionExtraMergeMiningTag>();
  get_aux_block_header_hash(block, tag.merkleRoot);
  appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag);
}

void offerBlock(TestNode& node, Block& block) {
  retagMergeMining(block);
  node.submitBlock(block);
}

Block withCoinbaseOutput(Block block, const TransactionOutputTarget& target) {
  block.baseTransaction.version = TRANSACTION_VERSION_2;
  block.baseTransaction.outputs.back().target = target;
  return block;
}

void testCoinbaseFollowsTheOutputRuleOnTheMainAndAlternativePaths() {
  const TransactionOutputNote note = noteOf(Crypto::SIGNATURE_SCHEME_ED25519, freshKey(), parameters::HEAT_TERM);
  TransactionOutputSwapEscrow escrow;
  escrow.claimKey = freshKey();
  escrow.refundKey = freshKey();
  escrow.adaptorPoint = freshKey();
  escrow.refundTimeout = 500;
  TransactionOutputCommitment legacy;
  legacy.commitKey = freshKey();
  legacy.term = parameters::HEAT_TERM;
  const std::pair<const char*, TransactionOutputTarget> refused[] = {{"coinbase 0x8", note},
                                                                     {"coinbase 0x7", escrow}};
  const std::pair<const char*, TransactionOutputTarget> accepted[] = {{"coinbase 0x2", KeyOutput{freshKey()}},
                                                                      {"coinbase 0x4", legacy}};
  for (const auto& entry : accepted) {
    TestNode node(ROOMY_V11_HEIGHT);
    node.currency.m_v10HeatwaveRefusalHeight = COINBASE_REFUSAL_HEIGHT;
    TEST_NAMED(entry.first, node.ok && node.mineUpTo(COINBASE_PARENT_HEIGHT));
    Block block = withCoinbaseOutput(node.nextTemplate(), entry.second);
    offerBlock(node, block);
    TEST_NAMED(entry.first, node.chain().getTailId() == get_block_hash(block));
  }
  for (const auto& entry : refused) {
    TestNode node(ROOMY_V11_HEIGHT);
    node.currency.m_v10HeatwaveRefusalHeight = COINBASE_REFUSAL_HEIGHT;
    TEST_NAMED(entry.first, node.ok && node.mineUpTo(COINBASE_PARENT_HEIGHT));
    const Block honest = node.nextTemplate();
    TEST_NAMED(entry.first, honest.majorVersion == BLOCK_MAJOR_VERSION_10);

    size_t marks = occurrences(node, COINBASE_GATE_LOG_MARK);
    Block onTip = withCoinbaseOutput(honest, entry.second);
    offerBlock(node, onTip);
    TEST_NAMED(entry.first, !node.chain().haveBlock(get_block_hash(onTip)));
    TEST_NAMED(entry.first, occurrences(node, COINBASE_GATE_LOG_MARK) == marks + 1);

    Block tip = honest;
    offerBlock(node, tip);
    Block sibling = honest;
    sibling.timestamp += 1;
    offerBlock(node, sibling);
    TEST_NAMED(entry.first, node.chain().haveBlock(get_block_hash(sibling)));

    marks = occurrences(node, COINBASE_GATE_LOG_MARK);
    Block alternative = withCoinbaseOutput(honest, entry.second);
    alternative.timestamp += 2;
    offerBlock(node, alternative);
    TEST_NAMED(entry.first, !node.chain().haveBlock(get_block_hash(alternative)));
    TEST_NAMED(entry.first, occurrences(node, COINBASE_GATE_LOG_MARK) == marks + 1);

    Block child = node.nextTemplate();
    child.previousBlockHash = get_block_hash(alternative);
    offerBlock(node, child);
    TEST_NAMED(entry.first, !node.chain().haveBlock(get_block_hash(child)));
    TEST_NAMED(entry.first, node.chain().getTailId() == get_block_hash(tip));
  }
}

void testPoppingABlockWithNoteOutputsRestoresTheIndexes() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height + 2));
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  const Transaction tx = spendPayingTermOutput(node, source, BLOCK_MAJOR_VERSION_11, TermOutputKind::Note);

  const std::string before = indexFingerprint(node);
  Block mined;
  TEST(blockCarrying(node, {tx}, mined));
  const std::string during = indexFingerprint(node);
  TEST(during != before);
  TEST(node.chain().haveTransaction(getObjectHash(tx)));
  const auto noteKey = termKeyOutputOf(tx.outputs[0].target)->key;
  TEST(during.find(Common::podToHex(noteKey)) != std::string::npos);

  popTip(node);
  TEST(indexFingerprint(node) == before);
  TEST(!node.chain().haveTransaction(getObjectHash(tx)));

  Block again;
  TEST(blockCarrying(node, {tx}, again));
  popTip(node);
  TEST(indexFingerprint(node) == before);
}

}  // namespace

int main() {
  testNoteOutputIsExactlyTheFieldsTheBuilderSet();
  testNoteOutputBuiltOverPoisonedMemoryHoldsNoPoison();
  testNoteTransactionRoundTrips();
  testStrictParsing();
  testOutputTagsAgreeWithRelease11013();
  testUnknownSchemeNeverPassesInMemory();
  testVersionRuleSeparatesTheTwoTags();
  testNotesAreAcceptedAtV11InPoolTemplateAndBlock();
  testLegacyCommitmentIsRefusedAtV11InPoolTemplateAndBlock();
  testNotesAreRefusedBelowV11InPoolTemplateAndBlock();
  testNotesAreRefusedInTheLastBlockBeforeV11AndAcceptedInTheFirstV11Block();
  testUnknownSchemeIsRefusedAtV11ByTheLayersBelowParsing();
  testUnifiedAndOrderOutputsAreRefusedAtV11();
  testUnifiedInputIsRefusedAtV11();
  testSwapEscrowOutputAndInputAreRefusedAtV11();
  testRetiredTypeRuleEndsAtV11();
  testCoinbaseFollowsTheOutputRuleOnTheMainAndAlternativePaths();
  testPoppingABlockWithNoteOutputsRestoresTheIndexes();
  fprintf(stderr, "=== Note output tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
