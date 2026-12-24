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

#include "SwapDaemon/SwapFee.h"

#include <cstring>
#include <limits>
#include <numeric>

#include "Common/StringTools.h"
#include "CryptoNoteConfig.h"
#include "SwapDaemon/SwapNoteEscrow.h"
#include "crypto/crypto.h"

namespace XfgSwap {

namespace {

constexpr char FEE_ID_DOMAIN[] = "fuego-swap-fee-id-v1";
constexpr char LEAF_DOMAIN[] = "fuego-swap-fee-leaf-v1";
constexpr char NODE_DOMAIN[] = "fuego-swap-fee-node-v1";
constexpr char ROOT_DOMAIN[] = "fuego-swap-fee-root-v1";

class Preimage {
public:
  template <size_t N>
  explicit Preimage(const char (&domain)[N]) : m_bytes(domain, domain + N - 1) {}

  Preimage& add(const Crypto::Hash& hash) {
    m_bytes.insert(m_bytes.end(), hash.data, hash.data + sizeof(hash.data));
    return *this;
  }
  Preimage& add(uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) m_bytes.push_back(static_cast<uint8_t>(value >> shift));
    return *this;
  }
  Preimage& add(const std::string& text) {
    m_bytes.insert(m_bytes.end(), text.begin(), text.end());
    return *this;
  }
  Crypto::Hash hash() const { return Crypto::cn_fast_hash(m_bytes.data(), m_bytes.size()); }

private:
  std::vector<uint8_t> m_bytes;
};

bool sameHash(const Crypto::Hash& a, const Crypto::Hash& b) { return std::memcmp(a.data, b.data, sizeof(a.data)) == 0; }

bool parentOf(const SwapFeeNode& left, const SwapFeeNode& right, SwapFeeNode& parent) {
  if (left.sum > std::numeric_limits<uint64_t>::max() - right.sum) return false;
  parent.sum = left.sum + right.sum;
  parent.hash = Preimage(NODE_DOMAIN).add(left.hash).add(left.sum).add(right.hash).add(right.sum).hash();
  return true;
}

size_t uniformBelow(size_t bound) {
  const uint64_t limit = std::numeric_limits<uint64_t>::max() - std::numeric_limits<uint64_t>::max() % bound;
  uint64_t value = 0;
  do {
    value = Crypto::rand<uint64_t>();
  } while (value >= limit);
  return static_cast<size_t>(value % bound);
}

uint64_t roundStep(uint64_t amount) {
  uint64_t step = 1;
  while (amount / step >= 100) step *= 10;
  return step < SWAP_NOTE_UNIT ? SWAP_NOTE_UNIT : step;
}

}  // namespace

uint64_t swapProtocolFee(uint64_t xfgAmount) {
  return xfgAmount / CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR * (2 * CryptoNote::parameters::SWAP_FEE_RATE_BPS) +
         xfgAmount % CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR * (2 * CryptoNote::parameters::SWAP_FEE_RATE_BPS) /
             CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR;
}

AtomicAmount counterChainFeePart(const AtomicAmount& ctrAmount) {
  const AtomicAmount divisor = CryptoNote::parameters::SWAP_FEE_RATE_DIVISOR;
  const AtomicAmount rate = CryptoNote::parameters::SWAP_FEE_RATE_BPS;
  const AtomicAmount remainder = ctrAmount % divisor * rate;
  return ctrAmount / divisor * rate + remainder / divisor + (remainder % divisor != 0 ? 1 : 0);
}

bool counterChainLockAmount(const AtomicAmount& ctrAmount, AtomicAmount& total) {
  const AtomicAmount part = counterChainFeePart(ctrAmount);
  if (ctrAmount > (std::numeric_limits<AtomicAmount>::max)() - part) return false;
  total = ctrAmount + part;
  return true;
}

bool isRoundSwapAmount(uint64_t xfgAmount) {
  std::vector<uint64_t> notes;
  return xfgAmount != 0 && xfgAmount % roundStep(xfgAmount) == 0 && planSwapNotes(xfgAmount, notes);
}

