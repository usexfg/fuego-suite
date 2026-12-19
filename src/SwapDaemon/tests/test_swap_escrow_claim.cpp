// Copyright (c) 2017-2026 Fuego Developers
//
// v11+ swap escrow consensus primitives (offline):
//   [1] the deterministic claim tx is byte-identical on both sides, and the
//       completed MuSig2 adaptor aggregate verifies under the STANDARD
//       check_signature over that prefix (claim path).
//   [2] maker refund signature verifies under check_signature.
//   [3] deterministic escrow key images are stable per (tx, index, mode).
//   [4] escrow output/input binary serialization roundtrip.

#include <cstring>
#include <iostream>
#include "SwapDaemon/AdaptorSwap.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "SwapDaemon/SwapTypes.h"
#include "SwapDaemon/SwapPeerProtocol.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "Logging/LoggerGroup.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Serialization/BinarySerializationTools.h"
#include "crypto/crypto.h"
#include "crypto/hash.h"

using namespace XfgSwap;

static int g_pass = 0, g_fail = 0;
#define CHECK(c, m) do { if (c) { ++g_pass; std::cout << "  PASS: " << m << "\n"; } \
  else { ++g_fail; std::cerr << "  FAIL: " << m << "\n"; } } while (0)

// Keys, escrow aggregation, adaptor point, and nonce exchange — everything
// up to (but not including) the musig2 session.
static bool setupKeys(SwapParams& alice, SwapParams& bob, uint64_t xfgAmount = 100000000) {
  alice = SwapParams{};
  bob = SwapParams{};
  alice.role = SwapRole::ALICE;
  bob.role = SwapRole::BOB;
  alice.xfgAmount = xfgAmount;
  bob.xfgAmount = xfgAmount;

  adaptor_generate_keys(alice);
  adaptor_generate_keys(bob);
  alice.peerSwapPubKey = bob.ourSwapPubKey;
  bob.peerSwapPubKey = alice.ourSwapPubKey;

  // AUDIT 1.8: both sides must share the swap id — the DLEQ proof is bound to it.
  alice.swapId = bob.swapId = "escrow-claim-1";

  if (!adaptor_key_aggregate(alice)) return false;
  if (!adaptor_key_aggregate(bob)) return false;
  if (std::memcmp(&alice.escrowPubKey, &bob.escrowPubKey, 32) != 0) return false;

  if (!adaptor_generate_adaptor(bob, bob.escrowPubKey)) return false;
  alice.adaptorPoint = bob.adaptorPoint;
  alice.adaptorDleqQ = bob.adaptorDleqQ;
  alice.adaptorDleqProof = bob.adaptorDleqProof;
  if (!adaptor_verify_adaptor(alice, alice.escrowPubKey, alice.adaptorDleqQ)) return false;

  adaptor_nonce_generate(alice);
  adaptor_nonce_generate(bob);
  alice.musig2.peerPubNonce = bob.musig2.ourPubNonce;
  bob.musig2.peerPubNonce = alice.musig2.ourPubNonce;
  return true;
}

static void runSession(SwapParams& alice, SwapParams& bob, const Crypto::Hash& msg) {
  adaptor_session_init(alice, msg, true);
  adaptor_session_init(bob, msg, true);
  adaptor_partial_sign(alice);
  adaptor_partial_sign(bob);
  alice.musig2.peerPartialSig = bob.musig2.ourPartialSig;
  bob.musig2.peerPartialSig = alice.musig2.ourPartialSig;
}

static uint64_t escrowAmountPayingOneNote() {
  const uint64_t note = 100000000;
  for (uint64_t fee = SwapTxBuilder::MIN_FEE; fee < 1000 * SwapTxBuilder::MIN_FEE; fee += 1000) {
    SwapTxBuilder::EscrowSpendOutputs plan;
    if (SwapTxBuilder::planEscrowSpendOutputs(note + fee, SwapTxBuilder::MIN_FEE, plan) &&
        plan.destinationAmounts.size() == 1 && plan.destinationAmounts[0] == note) {
      return note + fee;
    }
  }
  return 0;
}

