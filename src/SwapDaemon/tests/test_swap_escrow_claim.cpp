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
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Serialization/BinarySerializationTools.h"
#include "crypto/crypto.h"
#include "crypto/hash.h"

using namespace XfgSwap;

static int g_pass = 0, g_fail = 0;
#define CHECK(c, m) do { if (c) { ++g_pass; std::cout << "  PASS: " << m << "\n"; } \
  else { ++g_fail; std::cerr << "  FAIL: " << m << "\n"; } } while (0)

// Keys, escrow aggregation, adaptor point, and nonce exchange — everything
// up to (but not including) the musig2 session.
static Crypto::SecretKey g_payoutSpendSecret;
static Crypto::SecretKey g_payoutViewSecret;

static bool setupKeys(SwapParams& alice, SwapParams& bob) {
  alice = SwapParams{};
  bob = SwapParams{};
  alice.role = SwapRole::ALICE;
  bob.role = SwapRole::BOB;
  alice.xfgAmount = 100000000;
  bob.xfgAmount = 100000000;

  adaptor_generate_keys(alice);
  adaptor_generate_keys(bob);
  alice.peerSwapPubKey = bob.ourSwapPubKey;
  bob.peerSwapPubKey = alice.ourSwapPubKey;
  Crypto::generate_keys(alice.claimPayout.spendKey, g_payoutSpendSecret);
  Crypto::generate_keys(alice.claimPayout.viewKey, g_payoutViewSecret);
  bob.claimPayout = alice.claimPayout;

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

static bool test_claim_signature_verification() {
  std::cout << "[1] Deterministic claim tx + MuSig2 aggregate under check_signature\n";
  SwapParams alice, bob;
  if (!setupKeys(alice, bob)) {
    std::cerr << "  FAIL: setup\n";
    return false;
  }

  std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
  std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));

  const uint64_t protocolFee = SwapTxBuilder::claimProtocolFee(alice, false);

  CryptoNote::Transaction txA, txB;
  Crypto::Hash prefixA, prefixB;
  CHECK(SwapTxBuilder::buildDeterministicClaimTx(alice, protocolFee, txA, prefixA) &&
        SwapTxBuilder::buildDeterministicClaimTx(bob, protocolFee, txB, prefixB),
        "deterministic claim tx builds");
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
    o.amount = bob.xfgAmount - CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE;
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

static bool test_claim_fee_rounding() {
  std::cout << "[5] Side fee table; signed claim prefix equals broadcast claim prefix for every remainder\n";
  struct Row { uint64_t amount; uint64_t sideFee; };
  const Row table[] = {
    {100000000, 1000000},
    {100000050, 1000000},
    {100000099, 1000000},
    {1, 0},
    {150, 1},
    {99, 0},
    {199, 1},
  };
  for (const Row& row : table) {
    CHECK(CryptoNote::swapSideFee(row.amount, false) == row.sideFee, "side fee table, amount " << row.amount);
    CHECK(CryptoNote::swapSideFee(row.amount, true) == row.sideFee, "testnet side fee table, amount " << row.amount);
  }
  CHECK(CryptoNote::swapSideFee(UINT64_MAX, false) == UINT64_MAX / 100,
        "128-bit multiply does not overflow at UINT64_MAX");

  const uint64_t amounts[] = {100000000, 100000050, 100000099, 12345600, 12345649, 12345650, 12345699,
                              900099, 900100, 1, 150, 2000000};
  for (uint64_t amount : amounts) {
    SwapParams alice, bob;
    if (!setupKeys(alice, bob)) { CHECK(false, "setup"); return false; }
    alice.xfgAmount = bob.xfgAmount = amount;
    std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
    std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));

    CryptoNote::Transaction signedTx, broadcastTx;
    Crypto::Hash signedPrefix, broadcastPrefix;
    const bool signedBuilt = SwapTxBuilder::buildClaimTx(alice, false, signedTx, signedPrefix);
    alice.protocolFee = SwapTxBuilder::claimProtocolFee(alice, false);
    const bool broadcastBuilt = SwapTxBuilder::buildDeterministicClaimTx(
        alice, alice.protocolFee, broadcastTx, broadcastPrefix);
    const bool payable = CryptoNote::swapEscrowAmountPaysClaim(amount, false, CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE);
    CHECK(signedBuilt == payable && broadcastBuilt == payable,
          "a claim builds exactly when the side fee can pay it, amount " << amount);
    if (!signedBuilt || !broadcastBuilt) continue;
    CHECK(std::memcmp(&signedPrefix, &broadcastPrefix, sizeof(signedPrefix)) == 0,
          "signed claim prefix equals broadcast claim prefix, amount " << amount);
    CHECK(CryptoNote::get_outs_money_amount(signedTx) == amount - CryptoNote::swapSideFee(amount, false),
          "claim pays amount - side fee, amount " << amount);
  }
  return true;
}

