#pragma once

#include <cstdint>

namespace Release11013 {

// The input tags getVariantValue (src/CryptoNoteCore/CryptoNoteSerialization.cpp at tag 1.10.13)
// parses; every other tag throws "Unknown variant tag", so 1.10.13 cannot read such a transaction.
inline bool inputTagParses(uint8_t tag) {
  switch (tag) {
    case 0xff:
    case 0x2:
    case 0x3:
    case 0x4:
    case 0x5:
    case 0x8:
      return true;
    default:
      return false;
  }
}

}  // namespace Release11013