static bool test_claim_signature_verification() {
  std::cout << "[1] Deterministic claim tx + MuSig2 aggregate under check_signature\n";
  SwapParams alice, bob;
  const uint64_t escrowAmount = escrowAmountPayingOneNote();
  CHECK(escrowAmount != 0, "an escrow amount exists whose spend is a single note");
  if (!setupKeys(alice, bob, escrowAmount)) {
    std::cerr << "  FAIL: setup\n";
    return false;
  }

  std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
  std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));

  // Destinations are symmetric: both sides derive Alice's key.
  CryptoNote::Transaction txA, txB;
  Crypto::Hash prefixA, prefixB;
  const Crypto::PublicKey destAlice = alice.ourSwapPubKey;
  const Crypto::PublicKey destBob = bob.peerSwapPubKey;
  CHECK(std::memcmp(&destAlice, &destBob, 32) == 0, "destination keys agree");
  CHECK(SwapTxBuilder::buildDeterministicClaimTx(alice, destAlice, txA, prefixA) &&
        SwapTxBuilder::buildDeterministicClaimTx(bob, destBob, txB, prefixB),
        "deterministic claim tx builds");
  SwapTxBuilder::EscrowSpendOutputs plan;
  CHECK(SwapTxBuilder::planEscrowSpendOutputs(alice.xfgAmount, SwapTxBuilder::MIN_FEE, plan), "claim plan exists");
  CHECK(txA.outputs.size() == 1 && txA.outputs[0].amount == plan.destinationAmounts[0] &&
        CryptoNote::isCanonicalNote(CryptoNote::AssetType::XFG, txA.outputs[0].amount) &&
        alice.xfgAmount - txA.outputs[0].amount == plan.fee &&
        boost::get<CryptoNote::KeyOutput>(txA.outputs[0].target).key == destAlice,
        "claim pays one note to the destination and the rest of the escrow is the network fee");
  CHECK(std::memcmp(&prefixA, &prefixB, sizeof(prefixA)) == 0, "identical claim prefixes");
  CHECK(CryptoNote::storeToBinary(static_cast<const CryptoNote::TransactionPrefix&>(txA)) ==
        CryptoNote::storeToBinary(static_cast<const CryptoNote::TransactionPrefix&>(txB)),
        "byte-identical claim transaction prefixes");

  runSession(alice, bob, prefixA);

  Crypto::Signature claimSig = adaptor_aggregate(bob, true);
  {
    Crypto::Signature zeroSig{};
    if (std::memcmp(&claimSig, &zeroSig, sizeof(claimSig)) == 0) {
      std::cerr << "  FAIL: aggregate empty\n";
      return false;
    }
  }

  CHECK(Crypto::check_signature(prefixA, alice.escrowPubKey, claimSig),
        "claim sig verifies under standard check_signature");

  Crypto::Signature bad = claimSig;
  bad.data[0] ^= 0x01;
  CHECK(!Crypto::check_signature(prefixA, alice.escrowPubKey, bad),
        "tampered claim sig rejected");
  CHECK(!Crypto::check_signature(prefixA, alice.ourSwapPubKey, claimSig),
        "claim sig rejected under wrong key");

  // Unadapted aggregate must fail (adaptor atomicity: t is required).
  Crypto::Signature unadapted = adaptor_aggregate(alice, false);
  CHECK(!Crypto::check_signature(prefixA, alice.escrowPubKey, unadapted),
        "unadapted aggregate rejected (no t)");
  return true;
}