static bool test_claim_pays_one_output_and_leaves_exactly_the_side_fee() {
  std::cout << "[6] Claim tx: outputs sum to amount - side fee, so the surplus is exactly the side fee, both roles identical\n";
  const uint64_t amounts[] = {100000000, 12345650, 12345600, 12345649, 12345699, 2000000, 900100};
  for (uint64_t amount : amounts) {
    SwapParams alice, bob;
    if (!setupKeys(alice, bob)) { CHECK(false, "setup"); return false; }
    alice.xfgAmount = bob.xfgAmount = amount;
    std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
    std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));
    const uint64_t protocolFee = SwapTxBuilder::claimProtocolFee(alice, false);

    CryptoNote::Transaction txA, txB;
    Crypto::Hash prefixA, prefixB;
    CHECK(SwapTxBuilder::buildClaimTx(alice, false, txA, prefixA) &&
          SwapTxBuilder::buildClaimTx(bob, false, txB, prefixB),
          "both roles build the claim, amount " << amount);
    CHECK(std::memcmp(&prefixA, &prefixB, sizeof(prefixA)) == 0, "identical prefixes, amount " << amount);
    CHECK(amount - CryptoNote::get_outs_money_amount(txA) == protocolFee,
          "surplus is exactly the side fee, amount " << amount);
  }

  for (const uint64_t tooSmall : {uint64_t{10000}, uint64_t{900099}}) {
    SwapParams tiny, unused;
    if (!setupKeys(tiny, unused)) { CHECK(false, "setup"); return false; }
    tiny.xfgAmount = tooSmall;
    CryptoNote::Transaction tx;
    Crypto::Hash prefix;
    CHECK(!SwapTxBuilder::buildClaimTx(tiny, false, tx, prefix),
          "amount whose side fee cannot pay a claim is refused, amount " << tooSmall);
  }
  return true;
}

static bool presigsVerifyOnBothSides(SwapParams& alice, SwapParams& bob,
                                     const Crypto::Hash& aliceMessage, const Crypto::Hash& bobMessage) {
  adaptor_session_init(alice, aliceMessage, true);
  adaptor_session_init(bob, bobMessage, true);
  adaptor_partial_sign(alice);
  adaptor_partial_sign(bob);
  alice.musig2.peerPartialSig = bob.musig2.ourPartialSig;
  bob.musig2.peerPartialSig = alice.musig2.ourPartialSig;
  const bool aliceAccepts = adaptor_partial_verify(alice);
  const bool bobAccepts = adaptor_partial_verify(bob);
  return aliceAccepts && bobAccepts;
}

