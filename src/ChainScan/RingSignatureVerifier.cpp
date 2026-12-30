// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "RingSignatureVerifier.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteConfig.h"
#include "crypto/crypto.h"

namespace CryptoNote {

namespace {

constexpr uint32_t BLOCKS_PER_CHUNK = 128;
constexpr uint32_t BLOCKS_PER_INDEX_REPORT = 20000;
constexpr auto PROGRESS_INTERVAL = std::chrono::seconds(2);

const Crypto::KeyImage GROUP_IDENTITY = {{0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};
const Crypto::KeyImage GROUP_ORDER = {{0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                       0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10}};

const Crypto::KeyImage* keyImageOf(const TransactionInput& input) {
  if (const auto* key = boost::get<KeyInput>(&input)) {
    return &key->keyImage;
  }
  if (const auto* spend = boost::get<TransactionInputCommitmentSpend>(&input)) {
    return &spend->keyImage;
  }
  if (const auto* transfer = boost::get<TransactionInputCommitmentTransfer>(&input)) {
    return &transfer->keyImage;
  }
  if (const auto* escrow = boost::get<TransactionInputSwapEscrow>(&input)) {
    return &escrow->keyImage;
  }
  if (const auto* unified = boost::get<TransactionInputUnified>(&input)) {
    return &unified->keyImage;
  }
  return nullptr;
}

struct StoredBlockContents {
  Block block;
  Crypto::Hash hash;
  std::vector<Transaction> transactions;
  std::vector<Crypto::Hash> transactionHashes;
};

std::runtime_error blockError(uint64_t height, const std::string& what) {
  return std::runtime_error("height " + std::to_string(height) + ": " + what);
}

StoredBlockContents readBlockContents(LocalBlockSource& source, uint64_t height) {
  const block_complete_entry entry = source.blockEntryAt(height);
  StoredBlockContents contents;
  if (!fromBinaryArray(contents.block, Common::asBinaryArray(entry.block))) {
    throw std::runtime_error("block at height " + std::to_string(height) + " does not parse");
  }
  contents.hash = get_block_hash(contents.block);
  if (entry.txs.size() != contents.block.transactionHashes.size()) {
    throw blockError(height, "the block lists " + std::to_string(contents.block.transactionHashes.size()) +
                                 " transactions but blocks.dat stores " + std::to_string(entry.txs.size()));
  }
  contents.transactions.push_back(contents.block.baseTransaction);
  contents.transactionHashes.push_back(getObjectHash(contents.block.baseTransaction));
  for (size_t i = 0; i < entry.txs.size(); ++i) {
    Transaction tx;
    if (!fromBinaryArray(tx, Common::asBinaryArray(entry.txs[i]))) {
      throw blockError(height, "stored transaction " + std::to_string(i) + " does not parse");
    }
    const Crypto::Hash txHash = getObjectHash(tx);
    if (txHash != contents.block.transactionHashes[i]) {
      throw blockError(height, "stored transaction " + std::to_string(i) + " hashes to " + Common::podToHex(txHash) +
                                   ", the block lists " + Common::podToHex(contents.block.transactionHashes[i]));
    }
    contents.transactions.push_back(std::move(tx));
    contents.transactionHashes.push_back(txHash);
  }
  return contents;
}

struct IndexedOutput {
  Crypto::PublicKey key;
  uint32_t height;
};

struct SpendLocation {
  uint32_t height;
  size_t inputIndex;
};

struct ChainIndex {
  std::unordered_map<uint64_t, std::vector<IndexedOutput>> outputsByAmount;
  std::unordered_map<Crypto::KeyImage, SpendLocation> firstSpendOfKeyImage;
  std::vector<RingFailure> reusedKeyImages;
};

void indexTransaction(ChainIndex& index, const Transaction& tx, const Crypto::Hash& txHash, const Crypto::Hash& blockHash,
                      uint32_t height) {
  for (size_t inputIndex = 0; inputIndex < tx.inputs.size(); ++inputIndex) {
    const Crypto::KeyImage* image = keyImageOf(tx.inputs[inputIndex]);
    if (image == nullptr) {
      continue;
    }
    const auto inserted = index.firstSpendOfKeyImage.emplace(*image, SpendLocation{height, inputIndex});
    if (!inserted.second) {
      RingFailure failure;
      failure.height = height;
      failure.blockHash = blockHash;
      failure.txHash = txHash;
      failure.inputIndex = inputIndex;
      failure.kind = RingFailureKind::KeyImageReused;
      failure.detail = "key image " + Common::podToHex(*image) + " first spent at height " +
                       std::to_string(inserted.first->second.height) + " input " +
                       std::to_string(inserted.first->second.inputIndex);
      index.reusedKeyImages.push_back(std::move(failure));
    }
  }
  for (const TransactionOutput& output : tx.outputs) {
    if (const auto* keyOutput = boost::get<KeyOutput>(&output.target)) {
      index.outputsByAmount[output.amount].push_back(IndexedOutput{keyOutput->key, height});
    }
  }
}

struct ChainChecks {
  const Currency& currency;
  std::unordered_map<uint32_t, Crypto::Hash> checkpointsByHeight;
  uint64_t checkpointsChecked = 0;
};

void checkBlockLinkage(ChainChecks& checks, const StoredBlockContents& contents, uint32_t height,
                       const Crypto::Hash& previousHash) {
  if (height == 0) {
    if (contents.hash != checks.currency.genesisBlockHash()) {
      throw blockError(height, "the stored block is not the genesis block of this network");
    }
  } else if (contents.block.previousBlockHash != previousHash) {
    throw blockError(height, "previousBlockHash is " + Common::podToHex(contents.block.previousBlockHash) +
                                 ", the stored block " + std::to_string(height - 1) + " hashes to " +
                                 Common::podToHex(previousHash));
  }
  const auto checkpoint = checks.checkpointsByHeight.find(height);
  if (checkpoint != checks.checkpointsByHeight.end()) {
    if (checkpoint->second != contents.hash) {
      throw blockError(height, "the stored block hashes to " + Common::podToHex(contents.hash) + ", the checkpoint is " +
                                   Common::podToHex(checkpoint->second));
    }
    ++checks.checkpointsChecked;
  }
}

ChainIndex buildChainIndex(LocalBlockSource& source, uint32_t lastHeight, ChainChecks& checks,
                           const ProgressReporter& reportProgress, OutputCensus* census) {
  ChainIndex index;
  Crypto::Hash previousHash = Crypto::Hash();
  for (uint64_t height = 0; height <= lastHeight; ++height) {
    const StoredBlockContents contents = readBlockContents(source, height);
    checkBlockLinkage(checks, contents, static_cast<uint32_t>(height), previousHash);
    for (size_t position = 0; position < contents.transactions.size(); ++position) {
      indexTransaction(index, contents.transactions[position], contents.transactionHashes[position], contents.hash,
                       static_cast<uint32_t>(height));
      if (census != nullptr) {
        census->add(contents.transactions[position], static_cast<uint32_t>(height));
      }
    }
    previousHash = contents.hash;
    if ((height + 1) % BLOCKS_PER_INDEX_REPORT == 0) {
      reportProgress("indexed outputs and key images to height " + std::to_string(height) + " of " +
                     std::to_string(lastHeight));
    }
  }
  return index;
}

class InputChecker {
public:
  InputChecker(const ChainIndex& index, const StoredBlockContents& block, uint32_t height)
      : m_index(index), m_block(block), m_height(height) {}

  std::vector<RingFailure> check(size_t indexInBlock, size_t inputIndex) const {
    const Transaction& tx = m_block.transactions[indexInBlock];
    const KeyInput& input = boost::get<KeyInput>(tx.inputs[inputIndex]);
    std::vector<RingFailure> failures;
    const auto report = [&](RingFailureKind kind, const std::string& detail) {
      RingFailure failure;
      failure.height = m_height;
      failure.blockHash = m_block.hash;
      failure.txHash = m_block.transactionHashes[indexInBlock];
      failure.inputIndex = inputIndex;
      failure.kind = kind;
      failure.detail = detail;
      failures.push_back(std::move(failure));
    };

    std::vector<const Crypto::PublicKey*> ring;
    const std::string unresolved = resolveRing(input, ring);
    if (!unresolved.empty()) {
      report(RingFailureKind::MemberUnresolved, unresolved);
      return failures;
    }
    if (!(Crypto::scalarmultKey(input.keyImage, GROUP_ORDER) == GROUP_IDENTITY)) {
      report(RingFailureKind::KeyImageInvalid, "key image " + Common::podToHex(input.keyImage) + " is not in the valid group");
      return failures;
    }
    const Crypto::Hash prefixHash = getObjectHash(static_cast<const TransactionPrefix&>(tx));
    if (!Crypto::check_ring_signature(prefixHash, input.keyImage, ring, tx.signatures[inputIndex].data())) {
      report(RingFailureKind::RingSignatureInvalid, "ring of " + std::to_string(ring.size()) + " amount " +
                                                       std::to_string(input.amount) + " does not verify");
    }
    return failures;
  }

private:
  std::string resolveRing(const KeyInput& input, std::vector<const Crypto::PublicKey*>& ring) const {
    if (input.outputIndexes.empty()) {
      return "input has no ring members";
    }
    const auto outputs = m_index.outputsByAmount.find(input.amount);
    if (outputs == m_index.outputsByAmount.end()) {
      return "no outputs of amount " + std::to_string(input.amount) + " exist";
    }
    const std::vector<uint32_t> absolute = relative_output_offsets_to_absolute(input.outputIndexes);
    for (size_t member = 0; member < absolute.size(); ++member) {
      if (absolute[member] >= outputs->second.size() || outputs->second[absolute[member]].height >= m_height) {
        return "ring member " + std::to_string(member) + " index " + std::to_string(absolute[member]) + " of amount " +
               std::to_string(input.amount) + " is not an output of an earlier block";
      }
      ring.push_back(&outputs->second[absolute[member]].key);
    }
    return std::string();
  }

  const ChainIndex& m_index;
  const StoredBlockContents& m_block;
  uint32_t m_height;
};

class ChunkLedger {
public:
  ChunkLedger(uint32_t firstChunkHeight, size_t chunks) : m_firstChunkHeight(firstChunkHeight), m_done(chunks, false) {}

  void markDone(size_t chunk) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_done[chunk] = true;
  }

  uint32_t resumeHeight() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t chunk = 0;
    while (chunk < m_done.size() && m_done[chunk]) {
      ++chunk;
    }
    return m_firstChunkHeight + static_cast<uint32_t>(chunk) * BLOCKS_PER_CHUNK;
  }

private:
  mutable std::mutex m_mutex;
  uint32_t m_firstChunkHeight;
  std::vector<bool> m_done;
};

struct VerificationRun {
  VerificationRun(LocalBlockSource& source, const ChainIndex& index, const VerifyOptions& options, uint32_t lastHeight,
                  const RingFailureReporter& reportFailure)
      : source(source), index(index), firstHeight(options.fromHeight), lastHeight(lastHeight),
        chunkCount((lastHeight - options.fromHeight) / BLOCKS_PER_CHUNK + 1), ledger(options.fromHeight, chunkCount),
        reportFailure(reportFailure) {}

