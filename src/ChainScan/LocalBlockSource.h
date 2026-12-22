// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "ChainScanner.h"

namespace CryptoNote {

// Reads a node's blocks.dat and blockindexes.dat. Both files are opened for
// reading only; a missing or short file is an error and nothing is created.
class LocalBlockSource : public IBlockSource {
public:
  LocalBlockSource(const std::string& dataDir, const Currency& currency);

  BlockBatch blocksFrom(const Crypto::Hash& knownHash) override;
  Crypto::Hash hashAt(uint32_t height) override;

  uint64_t blockCount() const { return m_itemSizes.size(); }
  block_complete_entry blockEntryAt(uint64_t height) { return readBlock(height); }
  uint64_t unindexedBytes() const { return m_unindexedBytes; }

private:
  block_complete_entry readBlock(uint64_t height);

  static constexpr uint64_t BATCH_BLOCKS = 100;

  const Currency& m_currency;
  std::ifstream m_items;
  std::mutex m_readMutex;
  std::vector<uint32_t> m_itemSizes;
  std::vector<uint64_t> m_itemOffsets;
  uint64_t m_indexedBytes = 0;
  uint64_t m_unindexedBytes = 0;
  std::map<std::string, uint64_t> m_heightsByHash;
};

} // namespace CryptoNote
