#pragma once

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

}  // namespace
