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

// Both sides' protocol fee on a swap of `xfgAmount`, which the funder pays in XFG.
uint64_t swapProtocolFee(uint64_t xfgAmount);

// The claimer's half, paid to the funder on the counter chain, rounded up.
AtomicAmount counterChainFeePart(const AtomicAmount& ctrAmount);
bool counterChainLockAmount(const AtomicAmount& ctrAmount, AtomicAmount& total);

// A swap amount has at most two significant decimal digits and splits into at
// most MAX_SWAP_NOTES notes. `below` is 0 when no smaller amount is allowed.
bool isRoundSwapAmount(uint64_t xfgAmount);
void nearestRoundSwapAmounts(uint64_t xfgAmount, uint64_t& below, uint64_t& above);
// "" when the amount may be swapped, else a refusal naming the allowed neighbours.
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

// Members are placed at positions shuffled with the system RNG; every unused
// position holds a random id and salt with fee 0.
bool buildSwapFeeBatch(const std::vector<SwapFeeMember>& members, SwapFeeBatch& batch);

Crypto::Hash swapFeeBinding(const Crypto::Hash& networkId, const Crypto::Hash& rootHash, uint64_t total);

// Rebuilds the root from the proof for a leaf holding `feeId` and `fee`. False on
// a position outside the tree or a sum that overflows.
bool swapFeeRoot(const SwapFeeProof& proof, const Crypto::Hash& feeId, uint64_t fee, SwapFeeNode& root);

// The wire and storage form of a proof: fixed-width hex.
std::string encodeSwapFeeProof(const SwapFeeProof& proof);
bool decodeSwapFeeProof(const std::string& hex, SwapFeeProof& proof);
constexpr size_t SWAP_FEE_PROOF_HEX = 2 * (32 + 4 + 32 + SWAP_FEE_BATCH_DEPTH * (32 + 8));

// What the node reports of the transaction a proof names.
struct SwapFeeTransaction {
  uint32_t confirmations = 0;
  uint8_t blockMajorVersion = 0;
  bool hasFee = false;
  uint64_t amount = 0;
  Crypto::Hash binding;
};

// "" when the proof shows that the fee of this swap, exactly 2% of `xfgAmount`,
// is paid, confirmed, on chain.
std::string swapFeeProofRefusal(const SwapFeeProof& proof, const std::string& swapId, uint64_t xfgAmount,
                                const Crypto::Hash& networkId, const SwapFeeTransaction& transaction);

}  // namespace XfgSwap