static bool test_refund_signature() {
  std::cout << "[2] Maker refund signature under standard check_signature\n";
  SwapParams alice, bob;
  if (!setupKeys(alice, bob)) {
    std::cerr << "  FAIL: setup\n";
    return false;
  }

  std::memset(bob.escrowTxHash.data, 0xCD, sizeof(bob.escrowTxHash.data));
  CryptoNote::Transaction tx;
  Crypto::Hash prefix;
  // Reuse the deterministic builder with mode flipped manually: build a
  // refund tx via the daemon would need SwapDaemon; here we verify the
  // signature primitive only.
  {
    tx.version = CryptoNote::TRANSACTION_VERSION_2;
    tx.unlockTime = 0;
    CryptoNote::TransactionInputSwapEscrow in;
    in.amount = bob.xfgAmount;
    in.escrowTxId = bob.escrowTxHash;
    in.escrowOutputIndex = 0;
    in.mode = 1;
    in.keyImage = SwapTxBuilder::swapEscrowKeyImage(bob.escrowTxHash, 0, 1);
    tx.inputs.push_back(in);
    CryptoNote::KeyOutput ko;
    ko.key = bob.ourSwapPubKey;
    CryptoNote::TransactionOutput o;
    o.amount = bob.xfgAmount - 100000;
    o.target = ko;
    tx.outputs.push_back(o);
    CryptoNote::getObjectHash(
        static_cast<CryptoNote::TransactionPrefix&>(tx), prefix);
  }

  Crypto::Signature refundSig;
  Crypto::generate_signature(prefix, bob.ourSwapPubKey, bob.ourSwapSecKey, refundSig);
  CHECK(Crypto::check_signature(prefix, bob.ourSwapPubKey, refundSig),
        "refund sig verifies");
  CHECK(!Crypto::check_signature(prefix, alice.ourSwapPubKey, refundSig),
        "refund sig rejected under wrong key");
  return true;
}

static bool test_escrow_key_image_determinism() {
  std::cout << "[3] Deterministic escrow key images\n";
  Crypto::Hash txid;
  std::memset(txid.data, 0xAB, sizeof(txid.data));
  Crypto::KeyImage ki1 = SwapTxBuilder::swapEscrowKeyImage(txid, 0, 0);
  Crypto::KeyImage ki2 = SwapTxBuilder::swapEscrowKeyImage(txid, 0, 0);
  Crypto::KeyImage kiR = SwapTxBuilder::swapEscrowKeyImage(txid, 0, 1);
  Crypto::KeyImage ki3 = SwapTxBuilder::swapEscrowKeyImage(txid, 1, 0);
  CHECK(std::memcmp(&ki1, &ki2, sizeof(ki1)) == 0, "same inputs → same KI");
  CHECK(std::memcmp(&ki1, &kiR, sizeof(ki1)) != 0, "claim and refund KIs differ");
  CHECK(std::memcmp(&ki1, &ki3, sizeof(ki1)) != 0, "different output index → different KI");
  return true;
}

static bool test_serialization_roundtrip() {
  std::cout << "[4] Escrow output/input binary roundtrip\n";
  CryptoNote::Transaction tx;
  tx.version = 2;
  tx.unlockTime = 0;

  CryptoNote::TransactionOutputSwapEscrow out;
  {
    Crypto::SecretKey s1, s2, s3;
    Crypto::generate_keys(out.claimKey, s1);
    Crypto::generate_keys(out.refundKey, s2);
    Crypto::generate_keys(out.adaptorPoint, s3);
  }
  out.refundTimeout = 1234567;
  CryptoNote::TransactionOutput o;
  o.amount = 100000000;
  o.target = out;
  tx.outputs.push_back(o);

  CryptoNote::TransactionInputSwapEscrow in;
  in.amount = 100000000;
  std::memset(in.escrowTxId.data, 0x5C, sizeof(in.escrowTxId.data));
  in.escrowOutputIndex = 0;
  in.mode = 0;
  in.keyImage = SwapTxBuilder::swapEscrowKeyImage(in.escrowTxId, 0, 0);
  tx.inputs.push_back(in);
  Crypto::Signature sig;
  std::memset(&sig, 0, sizeof(sig));
  tx.signatures.push_back({sig});

  CryptoNote::BinaryArray blob = CryptoNote::storeToBinary(tx);
  CryptoNote::Transaction tx2;
  CHECK(CryptoNote::fromBinaryArray(tx2, blob), "deserialize tx with escrow in/out");
  CHECK(tx2.outputs.size() == 1 && tx2.outputs[0].target.type() == typeid(CryptoNote::TransactionOutputSwapEscrow),
        "output variant preserved");
  const auto& out2 = boost::get<CryptoNote::TransactionOutputSwapEscrow>(tx2.outputs[0].target);
  CHECK(std::memcmp(&out2.claimKey, &out.claimKey, sizeof(out.claimKey)) == 0 &&
        std::memcmp(&out2.refundKey, &out.refundKey, sizeof(out.refundKey)) == 0 &&
        std::memcmp(&out2.adaptorPoint, &out.adaptorPoint, sizeof(out.adaptorPoint)) == 0 &&
        out2.refundTimeout == out.refundTimeout,
        "escrow output fields preserved");
  CHECK(tx2.inputs.size() == 1 && tx2.inputs[0].type() == typeid(CryptoNote::TransactionInputSwapEscrow),
        "input variant preserved");
  const auto& in2 = boost::get<CryptoNote::TransactionInputSwapEscrow>(tx2.inputs[0]);
  CHECK(in2.amount == in.amount && in2.mode == in.mode &&
        in2.escrowOutputIndex == in.escrowOutputIndex &&
        std::memcmp(&in2.escrowTxId, &in.escrowTxId, sizeof(in.escrowTxId)) == 0 &&
        std::memcmp(&in2.keyImage, &in.keyImage, sizeof(in.keyImage)) == 0,
        "escrow input fields preserved");
  return true;
}

