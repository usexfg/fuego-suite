// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "AssetType.h"

namespace CryptoNote {

// Notes exist for XFG and HEAT only; LP shares are positions and have none.
const std::vector<uint64_t>& noteDenominations(AssetType asset);
uint64_t smallestNote(AssetType asset);
bool isCanonicalNote(AssetType asset, uint64_t amount);
uint64_t roundDownToSmallestNote(AssetType asset, uint64_t amount);

// Appends the fewest notes summing to the largest representable part of
// `amount` (largest first) and returns the remainder below the smallest note.
uint64_t splitIntoNotes(AssetType asset, uint64_t amount, std::vector<uint64_t>& notes);

// True when `ascendingAmounts` is exactly the split of `amount`, smallest note
// first. Walks the outputs instead of building the split, so its cost is bounded
// by their count whatever `amount` claims.
bool isNoteSplitOf(AssetType asset, uint64_t amount, const std::vector<uint64_t>& ascendingAmounts);

// The part of `amount` that the first `maxNotes` notes of its split pay.
uint64_t payableInNotes(AssetType asset, uint64_t amount, size_t maxNotes);

} // namespace CryptoNote