void nearestRoundSwapAmounts(uint64_t xfgAmount, uint64_t& below, uint64_t& above) {
  if (xfgAmount > maxSwapAmount()) {
    below = maxSwapAmount();
    above = 0;
    return;
  }
  const uint64_t step = roundStep(xfgAmount);
  below = xfgAmount - xfgAmount % step;
  if (below == xfgAmount) below = below >= step ? below - roundStep(below - 1) : 0;
  above = xfgAmount - xfgAmount % step;
  above += step;
  while (below != 0 && !isRoundSwapAmount(below)) below -= roundStep(below - 1);
  while (above <= maxSwapAmount() && !isRoundSwapAmount(above)) above += roundStep(above);
  if (above > maxSwapAmount()) above = 0;
}

std::string swapAmountRefusal(uint64_t xfgAmount, uint64_t claimFeeFloor) {
  uint64_t below = 0;
  uint64_t above = 0;
  if (xfgAmount > maxSwapAmount()) {
    return "A swap amount is at most " + std::to_string(maxSwapAmount()) + " atomic units; " +
           std::to_string(xfgAmount) + " is above that";
  }
  if (!isRoundSwapAmount(xfgAmount)) {
    nearestRoundSwapAmounts(xfgAmount, below, above);
    return "A swap amount has at most two significant digits; " + std::to_string(xfgAmount) +
           " atomic units does not. Nearest allowed amounts: " +
           (below == 0 ? "none below" : std::to_string(below) + " below") + ", " +
           (above == 0 ? "none above" : std::to_string(above) + " above");
  }
  if (xfgAmount <= claimFeeFloor) {
    return "A swap of " + std::to_string(xfgAmount) + " atomic units cannot pay the " +
           std::to_string(claimFeeFloor) + " network fee of its claim";
  }
  return "";
}

Crypto::Hash swapFeeId(const std::string& swapId) { return Preimage(FEE_ID_DOMAIN).add(swapId).hash(); }

Crypto::Hash swapFeeLeafHash(const Crypto::Hash& feeId, uint64_t fee, const Crypto::Hash& salt) {
  return Preimage(LEAF_DOMAIN).add(feeId).add(fee).add(salt).hash();
}

bool buildSwapFeeBatch(const std::vector<SwapFeeMember>& members, SwapFeeBatch& batch) {
  if (members.empty() || members.size() > SWAP_FEE_BATCH_CAPACITY) return false;

  std::array<size_t, SWAP_FEE_BATCH_CAPACITY> positions;
  std::iota(positions.begin(), positions.end(), size_t(0));
  for (size_t i = positions.size() - 1; i > 0; --i) std::swap(positions[i], positions[uniformBelow(i + 1)]);

  std::array<SwapFeeMember, SWAP_FEE_BATCH_CAPACITY> leaves;
  for (SwapFeeMember& leaf : leaves) leaf.feeId = Crypto::rand<Crypto::Hash>();
  for (size_t i = 0; i < members.size(); ++i) leaves[positions[i]] = members[i];

  std::vector<std::vector<SwapFeeNode>> levels(SWAP_FEE_BATCH_DEPTH + 1);
  std::array<Crypto::Hash, SWAP_FEE_BATCH_CAPACITY> salts;
  for (size_t i = 0; i < leaves.size(); ++i) {
    salts[i] = Crypto::rand<Crypto::Hash>();
    levels[0].push_back({swapFeeLeafHash(leaves[i].feeId, leaves[i].fee, salts[i]), leaves[i].fee});
  }
  for (size_t depth = 0; depth < SWAP_FEE_BATCH_DEPTH; ++depth) {
    for (size_t i = 0; i < levels[depth].size(); i += 2) {
      SwapFeeNode parent;
      if (!parentOf(levels[depth][i], levels[depth][i + 1], parent)) return false;
      levels[depth + 1].push_back(parent);
    }
  }

  batch = SwapFeeBatch();
  batch.total = levels[SWAP_FEE_BATCH_DEPTH][0].sum;
  batch.rootHash = levels[SWAP_FEE_BATCH_DEPTH][0].hash;
  for (size_t i = 0; i < members.size(); ++i) {
    SwapFeeProof proof;
    std::memset(&proof.feeTxHash, 0, sizeof(proof.feeTxHash));
    proof.position = static_cast<uint32_t>(positions[i]);
    proof.salt = salts[positions[i]];
    size_t at = positions[i];
    for (size_t depth = 0; depth < SWAP_FEE_BATCH_DEPTH; ++depth, at /= 2) proof.siblings[depth] = levels[depth][at ^ 1];
    batch.proofs.push_back(proof);
  }
  return true;
}

