#include <any>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <boost/utility/value_init.hpp>

#define private public
#include "CryptoNoteCore/Blockchain.h"
#include "CryptoNoteCore/Core.h"
#undef private

#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/Checkpoints.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CoreConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/HeatwaveRefusal.h"
#include "CryptoNoteCore/Miner.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "Logging/LoggerGroup.h"
#include "Logging/StreamLogger.h"
#include "../UniqueScratchDirectory.h"

using namespace CryptoNote;

static int tests_run = 0;
static int tests_passed = 0;

#define TEST(cond) do { \
  tests_run++; \
  if (!(cond)) { \
    fprintf(stderr, "FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
  } else { \
    tests_passed++; \
  } \
} while (0)

#define TEST_NAMED(label, cond) do { \
  tests_run++; \
  if (!(cond)) { \
    fprintf(stderr, "FAIL: [%s] %s (%s:%d)\n", label, #cond, __FILE__, __LINE__); \
  } else { \
    tests_passed++; \
  } \
} while (0)

namespace {

constexpr uint32_t CHECKPOINT_ZONE_HEIGHT = 100000;
constexpr uint32_t FIRST_V10_HEIGHT = 28;
constexpr uint32_t TESTNET_REFUSAL_HEIGHT = 28;

struct SpendableOutput {
  TransactionSourceEntry source;
  uint64_t amount;
};

constexpr const char* REFUSAL_LOG_MARK = "refused below v11";

struct TestNode {
  Logging::LoggerGroup log;
  std::ostringstream logText;
  Logging::StreamLogger logSink{logText, Logging::DEBUGGING};
  Currency currency;
  std::filesystem::path dir;
  std::unique_ptr<core> daemonCore;
  AccountBase minerAccount;
  uint64_t blockClock = static_cast<uint64_t>(std::time(nullptr)) - 24 * 60 * 60;
  bool ok = false;

  bool keepDirectory = false;

  static Currency makeCurrency(Logging::LoggerGroup& group, uint32_t v11Height) {
    Currency built = CurrencyBuilder(group).testnet(true).currency();
    if (v11Height != 0) {
      built.m_upgradeHeightV11 = v11Height;
      built.m_upgradeHeightV12 = v11Height + 150;
    }
    return built;
  }

  explicit TestNode(uint32_t v11Height = 0, const std::filesystem::path& existingDir = {}, bool loadExisting = false)
      : currency((log.addLogger(logSink), makeCurrency(log, v11Height))) {
    if (existingDir.empty()) {
      dir = uniqueScratchDirectory("fuego_heatwave_refusal_");
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    } else {
      dir = existingDir;
    }
    std::filesystem::create_directories(dir);
    minerAccount.generate();
    daemonCore.reset(new core(currency, nullptr, log, false, false));
    Checkpoints checkpoints(log, &currency);
    checkpoints.add_checkpoint(CHECKPOINT_ZONE_HEIGHT, std::string(64, 'a'));
    daemonCore->set_checkpoints(std::move(checkpoints));
    CoreConfig coreConfig;
    coreConfig.configFolder = dir.string();
    MinerConfig minerConfig;
    ok = daemonCore->init(coreConfig, minerConfig, loadExisting);
  }

  ~TestNode() {
    if (daemonCore) daemonCore->deinit();
    if (!keepDirectory) {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }
  }

  Blockchain& chain() { return daemonCore->get_blockchain_storage(); }
  AccountPublicAddress minerAddress() { return minerAccount.getAccountKeys().address; }
  uint32_t height() { return chain().getCurrentBlockchainHeight(); }

  size_t predicateRefusals() {
    const std::string text = logText.str();
    size_t count = 0;
    for (size_t at = text.find(REFUSAL_LOG_MARK); at != std::string::npos; at = text.find(REFUSAL_LOG_MARK, at + 1)) {
      ++count;
    }
    return count;
  }

  bool submitBlock(const Block& block) {
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    return daemonCore->handle_incoming_block_blob(toBinaryArray(block), bvc, false, false) &&
           bvc.m_added_to_main_chain && !bvc.m_verification_failed;
  }

  Block nextTemplate() {
    Block block = boost::value_initialized<Block>();
    difficulty_type difficulty = 0;
    uint32_t templateHeight = 0;
    daemonCore->get_block_template(block, minerAddress(), difficulty, templateHeight, BinaryArray());
    blockClock += CryptoNote::parameters::DIFFICULTY_TARGET_DRGL;
    block.timestamp = blockClock;
    return block;
  }

  bool mineNext() {
    Block block = nextTemplate();
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    return daemonCore->handle_incoming_block_blob(toBinaryArray(block), bvc, false, false) &&
           bvc.m_added_to_main_chain && !bvc.m_verification_failed;
  }

  bool mineUpTo(uint32_t nextHeight) {
    while (height() < nextHeight) {
      if (!mineNext()) return false;
    }
    return true;
  }

  bool blockWithTransactionsConnects(const std::vector<Transaction>& transactions) {
    Block block = nextTemplate();
    block.transactionHashes.clear();
    for (const Transaction& tx : transactions) block.transactionHashes.push_back(getObjectHash(tx));
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    const uint32_t blockHeight = height();
    std::lock_guard<decltype(chain().m_blockchain_lock)> lock(chain().m_blockchain_lock);
    return chain().pushBlock(block, transactions, get_block_hash(block), bvc, blockHeight) &&
           bvc.m_added_to_main_chain;
  }