static uint64_t sumAmounts(const std::vector<uint64_t>& amounts) {
  uint64_t total = 0;
  for (uint64_t a : amounts) total += a;
  return total;
}

static bool test_escrow_spend_outputs_are_notes_above_the_floor() {
  std::cout << "[5] Escrow spend outputs: notes and the per-output floor\n";
  const uint64_t amounts[] = {100000000, 12345678, 9999999, 20000000 + 1234, 3000000000ULL};
  for (uint64_t amount : amounts) {
    SwapTxBuilder::EscrowSpendOutputs plan;
    CHECK(SwapTxBuilder::planEscrowSpendOutputs(amount, SwapTxBuilder::MIN_FEE, plan),
          "plan exists for " + std::to_string(amount));
    bool allNotes = true;
    for (uint64_t note : plan.destinationAmounts) allNotes &= CryptoNote::isCanonicalNote(CryptoNote::AssetType::XFG, note);
    CHECK(allNotes, "every output is a note");
    CHECK(sumAmounts(plan.destinationAmounts) + plan.fee == amount, "outputs plus fee equal the escrow");
    CHECK(plan.fee >= SwapTxBuilder::MIN_FEE && plan.fee >= 1000 * plan.destinationAmounts.size(),
          "fee meets the per-output floor");
    CHECK(plan.fee - SwapTxBuilder::MIN_FEE < 1000 + 1000 * plan.destinationAmounts.size(),
          "the destination loses at most the sub-note remainder and the output floor");
  }
  SwapTxBuilder::EscrowSpendOutputs unaffordable;
  CHECK(!SwapTxBuilder::planEscrowSpendOutputs(SwapTxBuilder::MIN_FEE, SwapTxBuilder::MIN_FEE, unaffordable),
        "an escrow that only covers the network fee pays nothing and is refused");
  return true;
}

static bool test_peer_without_the_note_rule_is_refused_before_funding() {
  std::cout << "[6] Key exchange signed without the note-settlement marker does not verify\n";
  SwapParams alice;
  adaptor_generate_keys(alice);
  PeerMessage kx{};
  kx.type = PeerMessageType::KEY_EXCHANGE;
  kx.swapId = "note-rule-gate";
  kx.keyExchange.swapPubKey = alice.ourSwapPubKey;
  kx.keyExchange.amountProtocolVersion = 2;
  kx.keyExchange.pair = SwapPair::ETH;
  kx.keyExchange.xfgAmount = 100000000;
  kx.keyExchange.ctrAmount = 5;

  std::vector<uint8_t> legacy;
  legacy.push_back(static_cast<uint8_t>(kx.type));
  const uint32_t idLength = static_cast<uint32_t>(kx.swapId.size());
  for (unsigned i = 0; i < 4; ++i) legacy.push_back(static_cast<uint8_t>(idLength >> (8 * i)));
  legacy.insert(legacy.end(), kx.swapId.begin(), kx.swapId.end());
  const uint8_t* key = reinterpret_cast<const uint8_t*>(&kx.keyExchange.swapPubKey);
  legacy.insert(legacy.end(), key, key + sizeof(Crypto::PublicKey));
  legacy.push_back(2);
  legacy.push_back(static_cast<uint8_t>(kx.keyExchange.pair));
  for (unsigned i = 0; i < 8; ++i) legacy.push_back(static_cast<uint8_t>(kx.keyExchange.xfgAmount >> (8 * i)));
  const auto amountBytes = atomicAmountToBigEndian(kx.keyExchange.ctrAmount);
  legacy.insert(legacy.end(), amountBytes.begin(), amountBytes.end());
  Crypto::Hash legacyDigest;
  Crypto::cn_fast_hash(legacy.data(), legacy.size(), legacyDigest);

  PeerMessage oldPeer = kx;
  Crypto::generate_signature(legacyDigest, alice.ourSwapPubKey, alice.ourSwapSecKey, oldPeer.signature);
  CHECK(!verifyPeerMessage(oldPeer, alice.ourSwapPubKey), "pre-note-rule key exchange is refused");

  PeerMessage newPeer = kx;
  signPeerMessage(newPeer, alice.ourSwapPubKey, alice.ourSwapSecKey);
  CHECK(verifyPeerMessage(newPeer, alice.ourSwapPubKey), "current key exchange verifies");
  return true;
}