  LocalBlockSource& source;
  const ChainIndex& index;
  uint32_t firstHeight;
  uint32_t lastHeight;
  size_t chunkCount;
  ChunkLedger ledger;
  const RingFailureReporter& reportFailure;

  std::atomic<size_t> nextChunk{0};
  std::atomic<uint64_t> blocks{0};
  std::atomic<uint64_t> transactions{0};
  std::atomic<uint64_t> keyInputs{0};
  std::atomic<bool> stop{false};

  std::mutex failureMutex;
  std::map<RingFailureKind, uint64_t> failures;

  std::mutex errorMutex;
  std::exception_ptr error;

  void recordFailures(const std::vector<RingFailure>& found) {
    std::lock_guard<std::mutex> lock(failureMutex);
    for (const RingFailure& failure : found) {
      ++failures[failure.kind];
      reportFailure(failure);
    }
  }

  void verifyBlock(uint32_t height) {
    const StoredBlockContents contents = readBlockContents(source, height);
    const InputChecker checker(index, contents, height);
    for (size_t position = 1; position < contents.transactions.size(); ++position) {
      const Transaction& tx = contents.transactions[position];
      for (size_t inputIndex = 0; inputIndex < tx.inputs.size(); ++inputIndex) {
        if (tx.inputs[inputIndex].type() != typeid(KeyInput)) {
          continue;
        }
        keyInputs.fetch_add(1);
        recordFailures(checker.check(position, inputIndex));
      }
    }
    blocks.fetch_add(1);
    transactions.fetch_add(contents.transactions.size());
  }

