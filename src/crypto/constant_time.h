// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.

#pragma once

#include <cstddef>
#include <string>

#include "hash.h"

namespace Crypto {

inline bool equalBytesWithoutEarlyExit(const unsigned char* left, const unsigned char* right, size_t length) {
  unsigned char accumulatedDifference = 0;
  for (size_t index = 0; index < length; ++index) {
    accumulatedDifference |= static_cast<unsigned char>(left[index] ^ right[index]);
  }
  return accumulatedDifference == 0;
}

inline bool secretsEqual(const std::string& presented, const std::string& expected) {
  const Hash presentedDigest = cn_fast_hash(presented.data(), presented.size());
  const Hash expectedDigest = cn_fast_hash(expected.data(), expected.size());
  return equalBytesWithoutEarlyExit(presentedDigest.data, expectedDigest.data, sizeof(presentedDigest.data));
}

}