  bool poolAccepts(const Transaction& tx) {
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    return daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, false, 0) && tvc.m_added_to_pool &&
           !tvc.m_verification_failed;
  }

  bool logHolds(const std::string& text) { return logText.str().find(text) != std::string::npos; }

  Transaction signedNoteSpend(const SpendableOutput& spendable, uint8_t blockMajorVersion) {
    std::vector<uint64_t> notes;
    uint64_t feeBudget = currency.minimumFee(blockMajorVersion, 1);
    uint64_t fee = 0;
    do {
      notes.clear();
      splitIntoNotes(AssetType::XFG, spendable.amount - feeBudget, notes);
      uint64_t paid = 0;
      for (uint64_t note : notes) paid += note;
      fee = spendable.amount - paid;
      feeBudget = currency.minimumFee(blockMajorVersion, notes.size());
    } while (fee < feeBudget);
    Transaction tx;
    Crypto::SecretKey txSecret;
    std::vector<TransactionDestinationEntry> destinations;
    for (uint64_t note : notes) destinations.emplace_back(note, minerAddress());
    constructTransaction(minerAccount.getAccountKeys(), {spendable.source}, destinations, {}, tx, 0, log, txSecret);
    return tx;
  }

  SpendableOutput largestCoinbaseOutputOfBlock(uint32_t blockHeight) {
    Block block;
    chain().getBlockByHash(chain().getBlockIdByHeight(blockHeight), block);
    const Transaction& coinbase = block.baseTransaction;
    size_t best = 0;
    for (size_t i = 0; i < coinbase.outputs.size(); ++i) {
      if (coinbase.outputs[i].amount > coinbase.outputs[best].amount) best = i;
    }
    std::vector<uint32_t> globalIndexes;
    chain().getTransactionOutputGlobalIndexes(getObjectHash(coinbase), globalIndexes);
    SpendableOutput out;
    out.amount = coinbase.outputs[best].amount;
    out.source.amount = out.amount;
    out.source.realTransactionPublicKey = getTransactionPublicKeyFromExtra(coinbase.extra);
    out.source.realOutputIndexInTransaction = best;
    out.source.realOutput = 0;
    out.source.outputs.push_back({globalIndexes[best], boost::get<KeyOutput>(coinbase.outputs[best].target).key});
    return out;
  }

  Transaction signedSpend(const std::vector<SpendableOutput>& spendables, uint64_t paid, const std::vector<uint8_t>& extra) {
    Transaction tx;
    Crypto::SecretKey txSecret;
    std::vector<TransactionSourceEntry> sources;
    for (const SpendableOutput& spendable : spendables) sources.push_back(spendable.source);
    std::vector<TransactionDestinationEntry> destinations{TransactionDestinationEntry(paid, minerAddress())};
    constructTransaction(minerAccount.getAccountKeys(), sources, destinations, extra, tx, 0, log, txSecret);
    return tx;
  }

  Transaction signedSpend(const SpendableOutput& spendable, uint64_t paid, const std::vector<uint8_t>& extra) {
    return signedSpend(std::vector<SpendableOutput>{spendable}, paid, extra);
  }

  void signAgain(Transaction& tx, const std::vector<SpendableOutput>& spendables) {
    Crypto::Hash prefixHash;
    getObjectHash(*static_cast<TransactionPrefix*>(&tx), prefixHash);
    tx.signatures.clear();
    for (size_t i = 0; i < spendables.size(); ++i) {
      KeyPair ephemeral;
      Crypto::KeyImage image;
      generate_key_image_helper(minerAccount.getAccountKeys(), spendables[i].source.realTransactionPublicKey,
                                spendables[i].source.realOutputIndexInTransaction, ephemeral, image);
      const Crypto::PublicKey* ring[] = {&spendables[i].source.outputs[0].second};
      tx.signatures.push_back(std::vector<Crypto::Signature>(1));
      Crypto::generate_ring_signature(prefixHash, image, ring, 1, ephemeral.secretKey, 0, tx.signatures[i].data());
    }
  }

  void signAgain(Transaction& tx, const SpendableOutput& spendable) {
    signAgain(tx, std::vector<SpendableOutput>{spendable});
  }
};

template <typename Field>
std::vector<uint8_t> extraHolding(const Field& field) {
  std::vector<uint8_t> extra;
  writeTransactionExtra(extra, std::vector<TransactionExtraField>{field});
  return extra;
}

std::vector<uint8_t> burnReceiptExtra() {
  std::vector<uint8_t> extra(1 + 32 + 4 + 8, 0);
  extra[0] = TX_EXTRA_BURN_RECEIPT;
  return extra;
}

bool extraParsesWithType(const std::vector<uint8_t>& extra, const std::type_info& type) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtraAt(extra, fields, BLOCK_MAJOR_VERSION_10)) return false;
  for (const auto& field : fields) {
    if (field.type() == type) return true;
  }
  return false;
}

struct RefusedExtra {
  const char* label;
  std::vector<uint8_t> extra;
  const std::type_info& type;
};

std::vector<uint8_t> taggedZeros(uint8_t tag, size_t payloadSize) {
  std::vector<uint8_t> extra(1 + payloadSize, 0);
  extra[0] = tag;
  return extra;
}