  void work() {
    try {
      for (size_t chunk = nextChunk.fetch_add(1); chunk < chunkCount && !stop; chunk = nextChunk.fetch_add(1)) {
        const uint32_t chunkFirst = firstHeight + static_cast<uint32_t>(chunk) * BLOCKS_PER_CHUNK;
        const uint32_t chunkLast = static_cast<uint32_t>(std::min<uint64_t>(lastHeight, uint64_t(chunkFirst) + BLOCKS_PER_CHUNK - 1));
        for (uint32_t height = chunkFirst; height <= chunkLast && !stop; ++height) {
          verifyBlock(height);
        }
        if (!stop) {
          ledger.markDone(chunk);
        }
      }
    } catch (...) {
      std::lock_guard<std::mutex> lock(errorMutex);
      if (!error) {
        error = std::current_exception();
      }
      stop = true;
    }
  }
};

std::string progressLine(const VerificationRun& run, uint64_t totalBlocks) {
  const uint64_t resumeHeight = std::min<uint64_t>(run.ledger.resumeHeight(), uint64_t(run.lastHeight) + 1);
  return "verified " + std::to_string(run.blocks.load()) + " of " + std::to_string(totalBlocks) +
         " blocks; every block below height " + std::to_string(resumeHeight) + " is done (resume with --from " +
         std::to_string(resumeHeight) + ")";
}

unsigned workerCount(unsigned requested) {
  if (requested != 0) {
    return requested;
  }
  return std::max(1u, std::thread::hardware_concurrency());
}

} // namespace

