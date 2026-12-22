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
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "SwapDaemon/SwapTypes.h"
#include "crypto/hash.h"

namespace XfgSwap {

constexpr size_t SWAP_FEE_BATCH_DEPTH = 6;
constexpr size_t SWAP_FEE_BATCH_CAPACITY = size_t(1) << SWAP_FEE_BATCH_DEPTH;
constexpr uint32_t SWAP_FEE_CONFIRMATIONS = 2;

uint64_t swapProtocolFee(uint64_t xfgAmount);

AtomicAmount counterChainFeePart(const AtomicAmount& ctrAmount);
bool counterChainLockAmount(const AtomicAmount& ctrAmount, AtomicAmount& total);

bool isRoundSwapAmount(uint64_t xfgAmount);
void nearestRoundSwapAmounts(uint64_t xfgAmount, uint64_t& below, uint64_t& above);
std::string swapAmountRefusal(uint64_t xfgAmount, uint64_t claimFeeFloor);

Crypto::Hash swapFeeId(const std::string& swapId);
Crypto::Hash swapFeeLeafHash(const Crypto::Hash& feeId, uint64_t fee, const Crypto::Hash& salt);

struct SwapFeeNode {
  Crypto::Hash hash;
  uint64_t sum = 0;
};

struct SwapFeeProof {
  Crypto::Hash feeTxHash;
  uint32_t position = 0;
  Crypto::Hash salt;
  std::array<SwapFeeNode, SWAP_FEE_BATCH_DEPTH> siblings{};
};

struct SwapFeeMember {
  Crypto::Hash feeId;
  uint64_t fee = 0;
};

struct SwapFeeBatch {
  uint64_t total = 0;
  Crypto::Hash rootHash;
  std::vector<SwapFeeProof> proofs;
};

bool buildSwapFeeBatch(const std::vector<SwapFeeMember>& members, SwapFeeBatch& batch);

Crypto::Hash swapFeeBinding(const Crypto::Hash& networkId, const Crypto::Hash& rootHash, uint64_t total);

bool swapFeeRoot(const SwapFeeProof& proof, const Crypto::Hash& feeId, uint64_t fee, SwapFeeNode& root);

std::string encodeSwapFeeProof(const SwapFeeProof& proof);
bool decodeSwapFeeProof(const std::string& hex, SwapFeeProof& proof);
constexpr size_t SWAP_FEE_PROOF_HEX = 2 * (32 + 4 + 32 + SWAP_FEE_BATCH_DEPTH * (32 + 8));

struct SwapFeeTransaction {
  uint32_t confirmations = 0;
  uint8_t blockMajorVersion = 0;
  bool hasFee = false;
  uint64_t amount = 0;
  Crypto::Hash binding;
};

std::string swapFeeProofRefusal(const SwapFeeProof& proof, const std::string& swapId, uint64_t xfgAmount,
                                const Crypto::Hash& networkId, const SwapFeeTransaction& transaction);

}  // namespace XfgSwap