std::vector<RefusedExtra> refusedExtras() {
  const Crypto::Hash someHash = {{1, 2, 3}};
  return {
    {"0x08 heat commitment", extraHolding(TransactionExtraHeatCommitment{someHash, 5, {}}), typeid(TransactionExtraHeatCommitment)},
    {"0x18 burn receipt", burnReceiptExtra(), typeid(TransactionExtraBurnReceipt)},
    {"0xCE cold migration", taggedZeros(TX_EXTRA_COLD_MIGRATION, 32 + 32 + 8 + 4 + 1), typeid(TransactionExtraColdMigration)},
    {"0xCB legacy bond", taggedZeros(TX_EXTRA_LEGACY_BOND, 32 + 8 + 4), typeid(TransactionExtraLegacyBond)},
    {"0xCC legacy bond claim", taggedZeros(TX_EXTRA_LEGACY_BOND_CLAIM, 8), typeid(TransactionExtraLegacyBondClaim)},
    {"0xF0 amm swap", extraHolding(TransactionExtraAmmSwap{1, 5, 6}), typeid(TransactionExtraAmmSwap)},
    {"0xF1 amm add liquidity", extraHolding(TransactionExtraAmmAddLiquidity{5, 6}), typeid(TransactionExtraAmmAddLiquidity)},
    {"0xF2 amm remove liquidity", extraHolding(TransactionExtraAmmRemoveLiquidity{5, 6, 7}), typeid(TransactionExtraAmmRemoveLiquidity)},
    {"0xF3 amm compound", extraHolding(TransactionExtraAmmCompound{}), typeid(TransactionExtraAmmCompound)},
    {"0xF4 amm claim", extraHolding(TransactionExtraAmmClaim{5, 6, 7}), typeid(TransactionExtraAmmClaim)},
    {"0xF5 heat mint auth", extraHolding(TransactionExtraHeatMintAuth{5, 6}), typeid(TransactionExtraHeatMintAuth)},
    {"0xF9 heat send auth", extraHolding(TransactionExtraHeatSendAuth{5}), typeid(TransactionExtraHeatSendAuth)},
    {"0xF6 amm swap auth", extraHolding(TransactionExtraAmmSwapAuth{1, 5, 6, 7}), typeid(TransactionExtraAmmSwapAuth)},
    {"0xF7 lp add auth", extraHolding(TransactionExtraLpAddAuth{5, 6, 7}), typeid(TransactionExtraLpAddAuth)},
    {"0xF8 lp remove auth", extraHolding(TransactionExtraLpRemoveAuth{5, 6, 7}), typeid(TransactionExtraLpRemoveAuth)},
    {"0xFA order place", extraHolding(TransactionExtraOrderPlace{1, 5, 6}), typeid(TransactionExtraOrderPlace)},
    {"0x0F order cancel", extraHolding(TransactionExtraOrderCancel{someHash}), typeid(TransactionExtraOrderCancel)},
    {"0xFC market buy auth", extraHolding(TransactionExtraMarketBuyAuth{5, 6}), typeid(TransactionExtraMarketBuyAuth)},
    {"0xFD market sell auth", std::vector<uint8_t>{TX_EXTRA_MARKET_SELL_AUTH, 5, 6}, typeid(TransactionExtraMarketSellAuth)},
    {"0xFB limit deposit", extraHolding(TransactionExtraLimitDeposit{1, 5, 6, 7, someHash, someHash}), typeid(TransactionExtraLimitDeposit)},
    {"0xFE limit withdraw", extraHolding(TransactionExtraLimitWithdraw{someHash}), typeid(TransactionExtraLimitWithdraw)},
  };
}

std::vector<uint8_t> keptExtra() {
  std::vector<uint8_t> extra;
  writeTransactionExtra(extra, std::vector<TransactionExtraField>{TransactionExtraTTL{0}});
  return extra;
}

void testPredicateRefusesEachExtraTag() {
  for (const RefusedExtra& item : refusedExtras()) {
    TEST_NAMED(item.label, extraParsesWithType(item.extra, item.type));
    Transaction tx = boost::value_initialized<Transaction>();
    tx.extra = item.extra;
    TEST_NAMED(item.label, heatwaveTransactionRefusedBeforeV11(tx));
  }
}

void testPredicateRefusesInputAndOutputVariants() {
  Transaction commitmentSpend = boost::value_initialized<Transaction>();
  commitmentSpend.inputs.push_back(boost::value_initialized<TransactionInputCommitmentSpend>());
  TEST(heatwaveTransactionRefusedBeforeV11(commitmentSpend));

  Transaction commitmentTransfer = boost::value_initialized<Transaction>();
  commitmentTransfer.inputs.push_back(boost::value_initialized<TransactionInputCommitmentTransfer>());
  TEST(heatwaveTransactionRefusedBeforeV11(commitmentTransfer));

  Transaction unifiedInput = boost::value_initialized<Transaction>();
  unifiedInput.inputs.push_back(boost::value_initialized<TransactionInputUnified>());
  TEST(heatwaveTransactionRefusedBeforeV11(unifiedInput));

  const std::vector<TransactionOutputTarget> refusedTargets = {
    boost::value_initialized<TransactionOutputCommitment>(),
    boost::value_initialized<TransactionOutputUnified>(),
    boost::value_initialized<TransactionOutputOrder>(),
  };
  for (const TransactionOutputTarget& target : refusedTargets) {
    Transaction tx = boost::value_initialized<Transaction>();
    TransactionOutput output;
    output.amount = 1;
    output.target = target;
    tx.outputs.push_back(output);
    TEST(heatwaveTransactionRefusedBeforeV11(tx));
  }
}