const char* ringFailureName(RingFailureKind kind) {
  switch (kind) {
    case RingFailureKind::MemberUnresolved: return "ring-member-unresolved";
    case RingFailureKind::KeyImageInvalid: return "key-image-invalid";
    case RingFailureKind::RingSignatureInvalid: return "ring-signature-invalid";
    case RingFailureKind::KeyImageReused: return "key-image-reused";
  }
  return "unknown";
}

bool VerifyTotals::isPartial() const {
  return firstHeight > 0 || lastHeight < tipHeight;
}

uint64_t VerifyTotals::failureCount() const {
  uint64_t count = 0;
  for (const auto& entry : failures) {
    count += entry.second;
  }
  return count;
}

VerifyTotals verifyRingSignatures(LocalBlockSource& source, const Currency& currency, const VerifyOptions& options,
                                  const RingFailureReporter& reportFailure, const ProgressReporter& reportProgress) {
  VerifyTotals totals;
  if (source.blockCount() == 0) {
    throw std::runtime_error("the data directory holds no blocks");
  }
  const uint32_t lastHeight = static_cast<uint32_t>(std::min<uint64_t>(options.toHeight, source.blockCount() - 1));
  if (options.fromHeight > lastHeight) {
    throw std::runtime_error("--from " + std::to_string(options.fromHeight) + " is beyond the stored chain, which ends at height " +
                             std::to_string(lastHeight));
  }
  totals.firstHeight = options.fromHeight;
  totals.lastHeight = lastHeight;
  totals.tipHeight = static_cast<uint32_t>(source.blockCount() - 1);
  totals.tipHash = readBlockContents(source, totals.tipHeight).hash;
  totals.unindexedBytes = source.unindexedBytes();

  ChainChecks checks{currency, {}, 0};
  if (!currency.isTestnet()) {
    for (const CheckpointData& checkpoint : CHECKPOINTS) {
      Crypto::Hash hash;
      if (!Common::podFromHex(checkpoint.blockId, hash)) {
        throw std::runtime_error(std::string("the built-in checkpoint at height ") + std::to_string(checkpoint.height) +
                                 " is not a block hash");
      }
      checks.checkpointsByHeight[checkpoint.height] = hash;
    }
  }
  for (const ExpectedBlockHash& checkpoint : options.checkpoints) {
    checks.checkpointsByHeight[checkpoint.height] = checkpoint.hash;
  }

  if (options.fromHeight > 0) {
    reportProgress("heights 0 to " + std::to_string(options.fromHeight - 1) +
                   " are linked and indexed for reference, but their ring signatures are not checked in this run");
  }
  reportProgress("indexing outputs and key images from height 0 to " + std::to_string(lastHeight));
  if (options.census) {
    totals.census = std::make_shared<OutputCensus>(currency, lastHeight);
  }
  ChainIndex index = buildChainIndex(source, lastHeight, checks, reportProgress, totals.census.get());
  totals.checkpointsChecked = checks.checkpointsChecked;

  VerificationRun run(source, index, options, lastHeight, reportFailure);
  for (const RingFailure& failure : index.reusedKeyImages) {
    if (failure.height >= options.fromHeight) {
      run.recordFailures({failure});
    }
  }

  const uint64_t totalBlocks = static_cast<uint64_t>(lastHeight) - options.fromHeight + 1;
  const unsigned workers = workerCount(options.threads);
  reportProgress("verifying heights " + std::to_string(options.fromHeight) + " to " + std::to_string(lastHeight) + " on " +
                 std::to_string(workers) + " threads");
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < workers; ++i) {
    threads.emplace_back([&run] { run.work(); });
  }
  auto lastReport = std::chrono::steady_clock::now();
  while (run.blocks.load() < totalBlocks && !run.stop) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (std::chrono::steady_clock::now() - lastReport >= PROGRESS_INTERVAL) {
      reportProgress(progressLine(run, totalBlocks));
      lastReport = std::chrono::steady_clock::now();
    }
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  if (run.error) {
    std::rethrow_exception(run.error);
  }
  reportProgress(progressLine(run, totalBlocks));

  totals.blocks = run.blocks.load();
  totals.transactions = run.transactions.load();
  totals.keyInputs = run.keyInputs.load();
  totals.failures = run.failures;
  return totals;
}

