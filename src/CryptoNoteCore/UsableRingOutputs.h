// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "LegacySpendCap.h"

namespace CryptoNote {

class ISerializer;

struct UsableRingOutput {
  SpendIndex index;
  uint32_t usableFrom;
  // Usable later than the first height its depth allows: a height lock or an unmatured CD.
  bool delayed;
};

// Consensus state of the v11 ring minimum: for every index a ring draws from, the height each of
// its outputs counts from. Outputs that never count are not recorded. Pushed and popped with its
// transaction, so a query reads at most `limit` entries whatever the chain holds.
class UsableRingOutputs {
public:
  void clear();
  void add(const UsableRingOutput& output);
  void remove(const UsableRingOutput& output);
  // Outputs of the index usable in a block at `height`, counted up to `limit`.
  uint64_t count(const SpendIndex& index, uint32_t height, uint64_t limit) const;

  bool operator==(const UsableRingOutputs& other) const;
  void serialize(ISerializer& s);

  struct Entry {
    uint8_t kind = 0;
    uint8_t asset = 0;
    uint64_t amount = 0;
    std::vector<uint32_t> inOrder;
    std::vector<uint32_t> delayedFrom;
    std::vector<uint32_t> delayedCount;
    void serialize(ISerializer& s);
  };

private:
  struct Heights {
    // Ascending: outputs are pushed in block order and popped in reverse.
    std::vector<uint32_t> inOrder;
    std::map<uint32_t, uint32_t> delayed;
  };

  std::map<SpendIndex, Heights> m_heights;
};

}  // namespace CryptoNote