void testPredicateSeparatesHeatTermDepositFromLegacyDeposit() {
  auto withMultisigOutputOfTerm = [](uint32_t term) {
    Transaction tx = boost::value_initialized<Transaction>();
    MultisignatureOutput deposit = boost::value_initialized<MultisignatureOutput>();
    deposit.term = term;
    deposit.requiredSignatureCount = 1;
    TransactionOutput output;
    output.amount = 1;
    output.target = deposit;
    tx.outputs.push_back(output);
    return tx;
  };
  TEST(heatwaveTransactionRefusedBeforeV11(withMultisigOutputOfTerm(parameters::HEAT_TERM)));
  TEST(!heatwaveTransactionRefusedBeforeV11(withMultisigOutputOfTerm(0)));
  TEST(!heatwaveTransactionRefusedBeforeV11(withMultisigOutputOfTerm(21900)));
}

void testPredicateKeepsLegacyAndInertItems() {
  Transaction legacy = boost::value_initialized<Transaction>();
  legacy.inputs.push_back(boost::value_initialized<KeyInput>());
  legacy.inputs.push_back(boost::value_initialized<MultisignatureInput>());
  TransactionOutput keyOutput;
  keyOutput.amount = 1;
  keyOutput.target = boost::value_initialized<KeyOutput>();
  legacy.outputs.push_back(keyOutput);
  legacy.extra = keptExtra();
  TEST(!heatwaveTransactionRefusedBeforeV11(legacy));

  std::vector<uint8_t> depositSecret(1 + 1, 0);
  depositSecret[0] = TX_EXTRA_DEPOSIT_SECRET;
  Transaction secret = boost::value_initialized<Transaction>();
  secret.extra = depositSecret;
  TEST(!heatwaveTransactionRefusedBeforeV11(secret));

  Transaction unparsable = boost::value_initialized<Transaction>();
  unparsable.extra = {TX_EXTRA_ALIAS, 0x01, 0x02};
  TEST(!heatwaveTransactionRefusedBeforeV11(unparsable));
}

void testBlocksAndPoolBelowV11() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(FIRST_V10_HEIGHT));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const SpendableOutput refusedSource = node.largestCoinbaseOutputOfBlock(1);
  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  TEST(refusedSource.amount > minimumFee);

  for (const RefusedExtra& item : refusedExtras()) {
    Transaction tx = node.signedSpend(refusedSource, refusedSource.amount - minimumFee, {});
    tx.extra = item.extra;
    node.signAgain(tx, refusedSource);
    const size_t refusalsBefore = node.predicateRefusals();
    TEST_NAMED(item.label, !node.blockWithTransactionsConnects({tx}));
    TEST_NAMED(item.label, node.predicateRefusals() == refusalsBefore + 1);
    TEST_NAMED(item.label, !node.poolAccepts(tx));
    TEST_NAMED(item.label, node.predicateRefusals() == refusalsBefore + 2);
    TEST_NAMED(item.label, node.height() == FIRST_V10_HEIGHT);
  }

  const SpendableOutput legacySource = node.largestCoinbaseOutputOfBlock(2);
  Transaction legacyTransfer = node.signedSpend(legacySource, legacySource.amount - minimumFee, {});
  TEST(node.poolAccepts(legacyTransfer));
  TEST(node.mineNext());
  TEST(node.height() == FIRST_V10_HEIGHT + 1);
  Block connected;
  node.chain().getBlockByHash(node.chain().getBlockIdByHeight(FIRST_V10_HEIGHT), connected);
  TEST(connected.transactionHashes.size() == 1);
  TEST(connected.transactionHashes[0] == getObjectHash(legacyTransfer));
}

void testFirstTransactionOfBlockMustBalance() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(FIRST_V10_HEIGHT));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction unbalanced = node.signedSpend(source, source.amount, {});
  unbalanced.outputs[0].amount = source.amount + 1000000;
  node.signAgain(unbalanced, source);

  TEST(!node.blockWithTransactionsConnects({unbalanced}));
  TEST(node.height() == FIRST_V10_HEIGHT);

  Transaction balanced = node.signedSpend(source, source.amount, {});
  TEST(node.blockWithTransactionsConnects({balanced}));
  TEST(node.height() == FIRST_V10_HEIGHT + 1);
}

void testFirstTransactionOfBlockMustBalanceAtV11() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height + 2));
  TEST(node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);

  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction unbalanced = node.signedNoteSpend(source, BLOCK_MAJOR_VERSION_11);
  uint64_t inflated = 1;
  while (inflated <= source.amount) inflated *= 10;
  unbalanced.outputs[0].amount = inflated;
  TEST(isCanonicalNote(AssetType::XFG, inflated));
  node.signAgain(unbalanced, source);
  TEST(!node.blockWithTransactionsConnects({unbalanced}));
  TEST(node.logHolds("settlement rejected"));

  Transaction balanced = node.signedNoteSpend(source, BLOCK_MAJOR_VERSION_11);
  TEST(node.blockWithTransactionsConnects({balanced}));
}