std::string encodeSwapFeeProof(const SwapFeeProof& proof) {
  std::vector<uint8_t> bytes(proof.feeTxHash.data, proof.feeTxHash.data + 32);
  for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<uint8_t>(proof.position >> shift));
  bytes.insert(bytes.end(), proof.salt.data, proof.salt.data + 32);
  for (const SwapFeeNode& sibling : proof.siblings) {
    bytes.insert(bytes.end(), sibling.hash.data, sibling.hash.data + 32);
    for (int shift = 0; shift < 64; shift += 8) bytes.push_back(static_cast<uint8_t>(sibling.sum >> shift));
  }
  return Common::toHex(bytes.data(), bytes.size());
}

bool decodeSwapFeeProof(const std::string& hex, SwapFeeProof& proof) {
  std::vector<uint8_t> bytes;
  if (hex.size() != SWAP_FEE_PROOF_HEX || !Common::fromHex(hex, bytes)) return false;
  const uint8_t* at = bytes.data();
  const auto take = [&at](void* out, size_t size) {
    std::memcpy(out, at, size);
    at += size;
  };
  const auto integer = [&at](int width) {
    uint64_t value = 0;
    for (int i = 0; i < width; ++i) value |= static_cast<uint64_t>(*at++) << (8 * i);
    return value;
  };
  take(proof.feeTxHash.data, 32);
  proof.position = static_cast<uint32_t>(integer(4));
  take(proof.salt.data, 32);
  for (SwapFeeNode& sibling : proof.siblings) {
    take(sibling.hash.data, 32);
    sibling.sum = integer(8);
  }
  return true;
}

Crypto::Hash swapFeeBinding(const Crypto::Hash& networkId, const Crypto::Hash& rootHash, uint64_t total) {
  return Preimage(ROOT_DOMAIN).add(networkId).add(rootHash).add(total).hash();
}

bool swapFeeRoot(const SwapFeeProof& proof, const Crypto::Hash& feeId, uint64_t fee, SwapFeeNode& root) {
  if (proof.position >= SWAP_FEE_BATCH_CAPACITY) return false;
  SwapFeeNode node{swapFeeLeafHash(feeId, fee, proof.salt), fee};
  size_t at = proof.position;
  for (size_t depth = 0; depth < SWAP_FEE_BATCH_DEPTH; ++depth, at /= 2) {
    const SwapFeeNode& sibling = proof.siblings[depth];
    SwapFeeNode parent;
    if (!(at % 2 == 0 ? parentOf(node, sibling, parent) : parentOf(sibling, node, parent))) return false;
    node = parent;
  }
  root = node;
  return true;
}

std::string swapFeeProofRefusal(const SwapFeeProof& proof, const std::string& swapId, uint64_t xfgAmount,
                                const Crypto::Hash& networkId, const SwapFeeTransaction& transaction) {
  if (!transaction.hasFee) return "the fee transaction carries no AuntPoL fee";
  if (transaction.blockMajorVersion < CryptoNote::BLOCK_MAJOR_VERSION_11)
    return "the fee transaction is not in a v11 block";
  if (transaction.confirmations < SWAP_FEE_CONFIRMATIONS) return "the fee transaction is not confirmed yet";
  SwapFeeNode root;
  if (!swapFeeRoot(proof, swapFeeId(swapId), swapProtocolFee(xfgAmount), root))
    return "the fee proof does not form a tree";
  if (root.sum != transaction.amount) return "the fee paid is not the sum of the batch";
  if (!sameHash(swapFeeBinding(networkId, root.hash, root.sum), transaction.binding))
    return "the fee transaction does not commit to this swap's fee";
  return "";
}

}  // namespace XfgSwap
