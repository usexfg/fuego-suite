// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include "NoteDenominations.h"

#include <algorithm>

#include "CryptoNoteConfig.h"

namespace CryptoNote {

const std::vector<uint64_t>& noteDenominations(AssetType asset) {
  static const std::vector<uint64_t> none;
  switch (asset) {
    case AssetType::XFG:  return parameters::XFG_NOTE_DENOMINATIONS;
    case AssetType::HEAT: return parameters::HEAT_NOTE_DENOMINATIONS;
    default:              return none;
  }
}

uint64_t smallestNote(AssetType asset) {
  const auto& notes = noteDenominations(asset);
  return notes.empty() ? 0 : notes.back();
}

bool isCanonicalNote(AssetType asset, uint64_t amount) {
  const auto& notes = noteDenominations(asset);
  return std::find(notes.begin(), notes.end(), amount) != notes.end();
}

uint64_t roundDownToSmallestNote(AssetType asset, uint64_t amount) {
  const uint64_t unit = smallestNote(asset);
  return unit == 0 ? 0 : amount - amount % unit;
}

uint64_t splitIntoNotes(AssetType asset, uint64_t amount, std::vector<uint64_t>& notes) {
  for (uint64_t note : noteDenominations(asset)) {
    const uint64_t count = amount / note;
    notes.insert(notes.end(), count, note);
    amount -= count * note;
  }
  return amount;
}

bool isNoteSplitOf(AssetType asset, uint64_t amount, const std::vector<uint64_t>& ascendingAmounts) {
  size_t unmatched = ascendingAmounts.size();
  for (uint64_t note : noteDenominations(asset)) {
    const uint64_t count = amount / note;
    if (count > unmatched) return false;
    for (uint64_t i = 0; i < count; ++i) {
      if (ascendingAmounts[--unmatched] != note) return false;
    }
    amount -= count * note;
  }
  return amount == 0 && unmatched == 0;
}

uint64_t payableInNotes(AssetType asset, uint64_t amount, size_t maxNotes) {
  std::vector<uint64_t> notes;
  splitIntoNotes(asset, amount, notes);
  uint64_t payable = 0;
  for (size_t i = 0; i < notes.size() && i < maxNotes; ++i) {
    payable += notes[i];
  }
  return payable;
}

} // namespace CryptoNote