static bool test_presig_round_refuses_a_claim_prefix_the_peer_did_not_build() {
  std::cout << "[7] Presig round: peers that build different claim prefixes never verify each other\n";
  SwapParams alice, bob;
  if (!setupKeys(alice, bob)) { CHECK(false, "setup"); return false; }
  std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
  std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));

  CryptoNote::Transaction aliceTx, bobTx, shiftedTx;
  Crypto::Hash alicePrefix, bobPrefix, shiftedPrefix;
  const bool built =
      SwapTxBuilder::buildClaimTx(alice, false, aliceTx, alicePrefix) &&
      SwapTxBuilder::buildClaimTx(bob, false, bobTx, bobPrefix) &&
      SwapTxBuilder::buildDeterministicClaimTx(
          bob, SwapTxBuilder::claimProtocolFee(bob, false) + 1, shiftedTx, shiftedPrefix);
  CHECK(built, "claim prefixes build");
  CHECK(std::memcmp(&alicePrefix, &shiftedPrefix, sizeof(alicePrefix)) != 0,
        "a one-atomic-unit fee difference changes the prefix");

  CHECK(presigsVerifyOnBothSides(alice, bob, alicePrefix, bobPrefix),
        "control: both roles build the claim with buildClaimTx and the presigs verify");

  SwapParams aliceAgain, bobAgain;
  if (!setupKeys(aliceAgain, bobAgain)) { CHECK(false, "setup"); return false; }
  std::memset(aliceAgain.escrowTxHash.data, 0xAB, sizeof(aliceAgain.escrowTxHash.data));
  std::memset(bobAgain.escrowTxHash.data, 0xAB, sizeof(bobAgain.escrowTxHash.data));
  CHECK(!presigsVerifyOnBothSides(aliceAgain, bobAgain, alicePrefix, shiftedPrefix),
        "Alice's prefix with a different fee: the peer partial signature is refused");
  return true;
}

static bool outputBelongsToWallet(const CryptoNote::Transaction& tx, size_t index) {
  const auto* target = boost::get<CryptoNote::KeyOutput>(&tx.outputs[index].target);
  Crypto::KeyDerivation derivation;
  Crypto::PublicKey expected;
  Crypto::PublicKey spendPublic;
  return target &&
         Crypto::generate_key_derivation(CryptoNote::getTransactionPublicKeyFromExtra(tx.extra), g_payoutViewSecret, derivation) &&
         Crypto::secret_key_to_public_key(g_payoutSpendSecret, spendPublic) &&
         Crypto::derive_public_key(derivation, index, spendPublic, expected) &&
         std::memcmp(&expected, &target->key, sizeof(expected)) == 0;
}

static bool outputIsSpendableByWallet(const CryptoNote::Transaction& tx, size_t index) {
  Crypto::KeyDerivation derivation;
  Crypto::SecretKey outputSecret;
  Crypto::PublicKey outputPublic;
  Crypto::KeyImage image;
  return Crypto::generate_key_derivation(CryptoNote::getTransactionPublicKeyFromExtra(tx.extra), g_payoutViewSecret, derivation) &&
         (Crypto::derive_secret_key(derivation, index, g_payoutSpendSecret, outputSecret), true) &&
         Crypto::secret_key_to_public_key(outputSecret, outputPublic) &&
         std::memcmp(&boost::get<CryptoNote::KeyOutput>(tx.outputs[index].target).key, &outputPublic, sizeof(outputPublic)) == 0 &&
         (Crypto::generate_key_image(outputPublic, outputSecret, image), true);
}

static bool amountIsOneDigitOrDust(uint64_t amount) {
  uint64_t order = 1;
  while (amount >= 10 * order) order *= 10;
  return amount <= CryptoNote::parameters::DEFAULT_DUST_THRESHOLD || amount % order == 0;
}