void testFirstTransactionStaysUncheckedBelowTheRefusalHeight() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(TESTNET_REFUSAL_HEIGHT - 1));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction unbalanced = node.signedSpend(source, source.amount, {});
  unbalanced.outputs[0].amount = source.amount + 1000000;
  node.signAgain(unbalanced, source);
  TEST(node.blockWithTransactionsConnects({unbalanced}));
  TEST(node.height() == TESTNET_REFUSAL_HEIGHT);
}

void testCoinbaseBelowV11() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(FIRST_V10_HEIGHT));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  Block burnCoinbase = node.nextTemplate();
  const std::vector<uint8_t> burn = extraHolding(TransactionExtraHeatCommitment{{{1}}, 5000000000000000, {}});
  burnCoinbase.baseTransaction.extra.insert(burnCoinbase.baseTransaction.extra.end(), burn.begin(), burn.end());
  TEST(heatwaveTransactionRefusedBeforeV11(burnCoinbase.baseTransaction));
  size_t refusalsBefore = node.predicateRefusals();
  TEST(!node.submitBlock(burnCoinbase));
  TEST(node.predicateRefusals() == refusalsBefore + 1);
  TEST(node.height() == FIRST_V10_HEIGHT);

  Block commitmentCoinbase = node.nextTemplate();
  TransactionOutputCommitment heatOutput = boost::value_initialized<TransactionOutputCommitment>();
  Crypto::SecretKey ignoredSecret;
  Crypto::generate_keys(heatOutput.commitKey, ignoredSecret);
  heatOutput.term = parameters::HEAT_TERM;
  commitmentCoinbase.baseTransaction.version = TRANSACTION_VERSION_2;
  commitmentCoinbase.baseTransaction.outputs[0].target = heatOutput;
  refusalsBefore = node.predicateRefusals();
  TEST(!node.submitBlock(commitmentCoinbase));
  TEST(node.predicateRefusals() == refusalsBefore + 1);
  TEST(node.height() == FIRST_V10_HEIGHT);

  Block multisigCoinbase = node.nextTemplate();
  MultisignatureOutput plainMultisig = boost::value_initialized<MultisignatureOutput>();
  plainMultisig.requiredSignatureCount = 1;
  plainMultisig.keys.push_back(heatOutput.commitKey);
  multisigCoinbase.baseTransaction.version = TRANSACTION_VERSION_2;
  multisigCoinbase.baseTransaction.outputs[0].target = plainMultisig;
  refusalsBefore = node.predicateRefusals();
  TEST(!node.submitBlock(multisigCoinbase));
  TEST(node.predicateRefusals() == refusalsBefore + 1);
  TEST(node.height() == FIRST_V10_HEIGHT);

  TEST(node.mineNext());
  TEST(node.height() == FIRST_V10_HEIGHT + 1);
}

std::vector<SpendableOutput> twoSpendables(TestNode& node) {
  return {node.largestCoinbaseOutputOfBlock(1), node.largestCoinbaseOutputOfBlock(2)};
}

bool blockAtHeightHolds(TestNode& node, uint32_t blockHeight, const Crypto::Hash& txHash) {
  Block block;
  node.chain().getBlockByHash(node.chain().getBlockIdByHeight(blockHeight), block);
  for (const Crypto::Hash& hash : block.transactionHashes) {
    if (hash == txHash) return true;
  }
  return false;
}

void testPoolMatchesBlockVersionAtUpgradeHeight() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height));
  TEST(node.height() == v11Height);
  TEST(node.chain().getBlockMajorVersionForHeight(v11Height) == BLOCK_MAJOR_VERSION_10);
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  const SpendableOutput heatwaveSource = node.largestCoinbaseOutputOfBlock(1);
  Transaction compound = node.signedSpend(heatwaveSource, heatwaveSource.amount - minimumFee, extraHolding(TransactionExtraAmmCompound{}));
  const size_t refusalsBefore = node.predicateRefusals();
  TEST(!node.poolAccepts(compound));
  TEST(node.predicateRefusals() == refusalsBefore + 1);

  const SpendableOutput legacySource = node.largestCoinbaseOutputOfBlock(2);
  Transaction legacy = node.signedSpend(legacySource, legacySource.amount - minimumFee, {});
  TEST(node.poolAccepts(legacy));
  TEST(node.mineNext());
  TEST(node.height() == v11Height + 1);
  TEST(blockAtHeightHolds(node, v11Height, getObjectHash(legacy)));
}

void testPredicateDoesNotApplyAtV11() {
  TestNode node;
  TEST(node.ok);
  const uint32_t v11Height = node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(node.mineUpTo(v11Height + 2));
  TEST(node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);

  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_11);
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction compound = node.signedSpend(source, source.amount - minimumFee, extraHolding(TransactionExtraAmmCompound{}));
  TEST(heatwaveTransactionRefusedBeforeV11(compound));
  const size_t refusalsBefore = node.predicateRefusals();
  TEST(!node.poolAccepts(compound));
  TEST(node.predicateRefusals() == refusalsBefore);
  TEST(node.logHolds("outputs exceed inputs or its settlement is invalid"));
}

