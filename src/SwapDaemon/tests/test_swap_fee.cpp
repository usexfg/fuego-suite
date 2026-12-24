// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#ifndef _WIN32
#include <sys/resource.h>
#endif

#include "CryptoNoteConfig.h"
#include "SwapDaemon/SwapFee.h"
#include "crypto/crypto.h"

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", label);
  }
}

constexpr uint64_t XFG = 10000000;

static bool sameHash(const Crypto::Hash& a, const Crypto::Hash& b) { return std::memcmp(a.data, b.data, 32) == 0; }

static void testAmounts() {
  check(swapProtocolFee(100 * XFG) == 2 * XFG, "the fee is two percent");
  check(swapProtocolFee(1000) == 20, "of a small amount too");
  check(counterChainFeePart(1000) == 10 && counterChainFeePart(1001) == 11 && counterChainFeePart(1) == 1,
        "the claimer's part is one percent rounded up");
  AtomicAmount total;
  check(counterChainLockAmount(1001, total) && total == 1012, "the lock is the amount plus that part");
  check(!counterChainLockAmount((std::numeric_limits<AtomicAmount>::max)(), total), "an overflowing lock is refused");
}

static void testRoundSizes() {
  check(isRoundSwapAmount(100 * XFG) && isRoundSwapAmount(15 * XFG) && isRoundSwapAmount(150000) &&
            isRoundSwapAmount(1000),
        "two significant digits are allowed");
  check(!isRoundSwapAmount(101 * XFG) && !isRoundSwapAmount(1500) && !isRoundSwapAmount(999) && !isRoundSwapAmount(0),
        "three digits, or below the smallest note, are not");
  uint64_t below = 0;
  uint64_t above = 0;
  nearestRoundSwapAmounts(101 * XFG, below, above);
  check(below == 100 * XFG && above == 110 * XFG, "the neighbours of 101 XFG");
  nearestRoundSwapAmounts(999000000, below, above);
  check(below == 990000000 && above == 1000000000, "the neighbour above may gain a digit");
  nearestRoundSwapAmounts(1500, below, above);
  check(below == 1000 && above == 2000, "below ten notes the step is the smallest note");
  nearestRoundSwapAmounts(10, below, above);
  check(below == 0 && above == 1000, "nothing is allowed below the smallest note");
  check(swapAmountRefusal(101 * XFG, 10000).find(std::to_string(100 * XFG) + " below") != std::string::npos,
        "the refusal names the allowed amounts");
  check(!swapAmountRefusal(10000, 10000).empty() && swapAmountRefusal(11000, 10000).empty(),
        "an amount the claim fee would consume is refused");
}

static void testTheAmountCap() {
#ifndef _WIN32
  const rlimit limit = {rlim_t(6000000) * 1024, rlim_t(6000000) * 1024};
  check(setrlimit(RLIMIT_AS, &limit) == 0, "memory limit set");
#endif
  check(maxSwapAmount() == 32000 * XFG && isRoundSwapAmount(32000 * XFG) && swapAmountRefusal(32000 * XFG, 10000).empty(),
        "thirty two of the largest note are allowed");
  for (const uint64_t amount : {33000 * XFG, 32000 * XFG + 1000, uint64_t(10000000000000000000ULL),
                                (std::numeric_limits<uint64_t>::max)() / 1000 * 1000}) {
    std::vector<uint64_t> notes;
    check(!planSwapNotes(amount, notes) && !isRoundSwapAmount(amount), "an amount above the cap has no split");
    check(swapAmountRefusal(amount, 10000).find("at most") != std::string::npos, "and is refused as too large");
    uint64_t below = 1;
    uint64_t above = 1;
    nearestRoundSwapAmounts(amount, below, above);
    check(below == 32000 * XFG && above == 0, "the only neighbour is the cap");
  }
  uint64_t below = 0;
  uint64_t above = 0;
  nearestRoundSwapAmounts(32000 * XFG - 1000, below, above);
  check(below == 31000 * XFG && above == 32000 * XFG, "the neighbours under the cap");
}

static SwapFeeTransaction paid(const SwapFeeBatch& batch, const Crypto::Hash& network) {
  SwapFeeTransaction transaction;
  transaction.confirmations = SWAP_FEE_CONFIRMATIONS;
  transaction.blockMajorVersion = CryptoNote::BLOCK_MAJOR_VERSION_11;
  transaction.hasFee = true;
  transaction.amount = batch.total;
  transaction.binding = swapFeeBinding(network, batch.rootHash, batch.total);
  return transaction;
}