static bool test_amount_above_the_money_supply_is_not_planned() {
  std::cout << "[7] Escrow spend plan refuses an amount above the money supply\n";
  Logging::LoggerGroup logger;
  const uint64_t supply = CryptoNote::CurrencyBuilder(logger).currency().moneySupply();
  SwapTxBuilder::EscrowSpendOutputs plan;
  CHECK(SwapTxBuilder::planEscrowSpendOutputs(supply, SwapTxBuilder::MIN_FEE, plan),
        "the whole money supply is planned");
  CHECK(!SwapTxBuilder::planEscrowSpendOutputs(supply + 1, SwapTxBuilder::MIN_FEE, plan),
        "one atomic unit above it is refused");
  CHECK(plan.destinationAmounts.empty(), "the refusal splits nothing");
  const uint64_t hostile = UINT64_MAX / 100;
  CHECK(!SwapTxBuilder::planEscrowSpendOutputs(hostile, SwapTxBuilder::MIN_FEE, plan) &&
        plan.destinationAmounts.empty(), "an amount that would split into millions of notes is refused unsplit");
  return true;
}

static bool test_note_split_swaps_start_only_on_v11_blocks() {
  std::cout << "[8b] Note-split swaps start only when the next block is v11\n";
  Logging::LoggerGroup logger;
  const CryptoNote::Currency mainnet = CryptoNote::CurrencyBuilder(logger).currency();
  const uint32_t fork = mainnet.upgradeHeight(CryptoNote::BLOCK_MAJOR_VERSION_11);
  CHECK(!SwapTxBuilder::noteSplitSwapRefusal(mainnet, fork).empty(), "the last v10 block cannot start a note-split swap");
  CHECK(SwapTxBuilder::noteSplitSwapRefusal(mainnet, fork + 1).empty(), "the first v11 block can");
  CHECK(SwapTxBuilder::noteSplitSwapRefusal(mainnet, fork + 5000).empty(), "later v11 blocks can");
  CHECK(!SwapTxBuilder::noteSplitSwapRefusal(mainnet, fork - 179).empty(), "the refusal window does not start one");
  CHECK(SwapTxBuilder::escrowFormatForNewSwap(mainnet, fork + 1, 2) == EscrowFormat::NOTE_SPLIT, "v11 swaps split into notes");
  CHECK(SwapTxBuilder::escrowFormatForNewSwap(mainnet, fork - 500, 2) == EscrowFormat::SWAP_ESCROW_OUTPUT,
        "an amount protocol 2 swap before v11 keeps the escrow output");
  CHECK(SwapTxBuilder::escrowFormatForNewSwap(mainnet, fork - 500, 1) == EscrowFormat::LEGACY_KEYOUTPUT,
        "an amount protocol 1 swap before v11 keeps the key output");
  return true;
}