void testLegacyDepositAndWithdrawalStillMine() {
  const uint32_t v11Height = 200;
  TestNode node(v11Height);
  TEST(node.ok);
  TEST(node.mineUpTo(FIRST_V10_HEIGHT));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  const uint32_t term = static_cast<uint32_t>(node.currency.depositMinTerm());
  const std::vector<SpendableOutput> sources = twoSpendables(node);
  const uint64_t funded = sources[0].amount + sources[1].amount;
  const uint64_t depositAmount = funded - minimumFee;
  TEST(depositAmount >= node.currency.depositMinAmount());

  Crypto::PublicKey ownerPublic;
  Crypto::SecretKey ownerSecret;
  Crypto::generate_keys(ownerPublic, ownerSecret);

  Transaction deposit = node.signedSpend(sources, depositAmount, {});
  MultisignatureOutput lock = boost::value_initialized<MultisignatureOutput>();
  lock.keys.push_back(ownerPublic);
  lock.requiredSignatureCount = 1;
  lock.term = term;
  deposit.version = TRANSACTION_VERSION_2;
  deposit.outputs[0].target = lock;
  node.signAgain(deposit, sources);
  TEST(!heatwaveTransactionRefusedBeforeV11(deposit));
  TEST(node.poolAccepts(deposit));
  const uint32_t depositHeight = node.height();
  TEST(node.mineNext());
  TEST(blockAtHeightHolds(node, depositHeight, getObjectHash(deposit)));

  TEST(node.mineUpTo(depositHeight + term + 2));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  Transaction withdrawal = boost::value_initialized<Transaction>();
  withdrawal.version = TRANSACTION_VERSION_2;
  MultisignatureInput unlock = boost::value_initialized<MultisignatureInput>();
  unlock.amount = depositAmount;
  unlock.signatureCount = 1;
  unlock.outputIndex = 0;
  unlock.term = term;
  withdrawal.inputs.push_back(unlock);
  Crypto::PublicKey payoutKey;
  Crypto::SecretKey payoutSecret;
  Crypto::generate_keys(payoutKey, payoutSecret);
  TransactionOutput payout;
  payout.amount = depositAmount - minimumFee;
  KeyOutput payoutTarget;
  payoutTarget.key = payoutKey;
  payout.target = payoutTarget;
  withdrawal.outputs.push_back(payout);
  Crypto::Hash prefixHash;
  getObjectHash(*static_cast<TransactionPrefix*>(&withdrawal), prefixHash);
  withdrawal.signatures.assign(1, std::vector<Crypto::Signature>(1));
  Crypto::generate_signature(prefixHash, ownerPublic, ownerSecret, withdrawal.signatures[0][0]);
  TEST(!heatwaveTransactionRefusedBeforeV11(withdrawal));
  TEST(node.poolAccepts(withdrawal));
  const uint32_t withdrawalHeight = node.height();
  TEST(node.mineNext());
  TEST(blockAtHeightHolds(node, withdrawalHeight, getObjectHash(withdrawal)));
}

void testPaymentIdAndPaddingStillMine() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(FIRST_V10_HEIGHT));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction tx = node.signedSpend(source, source.amount - minimumFee, {});
  std::vector<uint8_t> paymentIdAndPadding = {TX_EXTRA_NONCE, 33, 0x00};
  paymentIdAndPadding.insert(paymentIdAndPadding.end(), 32, 0xAB);
  paymentIdAndPadding.insert(paymentIdAndPadding.end(), 6, 0x00);
  tx.extra.insert(tx.extra.end(), paymentIdAndPadding.begin(), paymentIdAndPadding.end());
  node.signAgain(tx, source);

  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(tx.extra, fields));
  TEST(!heatwaveTransactionRefusedBeforeV11(tx));
  TEST(node.poolAccepts(tx));
  const uint32_t heightBefore = node.height();
  TEST(node.mineNext());
  TEST(blockAtHeightHolds(node, heightBefore, getObjectHash(tx)));
}

void testLoadedPoolDropsRefusedTransactions() {
  const std::filesystem::path dir = uniqueScratchDirectory("fuego_heatwave_pool_reload_");
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  Crypto::Hash legacyHash;
  {
    TestNode first(0, dir, false);
    first.keepDirectory = true;
    TEST(first.ok);
    TEST(first.mineUpTo(FIRST_V10_HEIGHT));
    const uint64_t minimumFee = first.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
    const SpendableOutput heatwaveSource = first.largestCoinbaseOutputOfBlock(1);
    Transaction compound = first.signedSpend(heatwaveSource, heatwaveSource.amount - minimumFee, extraHolding(TransactionExtraAmmCompound{}));
    const SpendableOutput legacySource = first.largestCoinbaseOutputOfBlock(2);
    Transaction legacy = first.signedSpend(legacySource, legacySource.amount - minimumFee, {});
    legacyHash = getObjectHash(legacy);
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    TEST(!first.daemonCore->m_mempool.add_tx(compound, tvc, false, first.height()));
    TEST(first.poolAccepts(legacy));
    TEST(first.daemonCore->m_mempool.get_transactions_count() == 1);
  }
  {
    TestNode second(0, dir, true);
    second.keepDirectory = true;
    TEST(second.ok);
    TEST(second.height() == FIRST_V10_HEIGHT);
    std::list<Transaction> pooled;
    second.daemonCore->m_mempool.get_transactions(pooled);
    TEST(pooled.size() == 1);
    TEST(!pooled.empty() && getObjectHash(pooled.front()) == legacyHash);
  }
  std::filesystem::remove_all(dir, ec);
}