static void testBatchProofs() {
  const Crypto::Hash network = Crypto::rand<Crypto::Hash>();
  const std::string first = "swap-one";
  const std::string second = "swap-two";
  const uint64_t firstAmount = 100 * XFG;
  const uint64_t secondAmount = 3 * XFG;
  SwapFeeBatch batch;
  check(buildSwapFeeBatch({{swapFeeId(first), swapProtocolFee(firstAmount)},
                           {swapFeeId(second), swapProtocolFee(secondAmount)}},
                          batch),
        "two swaps make one batch");
  check(batch.total == swapProtocolFee(firstAmount) + swapProtocolFee(secondAmount), "the batch pays the sum");
  const SwapFeeTransaction transaction = paid(batch, network);
  const SwapFeeProof& proof = batch.proofs[0];
  check(swapFeeProofRefusal(proof, first, firstAmount, network, transaction).empty(), "the first swap's proof holds");
  check(swapFeeProofRefusal(batch.proofs[1], second, secondAmount, network, transaction).empty(),
        "the second swap's proof holds");

  const auto refused = [&](const SwapFeeProof& candidate, const std::string& swap, uint64_t amount,
                           const SwapFeeTransaction& tx) {
    return !swapFeeProofRefusal(candidate, swap, amount, network, tx).empty();
  };
  SwapFeeTransaction bad = transaction;
  bad.amount -= 1;
  check(refused(proof, first, firstAmount, bad), "a wrong amount on chain");
  bad = transaction;
  bad.binding = Crypto::rand<Crypto::Hash>();
  check(refused(proof, first, firstAmount, bad), "a wrong binding");
  bad = transaction;
  bad.confirmations = SWAP_FEE_CONFIRMATIONS - 1;
  check(refused(proof, first, firstAmount, bad), "an unconfirmed fee transaction");
  bad = transaction;
  bad.blockMajorVersion = CryptoNote::BLOCK_MAJOR_VERSION_11 - 1;
  check(refused(proof, first, firstAmount, bad), "a fee transaction below v11");
  bad = transaction;
  bad.hasFee = false;
  check(refused(proof, first, firstAmount, bad), "a transaction without the fee tag");
  check(refused(batch.proofs[1], first, firstAmount, transaction), "another swap's leaf");
  check(refused(proof, first, 110 * XFG, transaction), "a leaf that pays less than two percent of this swap");
  check(!swapFeeProofRefusal(proof, first, firstAmount, Crypto::rand<Crypto::Hash>(), transaction).empty(),
        "another network");

  SwapFeeProof forged = proof;
  forged.siblings[3].sum += 1;
  bad = transaction;
  bad.amount += 1;
  check(refused(forged, first, firstAmount, bad), "a forged sibling sum, even when the amount matches it");
  forged = proof;
  forged.siblings[0].hash.data[0] ^= 1;
  check(refused(forged, first, firstAmount, transaction), "a forged sibling hash");
  forged = proof;
  forged.siblings[2].sum = std::numeric_limits<uint64_t>::max();
  SwapFeeNode root;
  check(!swapFeeRoot(forged, swapFeeId(first), swapProtocolFee(firstAmount), root), "a sum that overflows");
  forged = proof;
  forged.position = SWAP_FEE_BATCH_CAPACITY;
  check(!swapFeeRoot(forged, swapFeeId(first), swapProtocolFee(firstAmount), root), "a position outside the tree");
  forged = proof;
  forged.salt = Crypto::rand<Crypto::Hash>();
  check(refused(forged, first, firstAmount, transaction), "a wrong salt");
}

static void append(std::vector<uint8_t>& out, const Crypto::Hash& hash) { out.insert(out.end(), hash.data, hash.data + 32); }

static void append(std::vector<uint8_t>& out, uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) out.push_back(static_cast<uint8_t>(value >> shift));
}

static std::vector<uint8_t> domain(const char* text) { return std::vector<uint8_t>(text, text + std::strlen(text)); }

