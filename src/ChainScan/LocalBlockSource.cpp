// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "LocalBlockSource.h"

#include <stdexcept>

#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Serialization/ISerializer.h"
#include "Serialization/SerializationOverloads.h"

namespace CryptoNote {

namespace {

struct StoredTransaction {
  Transaction tx;
  std::vector<uint32_t> globalOutputIndexes;

  void serialize(ISerializer& s) {
    s(tx, "tx");
    s(globalOutputIndexes, "indexes");
  }
};

// Field order of Blockchain::BlockEntry, the item type of blocks.dat.
struct StoredBlock {
  Block block;
  uint32_t height = 0;
  uint64_t cumulativeSize = 0;
  uint64_t cumulativeDifficulty = 0;
  uint64_t alreadyGeneratedCoins = 0;
  std::vector<StoredTransaction> transactions;

  void serialize(ISerializer& s) {
    s(block, "block");
    s(height, "height");
    s(cumulativeSize, "block_cumulative_size");
    s(cumulativeDifficulty, "cumulative_difficulty");
    s(alreadyGeneratedCoins, "already_generated_coins");
    s(transactions, "transactions");
  }
};

std::string joinPath(const std::string& dir, const std::string& name) {
  if (dir.empty() || dir.back() == '/' || dir.back() == '\\') {
    return dir + name;
  }
  return dir + "/" + name;
}

std::vector<uint32_t> readItemSizes(const std::string& path) {
  std::ifstream indexes(path, std::ios::in | std::ios::binary);
  if (!indexes) {
    throw std::runtime_error("cannot open " + path);
  }
  uint64_t count = 0;
  indexes.read(reinterpret_cast<char*>(&count), sizeof count);
  if (!indexes) {
    throw std::runtime_error(path + " is shorter than its header");
  }
  std::vector<uint32_t> sizes;
  for (uint64_t i = 0; i < count; ++i) {
    uint32_t size = 0;
    indexes.read(reinterpret_cast<char*>(&size), sizeof size);
    if (!indexes) {
      throw std::runtime_error(path + " ends before block " + std::to_string(i));
    }
    sizes.push_back(size);
  }
  return sizes;
}

} // namespace

LocalBlockSource::LocalBlockSource(const std::string& dataDir, const Currency& currency) : m_currency(currency) {
  const std::string itemsPath = joinPath(dataDir, currency.blocksFileName());
  m_itemSizes = readItemSizes(joinPath(dataDir, currency.blockIndexesFileName()));
  m_items.open(itemsPath, std::ios::in | std::ios::binary);
  if (!m_items) {
    throw std::runtime_error("cannot open " + itemsPath);
  }
  uint64_t offset = 0;
  for (uint32_t size : m_itemSizes) {
    m_itemOffsets.push_back(offset);
    offset += size;
  }
  m_items.seekg(0, std::ios::end);
  const uint64_t fileSize = static_cast<uint64_t>(m_items.tellg());
  if (fileSize < offset) {
    throw std::runtime_error(itemsPath + " is shorter than blockindexes.dat describes");
  }
  m_indexedBytes = offset;
  m_unindexedBytes = fileSize - offset;
  m_items.seekg(0);
}

block_complete_entry LocalBlockSource::readBlock(uint64_t height) {
  if (height >= m_itemSizes.size()) {
    throw std::runtime_error("height " + std::to_string(height) + " is beyond the stored chain");
  }
  BinaryArray raw(m_itemSizes[height]);
  {
    std::lock_guard<std::mutex> lock(m_readMutex);
    m_items.clear();
    m_items.seekg(m_itemOffsets[height]);
    m_items.read(reinterpret_cast<char*>(raw.data()), raw.size());
    if (!m_items) {
      throw std::runtime_error("cannot read block " + std::to_string(height));
    }
  }
  StoredBlock stored;
  if (!fromBinaryArray(stored, raw)) {
    throw std::runtime_error("stored block " + std::to_string(height) + " does not parse");
  }
  if (stored.transactions.empty()) {
    throw std::runtime_error("stored block " + std::to_string(height) + " holds no coinbase entry");
  }
  block_complete_entry entry;
  entry.block = Common::asString(toBinaryArray(stored.block));
  for (size_t i = 1; i < stored.transactions.size(); ++i) {
    entry.txs.push_back(Common::asString(toBinaryArray(stored.transactions[i].tx)));
  }
  return entry;
}

Crypto::Hash LocalBlockSource::hashAt(uint32_t height) {
  Block block;
  if (!fromBinaryArray(block, Common::asBinaryArray(readBlock(height).block))) {
    throw std::runtime_error("stored block " + std::to_string(height) + " does not reparse");
  }
  const Crypto::Hash hash = get_block_hash(block);
  m_heightsByHash[Common::podToHex(hash)] = height;
  return hash;
}

BlockBatch LocalBlockSource::blocksFrom(const Crypto::Hash& knownHash) {
  uint64_t start = 0;
  if (knownHash != m_currency.genesisBlockHash()) {
    const auto known = m_heightsByHash.find(Common::podToHex(knownHash));
    if (known == m_heightsByHash.end()) {
      throw std::runtime_error("scan asked for a block this source did not hand out");
    }
    start = known->second;
  }
  BlockBatch batch;
  batch.startHeight = start;
  batch.chainHeight = m_itemSizes.size();
  const uint64_t end = std::min<uint64_t>(m_itemSizes.size(), start + BATCH_BLOCKS);
  for (uint64_t height = start; height < end; ++height) {
    batch.blocks.push_back(readBlock(height));
  }
  if (!batch.blocks.empty()) {
    hashAt(static_cast<uint32_t>(end - 1));
  }
  return batch;
}

} // namespace CryptoNote