Block burnCoinbaseBlock(TestNode& node) {
  Block block = node.nextTemplate();
  const std::vector<uint8_t> burn = extraHolding(TransactionExtraHeatCommitment{{{3}}, 5000000000000000, {}});
  block.baseTransaction.extra.insert(block.baseTransaction.extra.end(), burn.begin(), burn.end());
  return block;
}

Transaction unbalancedSpend(TestNode& node, const SpendableOutput& source) {
  Transaction tx = node.signedSpend(source, source.amount, {});
  tx.outputs[0].amount = source.amount + 1000000;
  node.signAgain(tx, source);
  return tx;
}

Transaction compoundSpend(TestNode& node, const SpendableOutput& source) {
  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  return node.signedSpend(source, source.amount - minimumFee, extraHolding(TransactionExtraAmmCompound{}));
}

bool blockWithCoinbaseAndTransactionsConnects(TestNode& node, Block block, const std::vector<Transaction>& transactions) {
  block.transactionHashes.clear();
  for (const Transaction& tx : transactions) block.transactionHashes.push_back(getObjectHash(tx));
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  const uint32_t blockHeight = node.height();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  return node.chain().pushBlock(block, transactions, get_block_hash(block), bvc, blockHeight) && bvc.m_added_to_main_chain;
}

void testRulesAreOffBelowTheRefusalHeight() {
  TestNode node;
  TEST(node.ok);
  TEST(node.currency.v10HeatwaveRefusalHeight() == TESTNET_REFUSAL_HEIGHT);
  TEST(node.mineUpTo(TESTNET_REFUSAL_HEIGHT - 1));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const Transaction unbalanced = unbalancedSpend(node, node.largestCoinbaseOutputOfBlock(1));
  const Transaction compound = compoundSpend(node, node.largestCoinbaseOutputOfBlock(2));
  TEST(heatwaveTransactionRefusedBeforeV11(compound));
  const Block burn = burnCoinbaseBlock(node);
  TEST(heatwaveTransactionRefusedBeforeV11(burn.baseTransaction));

  const size_t refusalsBefore = node.predicateRefusals();
  TEST(blockWithCoinbaseAndTransactionsConnects(node, burn, {unbalanced, compound}));
  TEST(node.predicateRefusals() == refusalsBefore);
  TEST(node.height() == TESTNET_REFUSAL_HEIGHT);
}

void testBlockAcceptsRefusedTransactionBelowTheRefusalHeight() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(TESTNET_REFUSAL_HEIGHT - 1));
  const Transaction compound = compoundSpend(node, node.largestCoinbaseOutputOfBlock(1));
  const size_t refusalsBefore = node.predicateRefusals();
  TEST(node.blockWithTransactionsConnects({compound}));
  TEST(node.predicateRefusals() == refusalsBefore);
  TEST(node.height() == TESTNET_REFUSAL_HEIGHT);
}

void testRulesApplyAtTheRefusalHeight() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(TESTNET_REFUSAL_HEIGHT));
  TEST(node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const Transaction unbalanced = unbalancedSpend(node, node.largestCoinbaseOutputOfBlock(1));
  const Transaction compound = compoundSpend(node, node.largestCoinbaseOutputOfBlock(2));
  const Block burn = burnCoinbaseBlock(node);

  size_t refusalsBefore = node.predicateRefusals();
  TEST(!node.submitBlock(burn));
  TEST(node.predicateRefusals() == refusalsBefore + 1);
  TEST(!node.blockWithTransactionsConnects({compound}));
  TEST(node.predicateRefusals() == refusalsBefore + 2);
  TEST(!node.poolAccepts(compound));
  TEST(node.predicateRefusals() == refusalsBefore + 3);
  TEST(!node.blockWithTransactionsConnects({unbalanced}));
  TEST(node.height() == TESTNET_REFUSAL_HEIGHT);
}

void testMainnetActivationHeight() {
  Logging::LoggerGroup group;
  const Currency mainnet = CurrencyBuilder(group).currency();
  TEST(mainnet.v10HeatwaveRefusalHeight() == 1036000);
  TEST(!mainnet.heatwaveRefusalActive(1035999, BLOCK_MAJOR_VERSION_10));
  TEST(mainnet.heatwaveRefusalActive(1036000, BLOCK_MAJOR_VERSION_10));
  TEST(!mainnet.heatwaveRefusalActive(1036000, BLOCK_MAJOR_VERSION_11));
  TEST(!mainnet.heatwaveRefusalActive(mainnet.upgradeHeight(BLOCK_MAJOR_VERSION_11), BLOCK_MAJOR_VERSION_11));
}


std::vector<uint8_t> extraWithPublicKeyThen(uint8_t tag) {
  Crypto::PublicKey publicKey;
  Crypto::SecretKey secretKey;
  Crypto::generate_keys(publicKey, secretKey);
  std::vector<uint8_t> extra{TX_EXTRA_TAG_PUBKEY};
  extra.insert(extra.end(), publicKey.data, publicKey.data + sizeof(publicKey.data));
  extra.push_back(tag);
  for (uint8_t byte = 1; byte <= 8; ++byte) extra.push_back(byte);
  return extra;
}