static void testHashLayout() {
  const Crypto::Hash salt = Crypto::rand<Crypto::Hash>();
  std::vector<uint8_t> id = domain("fuego-swap-fee-id-v1");
  id.insert(id.end(), {'s', '1'});
  const Crypto::Hash feeId = Crypto::cn_fast_hash(id.data(), id.size());
  check(sameHash(feeId, swapFeeId("s1")), "the fee id is the specified hash");

  std::vector<uint8_t> leaf = domain("fuego-swap-fee-leaf-v1");
  append(leaf, feeId);
  append(leaf, uint64_t(40));
  append(leaf, salt);
  const Crypto::Hash leafHash = Crypto::cn_fast_hash(leaf.data(), leaf.size());
  check(sameHash(leafHash, swapFeeLeafHash(feeId, 40, salt)), "the leaf binds the swap, the fee and the salt");

  SwapFeeProof proof;
  proof.salt = salt;
  proof.position = 1;
  for (size_t depth = 0; depth < SWAP_FEE_BATCH_DEPTH; ++depth) {
    proof.siblings[depth] = {Crypto::rand<Crypto::Hash>(), 100 + depth};
  }
  Crypto::Hash node = leafHash;
  uint64_t sum = 40;
  for (size_t depth = 0; depth < SWAP_FEE_BATCH_DEPTH; ++depth) {
    const SwapFeeNode& sibling = proof.siblings[depth];
    const bool nodeIsRight = depth == 0;
    std::vector<uint8_t> parent = domain("fuego-swap-fee-node-v1");
    append(parent, nodeIsRight ? sibling.hash : node);
    append(parent, nodeIsRight ? sibling.sum : sum);
    append(parent, nodeIsRight ? node : sibling.hash);
    append(parent, nodeIsRight ? sum : sibling.sum);
    node = Crypto::cn_fast_hash(parent.data(), parent.size());
    sum += sibling.sum;
  }
  SwapFeeNode root;
  check(swapFeeRoot(proof, feeId, 40, root) && root.sum == sum && sameHash(root.hash, node),
        "every node binds both child hashes and sums");
}

static void testProofEncoding() {
  SwapFeeBatch batch;
  check(buildSwapFeeBatch({{swapFeeId("a"), 7}, {swapFeeId("b"), 9}}, batch), "a batch to encode");
  SwapFeeProof proof = batch.proofs[1];
  proof.feeTxHash = Crypto::rand<Crypto::Hash>();
  const std::string wire = encodeSwapFeeProof(proof);
  SwapFeeProof read;
  check(wire.size() == SWAP_FEE_PROOF_HEX && decodeSwapFeeProof(wire, read) && encodeSwapFeeProof(read) == wire &&
            read.position == proof.position && sameHash(read.feeTxHash, proof.feeTxHash) &&
            sameHash(read.salt, proof.salt) && read.siblings[5].sum == proof.siblings[5].sum,
        "a proof survives its wire form");
  check(!decodeSwapFeeProof(wire.substr(2), read) && !decodeSwapFeeProof(wire + "00", read) &&
            !decodeSwapFeeProof(std::string(SWAP_FEE_PROOF_HEX, 'g'), read),
        "a short, long or non-hex proof is refused");
}

static void testBatchShape() {
  std::vector<SwapFeeMember> members;
  for (size_t i = 0; i < SWAP_FEE_BATCH_CAPACITY; ++i) members.push_back({Crypto::rand<Crypto::Hash>(), 1});
  SwapFeeBatch full;
  check(buildSwapFeeBatch(members, full) && full.total == SWAP_FEE_BATCH_CAPACITY, "sixty-four swaps fit");
  std::set<uint32_t> positions;
  for (const SwapFeeProof& proof : full.proofs) positions.insert(proof.position);
  check(positions.size() == SWAP_FEE_BATCH_CAPACITY, "each at its own position");
  members.push_back({Crypto::rand<Crypto::Hash>(), 1});
  SwapFeeBatch over;
  check(!buildSwapFeeBatch(members, over) && !buildSwapFeeBatch({}, over), "sixty-five, or none, do not");

  std::set<uint32_t> seen;
  bool rootsDiffer = true;
  Crypto::Hash previous{};
  for (int i = 0; i < 64; ++i) {
    SwapFeeBatch one;
    check(buildSwapFeeBatch({{swapFeeId("x"), 20}}, one), "a batch of one");
    seen.insert(one.proofs[0].position);
    rootsDiffer = rootsDiffer && !sameHash(one.rootHash, previous);
    previous = one.rootHash;
  }
  check(seen.size() > 8 && rootsDiffer, "positions and roots are drawn afresh");
}

int main() {
  testAmounts();
  testRoundSizes();
  testTheAmountCap();
  testBatchProofs();
  testHashLayout();
  testProofEncoding();
  testBatchShape();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
