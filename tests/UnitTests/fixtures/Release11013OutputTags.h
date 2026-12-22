#pragma once

#include <cstdint>

namespace Release11013 {

inline bool outputTagParses(uint8_t tag) {
  switch (tag) {
    case 0x2:
    case 0x3:
    case 0x4:
    case 0x5:
    case 0x6:
      return true;
    default:
      return false;
  }
}

}  // namespace Release11013