bool keptByBlockThenBlockConnects(uint32_t height, uint8_t tag) {
  TestNode node;
  if (!node.ok || !node.mineUpTo(height)) return false;
  if (node.nextTemplate().majorVersion != BLOCK_MAJOR_VERSION_10) return false;
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  const Transaction tx = node.signedSpend(source, source.amount - minimumFee, extraWithPublicKeyThen(tag));
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  const bool relayed = node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, BLOCK_MAJOR_VERSION_10) &&
                       !tvc.m_verification_failed;
  return relayed && node.blockWithTransactionsConnects({tx}) && node.height() == height + 1;
}

void testReceivedV10BlockWithTagsOnlyTheHeatwaveParserReadsStillConnects() {
  for (uint32_t height : {TESTNET_REFUSAL_HEIGHT - 2, TESTNET_REFUSAL_HEIGHT}) {
    TEST_NAMED("0x10 heat dust", keptByBlockThenBlockConnects(height, TX_EXTRA_HEAT_DUST));
    TEST_NAMED("0x0D remint burn", keptByBlockThenBlockConnects(height, TX_EXTRA_REMINT_BURN));
  }
}

bool keptSpendIsRefusedByRelease11013Rules(uint32_t height, bool outputsAboveInputs) {
  TestNode node;
  if (!node.ok || !node.mineUpTo(height)) return false;
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  Transaction tx = node.signedSpend(source, outputsAboveInputs ? source.amount + 1 : source.amount, {});
  if (outputsAboveInputs) {
    tx.outputs[0].amount = source.amount + 1;
    node.signAgain(tx, source);
  }
  tx_verification_context poolOnly = boost::value_initialized<tx_verification_context>();
  if (node.daemonCore->m_mempool.add_tx(tx, poolOnly, true, node.height(), BLOCK_MAJOR_VERSION_10) ||
      !poolOnly.m_verification_failed) {
    return false;
  }
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  const bool admitted = node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, BLOCK_MAJOR_VERSION_10);
  return !admitted && tvc.m_verification_failed && !tvc.m_added_to_pool &&
         node.daemonCore->m_mempool.get_transactions_count() == 0 &&
         (outputsAboveInputs || tvc.m_tx_fee_too_small);
}

void testKeptTransactionBelowV11KeepsTheReleaseFeeAndBalanceRules() {
  for (uint32_t height : {TESTNET_REFUSAL_HEIGHT - 2, TESTNET_REFUSAL_HEIGHT}) {
    TEST_NAMED("zero fee", keptSpendIsRefusedByRelease11013Rules(height, false));
    TEST_NAMED("outputs above inputs", keptSpendIsRefusedByRelease11013Rules(height, true));
  }
}

void testTemplateSkipsKeptTransactionTheRefusalRuleRefuses() {
  TestNode node;
  TEST(node.ok);
  TEST(node.mineUpTo(TESTNET_REFUSAL_HEIGHT));
  const SpendableOutput source = node.largestCoinbaseOutputOfBlock(1);
  const uint64_t minimumFee = node.currency.minimumFee(BLOCK_MAJOR_VERSION_10);
  Transaction refused = node.signedSpend(source, source.amount - minimumFee, {});
  refused.outputs[0].target = boost::value_initialized<TransactionOutputCommitment>();
  node.signAgain(refused, source);
  TEST(heatwaveTransactionRefusedBeforeV11(refused));

  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  TEST(node.daemonCore->m_mempool.add_tx(refused, tvc, true, node.height(), BLOCK_MAJOR_VERSION_10));
  TEST(node.daemonCore->m_mempool.get_transactions_count() == 1);
  const Block templated = node.nextTemplate();
  TEST(templated.transactionHashes.empty());
}

}  // namespace

int main() {
  testPredicateRefusesEachExtraTag();
  testPredicateRefusesInputAndOutputVariants();
  testPredicateSeparatesHeatTermDepositFromLegacyDeposit();
  testPredicateKeepsLegacyAndInertItems();
  testCoinbaseBelowV11();
  testMainnetActivationHeight();
  testRulesAreOffBelowTheRefusalHeight();
  testBlockAcceptsRefusedTransactionBelowTheRefusalHeight();
  testRulesApplyAtTheRefusalHeight();
  testBlocksAndPoolBelowV11();
  testPoolMatchesBlockVersionAtUpgradeHeight();
  testPredicateDoesNotApplyAtV11();
  testLegacyDepositAndWithdrawalStillMine();
  testPaymentIdAndPaddingStillMine();
  testLoadedPoolDropsRefusedTransactions();
  testFirstTransactionOfBlockMustBalance();
  testFirstTransactionOfBlockMustBalanceAtV11();
  testFirstTransactionStaysUncheckedBelowTheRefusalHeight();
  testReceivedV10BlockWithTagsOnlyTheHeatwaveParserReadsStillConnects();
  testKeptTransactionBelowV11KeepsTheReleaseFeeAndBalanceRules();
  testTemplateSkipsKeptTransactionTheRefusalRuleRefuses();
  fprintf(stderr, "=== Heatwave refusal tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