int runRingSignatureVerification(const std::string& dataDir, const Currency& currency, const VerifyOptions& options,
                                 std::ostream& out, std::ostream& err) {
  try {
    LocalBlockSource source(dataDir, currency);
    const VerifyTotals totals = verifyRingSignatures(
        source, currency, options,
        [&out](const RingFailure& failure) {
          out << "height=" << failure.height << " block=" << Common::podToHex(failure.blockHash)
              << " tx=" << Common::podToHex(failure.txHash) << " input=" << failure.inputIndex
              << " failure=" << ringFailureName(failure.kind) << " detail=\"" << failure.detail << "\"\n";
        },
        [&err](const std::string& message) { err << message << "\n"; });
    if (totals.unindexedBytes != 0) {
      err << "warning: blocks.dat holds " << totals.unindexedBytes
          << " bytes after the last block that blockindexes.dat lists; they were not read and a node that popped blocks leaves such bytes\n";
    }
    out << "blocks=" << totals.blocks << " transactions=" << totals.transactions << " key_inputs=" << totals.keyInputs;
    for (const auto& entry : totals.failures) {
      out << " " << ringFailureName(entry.first) << "=" << entry.second;
    }
    out << " checkpoints_matched=" << totals.checkpointsChecked << " tip_height=" << totals.tipHeight
        << " tip_hash=" << Common::podToHex(totals.tipHash);
    if (totals.isPartial()) {
      out << " partial range_checked=" << totals.firstHeight << "-" << totals.lastHeight << " stored_range=0-" << totals.tipHeight;
    }
    out << "\n";
    if (totals.census) {
      totals.census->print(out);
    }
    if (totals.failureCount() != 0) {
      return EXIT_FAILURES;
    }
    return totals.isPartial() ? EXIT_CLEAN_BUT_PARTIAL : EXIT_CLEAN;
  } catch (const std::exception& e) {
    err << "ring signature verification failed: " << e.what() << "\n";
    return EXIT_INCOMPLETE_RUN;
  }
}

} // namespace CryptoNote