static bool test_claim_and_refund_pay_the_wallet() {
  std::cout << "[8] Claim and refund outputs are stealth outputs of the owner's wallet, in spendable denominations\n";
  SwapParams alice, bob;
  if (!setupKeys(alice, bob)) { CHECK(false, "setup"); return false; }
  std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
  std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));
  const uint64_t amounts[] = {100000000, 12345650, 12345699, 2000000, 900100};
  for (uint64_t amount : amounts) {
    alice.xfgAmount = bob.xfgAmount = amount;
    CryptoNote::Transaction claim, bobsClaim;
    Crypto::Hash claimPrefix, bobsPrefix;
    CHECK(SwapTxBuilder::buildClaimTx(alice, false, claim, claimPrefix) &&
          SwapTxBuilder::buildClaimTx(bob, false, bobsClaim, bobsPrefix),
          "both roles build the claim, amount " << amount);
    CHECK(std::memcmp(&claimPrefix, &bobsPrefix, sizeof(claimPrefix)) == 0, "claim prefixes agree, amount " << amount);
    bool everyClaimOutputIsTheWallets = !claim.outputs.empty();
    bool everyClaimOutputIsADenomination = true;
    for (size_t i = 0; i < claim.outputs.size(); ++i) {
      everyClaimOutputIsTheWallets = everyClaimOutputIsTheWallets && outputBelongsToWallet(claim, i) && outputIsSpendableByWallet(claim, i);
      everyClaimOutputIsADenomination = everyClaimOutputIsADenomination && amountIsOneDigitOrDust(claim.outputs[i].amount);
    }
    CHECK(everyClaimOutputIsTheWallets, "every claim output is scannable and spendable by the payout wallet, amount " << amount);
    CHECK(everyClaimOutputIsADenomination, "every claim output is one decimal digit or the dust remainder, amount " << amount);

    CryptoNote::Transaction refund;
    Crypto::Hash refundPrefix;
    CHECK(SwapTxBuilder::buildRefundTx(bob, bob.claimPayout, refund, refundPrefix), "refund builds, amount " << amount);
    const uint64_t refunded = CryptoNote::get_outs_money_amount(refund);
    CHECK(refunded <= amount - CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE &&
              amount - CryptoNote::SWAP_ESCROW_SPEND_NETWORK_FEE - refunded <= CryptoNote::parameters::DEFAULT_DUST_THRESHOLD,
          "the refund pays everything but the network fee and the sub-dust remainder, amount " << amount);
    bool everyRefundOutputIsTheWallets = !refund.outputs.empty();
    for (size_t i = 0; i < refund.outputs.size(); ++i) {
      everyRefundOutputIsTheWallets = everyRefundOutputIsTheWallets && outputBelongsToWallet(refund, i) &&
                                      outputIsSpendableByWallet(refund, i) && amountIsOneDigitOrDust(refund.outputs[i].amount) &&
                                      refund.outputs[i].amount > CryptoNote::parameters::DEFAULT_DUST_THRESHOLD;
    }
    CHECK(everyRefundOutputIsTheWallets, "every refund output is the wallet's, spendable, and none is dust, amount " << amount);
  }
  return true;
}

static bool test_claim_prefix_commits_to_the_payout_address_and_hides_it_from_outsiders() {
  std::cout << "[9] The claim prefix commits to the payout address; an outsider cannot recompute the claim tx key\n";
  SwapParams alice, bob;
  if (!setupKeys(alice, bob)) { CHECK(false, "setup"); return false; }
  std::memset(alice.escrowTxHash.data, 0xAB, sizeof(alice.escrowTxHash.data));
  std::memset(bob.escrowTxHash.data, 0xAB, sizeof(bob.escrowTxHash.data));

  CryptoNote::Transaction honest, redirected;
  Crypto::Hash honestPrefix, redirectedPrefix;
  CHECK(SwapTxBuilder::buildClaimTx(bob, false, honest, honestPrefix), "claim to the agreed address builds");
  Crypto::SecretKey ignored;
  Crypto::generate_keys(bob.claimPayout.spendKey, ignored);
  CHECK(SwapTxBuilder::buildClaimTx(bob, false, redirected, redirectedPrefix), "claim to another address builds");
  CHECK(std::memcmp(&honestPrefix, &redirectedPrefix, sizeof(honestPrefix)) != 0,
        "a peer that pays a different address commits to a different prefix");
  bob.claimPayout = alice.claimPayout;
  CHECK(presigsVerifyOnBothSides(alice, bob, honestPrefix, redirectedPrefix) == false,
        "presigs over different payouts never verify");

  SwapParams outsider = alice;
  Crypto::SecretKey outsiderSecret;
  Crypto::generate_keys(outsider.ourSwapPubKey, outsiderSecret);
  outsider.ourSwapSecKey = outsiderSecret;
  CryptoNote::KeyPair partyKey, outsiderKey;
  CHECK(SwapTxBuilder::claimEscrowTxKey(alice, alice.claimPayout, partyKey) &&
            SwapTxBuilder::claimEscrowTxKey(outsider, alice.claimPayout, outsiderKey),
        "tx keys derive");
  CHECK(std::memcmp(&partyKey.publicKey, &outsiderKey.publicKey, sizeof(partyKey.publicKey)) != 0,
        "a party without the swap keys derives another tx key");
  return true;
}