static bool test_new_swaps_are_refused_from_two_pool_lifetimes_before_v11() {
  std::cout << "[8] New swaps are refused from the wallet-rules margin before v11\n";
  Logging::LoggerGroup logger;
  const CryptoNote::Currency mainnet = CryptoNote::CurrencyBuilder(logger).currency();
  const uint32_t fork = mainnet.upgradeHeight(CryptoNote::BLOCK_MAJOR_VERSION_11);
  CHECK(SwapTxBuilder::newSwapRefusal(mainnet, fork - 180).empty(), "allowed 180 blocks before the fork");
  const std::string refusal = SwapTxBuilder::newSwapRefusal(mainnet, fork - 179);
  CHECK(!refusal.empty(), "refused 179 blocks before the fork");
  CHECK(refusal.find(std::to_string(fork + 1)) != std::string::npos, "the refusal names the first v11 height");
  CHECK(!SwapTxBuilder::newSwapRefusal(mainnet, fork + 1000).empty(), "refused after the fork");
  CHECK(SwapTxBuilder::newSwapRefusal(fork - 180).empty() && !SwapTxBuilder::newSwapRefusal(fork - 179).empty(),
        "the daemon's default-currency overload agrees");
  return true;
}

static bool test_persisted_refund_is_rebuilt_only_on_a_definite_miss_of_an_unspent_escrow() {
  std::cout << "[9] Persisted refund rebuild decision\n";
  const NodeLookup lookups[] = {NodeLookup::Found, NodeLookup::Missing, NodeLookup::Error};
  const SpentState spends[] = {SpentState::Unspent, SpentState::Spent, SpentState::Unknown};
  for (NodeLookup lookup : lookups) {
    for (SpentState spend : spends) {
      const bool expected = lookup == NodeLookup::Missing && spend == SpentState::Unspent;
      CHECK(SwapTxBuilder::refundNeedsRebuild(false, lookup, spend) == expected,
            "old-shape refund, lookup " + std::to_string(int(lookup)) + ", escrow " + std::to_string(int(spend)));
      CHECK(!SwapTxBuilder::refundNeedsRebuild(true, lookup, spend), "a refund that meets the v11 rules is kept");
    }
  }
  return true;
}

static bool test_escrow_spend_of_several_notes_is_not_built() {
  std::cout << "[10] A destination key carries one note: several notes are refused, never paid to one key\n";
  SwapParams alice, bob;
  CHECK(setupKeys(alice, bob), "setup");
  std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
  std::memset(bob.escrowTxHash.data, 0xCD, sizeof(bob.escrowTxHash.data));

  SwapTxBuilder::EscrowSpendOutputs plan;
  CHECK(SwapTxBuilder::planEscrowSpendOutputs(alice.xfgAmount, SwapTxBuilder::MIN_FEE, plan) &&
        plan.destinationAmounts.size() > 1, "the default escrow splits into several notes");

  CryptoNote::Transaction claim;
  Crypto::Hash prefix;
  CHECK(!SwapTxBuilder::buildDeterministicClaimTx(alice, alice.ourSwapPubKey, claim, prefix),
        "the deterministic claim is not built");
  CryptoNote::Transaction refund;
  CHECK(!SwapTxBuilder::buildSignedDirectRefundTx(bob, refund), "the direct refund is not built");

  CryptoNote::Transaction partial;
  CHECK(!SwapTxBuilder::appendEscrowSpendOutputs(partial, plan, alice.ourSwapPubKey) && partial.outputs.empty(),
        "no output is appended for a plan of several notes");
  return true;
}

int main() {
  std::cout << "=== v11 swap escrow consensus primitives ===\n";
  test_claim_signature_verification();
  test_refund_signature();
  test_escrow_key_image_determinism();
  test_serialization_roundtrip();
  test_escrow_spend_outputs_are_notes_above_the_floor();
  test_peer_without_the_note_rule_is_refused_before_funding();
  test_amount_above_the_money_supply_is_not_planned();
  test_new_swaps_are_refused_from_two_pool_lifetimes_before_v11();
  test_note_split_swaps_start_only_on_v11_blocks();
  test_persisted_refund_is_rebuilt_only_on_a_definite_miss_of_an_unspent_escrow();
  test_escrow_spend_of_several_notes_is_not_built();
  std::cout << "\nResults: " << g_pass << " passed, " << g_fail << " failed\n";
  return g_fail == 0 ? 0 : 1;
}
