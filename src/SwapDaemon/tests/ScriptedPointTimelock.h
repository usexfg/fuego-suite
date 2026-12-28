// Copyright (c) 2017-2026 Fuego Developers
//
// What a scripted JSON-RPC node needs to stand in for a chain with the pinned
// PointTimelock: its runtime code and a point lock on the generator point.

#pragma once

#include "SwapDaemon/SwapTypes.h"

#include <fstream>
#include <sstream>
#include <string>

namespace XfgSwap {
namespace ScriptedEvm {

static const char* const GENERATOR_POINT_HEX = "0279be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
static const char* const GENERATOR_ADDRESS = "0x7e5f4552091a69125d5dfcb7b8c2659029395bdf";

inline std::string pinnedRuntimeCode() {
  std::ifstream in(FUEGO_EVM_ARTIFACT_DIR "/PointTimelock_sol_PointTimelock.bin-runtime");
  std::stringstream buffer;
  buffer << in.rdbuf();
  std::string hex = buffer.str();
  while (!hex.empty() && (hex.back() == '\n' || hex.back() == '\r')) hex.pop_back();
  return "0x" + hex;
}

inline void usePointLock(SwapParams& params) {
  params.lockType = SwapLockType::PTLC;
  params.secpPubHex = GENERATOR_POINT_HEX;
}

inline std::string word(uint64_t value) {
  std::ostringstream out;
  out << std::hex << value;
  const std::string digits = out.str();
  return std::string(64 - digits.size(), '0') + digits;
}

inline std::string addressWord(const std::string& address) {
  return std::string(24, '0') + address.substr(2);
}

}  // namespace ScriptedEvm
}  // namespace XfgSwap
