// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include "UsableRingOutputs.h"

#include "../Serialization/ISerializer.h"
#include "../Serialization/SerializationOverloads.h"

namespace CryptoNote {

void UsableRingOutputs::clear() {
  m_heights.clear();
}

void UsableRingOutputs::add(const UsableRingOutput& output) {
  Heights& heights = m_heights[output.index];
  if (output.delayed) {
    ++heights.delayed[output.usableFrom];
  } else {
    heights.inOrder.push_back(output.usableFrom);
  }
}

void UsableRingOutputs::remove(const UsableRingOutput& output) {
  auto it = m_heights.find(output.index);
  if (it == m_heights.end()) return;
  Heights& heights = it->second;
  if (output.delayed) {
    auto delayed = heights.delayed.find(output.usableFrom);
    if (delayed != heights.delayed.end() && --delayed->second == 0) heights.delayed.erase(delayed);
  } else if (!heights.inOrder.empty()) {
    heights.inOrder.pop_back();
  }
  if (heights.inOrder.empty() && heights.delayed.empty()) m_heights.erase(it);
}

uint64_t UsableRingOutputs::count(const SpendIndex& index, uint32_t height, uint64_t limit) const {
  auto it = m_heights.find(index);
  if (it == m_heights.end()) return 0;
  uint64_t usable = 0;
  for (size_t i = 0; i < it->second.inOrder.size() && usable < limit && it->second.inOrder[i] <= height; ++i) {
    ++usable;
  }
  for (const auto& delayed : it->second.delayed) {
    if (usable >= limit || delayed.first > height) break;
    usable += delayed.second;
  }
  return usable < limit ? usable : limit;
}

bool UsableRingOutputs::operator==(const UsableRingOutputs& other) const {
  if (m_heights.size() != other.m_heights.size()) return false;
  auto theirs = other.m_heights.begin();
  for (const auto& ours : m_heights) {
    if (!(ours.first == theirs->first) || ours.second.inOrder != theirs->second.inOrder ||
        ours.second.delayed != theirs->second.delayed) {
      return false;
    }
    ++theirs;
  }
  return true;
}

void UsableRingOutputs::Entry::serialize(ISerializer& s) {
  s(kind, "kind");
  s(asset, "asset");
  s(amount, "amount");
  s(inOrder, "in_order");
  s(delayedFrom, "delayed_from");
  s(delayedCount, "delayed_count");
}

void UsableRingOutputs::serialize(ISerializer& s) {
  std::vector<Entry> entries;
  if (s.type() == ISerializer::OUTPUT) {
    for (const auto& heights : m_heights) {
      Entry entry;
      entry.kind = static_cast<uint8_t>(heights.first.kind);
      entry.asset = static_cast<uint8_t>(heights.first.asset);
      entry.amount = heights.first.amount;
      entry.inOrder = heights.second.inOrder;
      for (const auto& delayed : heights.second.delayed) {
        entry.delayedFrom.push_back(delayed.first);
        entry.delayedCount.push_back(delayed.second);
      }
      entries.push_back(std::move(entry));
    }
  }
  s(entries, "entries");
  if (s.type() == ISerializer::INPUT) {
    m_heights.clear();
    for (Entry& entry : entries) {
      Heights& heights = m_heights[SpendIndex{static_cast<SpendIndexKind>(entry.kind),
                                              static_cast<AssetType>(entry.asset), entry.amount}];
      heights.inOrder = std::move(entry.inOrder);
      for (size_t i = 0; i < entry.delayedFrom.size() && i < entry.delayedCount.size(); ++i) {
        heights.delayed[entry.delayedFrom[i]] = entry.delayedCount[i];
      }
    }
  }
}

}  // namespace CryptoNote