static bool test_v4_claim_keeps_the_raw_key_shape_the_presigs_commit_to() {
  std::cout << "[v4] A restored v4 swap claims with its original raw-key claim shape\n";
  SwapParams alice, bob;
  if (!setupKeys(alice, bob)) { std::cerr << "  FAIL: setup\n"; return false; }
  for (SwapParams* side : {&alice, &bob}) {
    std::memset(side->escrowTxHash.data, 0xAB, sizeof(side->escrowTxHash.data));
    side->amountProtocolVersion = AMOUNT_PROTOCOL_PER_SIDE_FEE;
  }
  const uint64_t protocolFee = SwapTxBuilder::claimProtocolFee(alice, false);
  CryptoNote::Transaction txA, txB;
  Crypto::Hash prefixA, prefixB;
  CHECK(SwapTxBuilder::buildClaimTx(alice, false, txA, prefixA) &&
        SwapTxBuilder::buildClaimTx(bob, false, txB, prefixB), "v4 claim builds for both roles");
  CHECK(std::memcmp(&prefixA, &prefixB, sizeof(prefixA)) == 0, "v4 claim prefix is the same for both roles");
  CHECK(txA.outputs.size() == 1, "v4 claim has exactly one output");
  const auto* paid = txA.outputs.empty() ? nullptr : boost::get<CryptoNote::KeyOutput>(&txA.outputs[0].target);
  CHECK(paid && std::memcmp(&paid->key, &alice.ourSwapPubKey, sizeof(paid->key)) == 0,
        "v4 claim pays Alice's raw swap key");
  CHECK(!txA.outputs.empty() && txA.outputs[0].amount == alice.xfgAmount - protocolFee,
        "v4 claim pays exactly amount - sideFee, so the surplus is exactly the side fee");

  SwapParams currentAlice = alice;
  currentAlice.amountProtocolVersion = AMOUNT_PROTOCOL_STEALTH_PAYOUT;
  CryptoNote::Transaction txV5;
  Crypto::Hash prefixV5;
  CHECK(SwapTxBuilder::buildClaimTx(currentAlice, false, txV5, prefixV5) &&
        std::memcmp(&prefixV5, &prefixA, sizeof(prefixA)) != 0, "the v5 claim is a different prefix");

  runSession(alice, bob, prefixA);
  Crypto::Signature claimSig = adaptor_aggregate(bob, true);
  CHECK(Crypto::check_signature(prefixA, alice.escrowPubKey, claimSig),
        "presigs over the v4 prefix aggregate to a valid claim signature");
  return true;
}

int main() {
  std::cout << "=== v11 swap escrow consensus primitives ===\n";
  test_claim_signature_verification();
  test_refund_signature();
  test_escrow_key_image_determinism();
  test_serialization_roundtrip();
  test_claim_fee_rounding();
  test_claim_pays_one_output_and_leaves_exactly_the_side_fee();
  test_presig_round_refuses_a_claim_prefix_the_peer_did_not_build();
  test_claim_and_refund_pay_the_wallet();
  test_claim_prefix_commits_to_the_payout_address_and_hides_it_from_outsiders();
  test_v4_claim_keeps_the_raw_key_shape_the_presigs_commit_to();
  std::cout << "\nResults: " << g_pass << " passed, " << g_fail << " failed\n";
  return g_fail == 0 ? 0 : 1;
}
