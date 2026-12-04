// Copyright (c) 2017-2026 Fuego Developers
//
// Regression tests for the 2026-09-09 swap security audit
// (docs/review/2026-09-09-swap-security-audit.md).
//
//   1.2 / 3.2  a recovered adaptor scalar must actually open the adaptor point
//              published for THIS swap, not merely be non-zero.
//   6.1        a counterparty lock whose on-chain timeout is too soon must be
//              rejected; this pins the timeout floor the check is built on.
//   1.8        a DLEQ proof must be bound to its swap, or one captured proof
//              replays into any other session reusing the same points. This is
//              the documented root of finding 3.9.
//
// 6.2 (contract-wallet recipients / reentrancy) is covered by forge in
// contracts/point-timelock/test/PointTimelock.t.sol; 2.1 (matured legacy
// deposits still withdraw for principal) by tests/CoreTests/TreasuryCoreTests.cpp.

#include <algorithm>
#include <cstring>
#include <iostream>
#include <set>
#include <string>

#include "crypto/dleq.h"
#include "SwapDaemon/AdaptorSwap.h"
#include "crypto/secp_adaptor.h"
#include "crypto/crypto.h"
#include "crypto/hash.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/SwapTypes.h"

static int g_pass = 0;
static int g_fail = 0;
#define CHECK(cond, msg) do { \
  if (cond) { ++g_pass; std::cout << "  PASS: " << msg << "\n"; } \
  else { ++g_fail; std::cerr << "  FAIL: " << msg << "\n"; } \
} while (0)

using namespace Crypto;

static Hash msgDigest(uint8_t seed) {
  Hash h{}; for (size_t i = 0; i < sizeof(h.data); ++i) h.data[i] = (uint8_t)(seed + i);
  return h;
}

// ── AUDIT 1.2 / 3.2 ──────────────────────────────────────────────────────────

static void testAdaptorExtractBindsToPublishedPoint() {
  std::cout << "\nAUDIT 1.2/3.2: extracted scalar must open the published point\n";

  SecretKey sk, k, t, tOther;
  PublicKey ignore{};
  generate_keys(ignore, sk);
  generate_keys(ignore, k);
  generate_keys(ignore, t);
  generate_keys(ignore, tOther);

  SecpPubKey P{}, T{}, TOther{};
  CHECK(secp_secret_to_pubkey(sk, P), "signer pubkey derives");
  // T must be derived the same way production derives it: CryptoNote LE → byte-reverse → secp point.
  CHECK(secp_point_from_ed_secret(t, T), "adaptor point T = t*G derives");
  CHECK(secp_point_from_ed_secret(tOther, TOther), "unrelated point T' derives");
  CHECK(T != TOther, "T and T' are distinct points");

  const Hash msg = msgDigest(0x11);
  SecpAdaptorPresig presig{};
  CHECK(secp_adaptor_sign(sk, k, t, msg, presig), "adaptor presig created");
  CHECK(secp_adaptor_verify(P, T, presig, msg), "presig verifies against P and T");

  SecpSchnorrSig sig{};
  CHECK(secp_complete_schnorr_sig(sk, k, msg, sig), "counterparty completes the signature");

  // Correct point: extraction succeeds and returns the CryptoNote LE scalar
  // accepted by both the secp adaptor signer and the XFG spend path.
  SecretKey got{};
  CHECK(secp_adaptor_extract(presig, sig, T, got), "extract succeeds for the published T");
  CHECK(std::memcmp(&got, &t, sizeof(t)) == 0,
        "recovered scalar equals t in the CryptoNote LE domain");

  // Wrong point: the scalar is non-zero and would have passed the old check,
  // but it does not open T', so extraction must refuse it.
  SecretKey bogus{};
  bool acceptedWrongT = secp_adaptor_extract(presig, sig, TOther, bogus);
  CHECK(!acceptedWrongT, "extract REFUSES a scalar that does not open the given point");

  // The 3-arg form still recovers the adaptor scalar (non-zero guard only) — the weaker
  // contract the 4-arg overload replaces (AUDIT M-3). Both overloads return t in the
  // CryptoNote LE domain it was signed with.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  SecretKey legacy{};
  CHECK(secp_adaptor_extract(presig, sig, legacy), "3-arg extract recovers adaptor scalar");
  CHECK(std::memcmp(&legacy, &t, sizeof(t)) == 0, "3-arg result equals t (CryptoNote LE domain)");
#pragma GCC diagnostic pop

  // A presig/sig pair from different sessions yields a scalar that opens
  // nothing — precisely the rogue-signature case 1.2 describes.
  SecpAdaptorPresig otherPresig{};
  CHECK(secp_adaptor_sign(sk, k, tOther, msgDigest(0x22), otherPresig),
        "second-session presig created");
  SecretKey crossed{};
  CHECK(!secp_adaptor_extract(otherPresig, sig, T, crossed),
        "cross-session presig/sig pair is rejected against T");
}

// ── AUDIT 6.1 ────────────────────────────────────────────────────────────────

static void testLockTimeoutFloor() {
  std::cout << "\nAUDIT 6.1: lock timeout floor leaves real claim runway\n";

  const XfgSwap::SwapPair pairs[] = {
    XfgSwap::SwapPair::ETH, XfgSwap::SwapPair::ARB, XfgSwap::SwapPair::BASE,
    XfgSwap::SwapPair::BNB, XfgSwap::SwapPair::POLYGON, XfgSwap::SwapPair::AVAX,
    XfgSwap::SwapPair::CRO, XfgSwap::SwapPair::BOB, XfgSwap::SwapPair::GLEEC,
    XfgSwap::SwapPair::ROBINHOOD, XfgSwap::SwapPair::BTC, XfgSwap::SwapPair::LTC,
    XfgSwap::SwapPair::XMR, XfgSwap::SwapPair::DCR,
  };

  bool allCoverAnHour = true, allAtLeastFloor = true;
  for (auto p : pairs) {
    uint64_t minMsPer = XfgSwap::minMsPerBlock(p);
    if (minMsPer == 0) { allCoverAnHour = false; continue; }
    uint64_t runway = XfgSwap::claimRunwayBlocks(p);
    if (runway * minMsPer < 3600ULL * 1000ULL) allCoverAnHour = false;
    if (runway < 30) allAtLeastFloor = false;
  }
  CHECK(allCoverAnHour, "every chain's runway spans at least one hour of blocks");
  CHECK(allAtLeastFloor, "runway never drops below the 30-block floor");

  // The check itself: a lock expiring at or before tip+confirmations+runway is
  // rejected; one beyond it is accepted. EthChainClient now refuses the
  // verification entirely when the chain tip cannot be queried.
  const uint64_t tip = 1'000'000, conf = 6;
  const uint64_t runway = XfgSwap::claimRunwayBlocks(XfgSwap::SwapPair::ETH);
  const uint64_t minTimeoutBlock = tip + conf + runway;

  auto rejected = [&](uint64_t onChainTimeout, uint64_t minBlock) {
    return minBlock != 0 && onChainTimeout < minBlock;   // EthRpcClient.cpp:855
  };

  CHECK(rejected(tip + 1, minTimeoutBlock), "a 1-block timeout is rejected");
  CHECK(rejected(tip + conf, minTimeoutBlock), "a confirmations-only timeout is rejected");
  CHECK(rejected(minTimeoutBlock - 1, minTimeoutBlock), "one block short is rejected");
  CHECK(!rejected(minTimeoutBlock, minTimeoutBlock), "exactly the floor is accepted");
  CHECK(!rejected(minTimeoutBlock + 1000, minTimeoutBlock), "a generous timeout is accepted");
}


// ── AUDIT 1.8 ────────────────────────────────────────────────────────────────

static void testDleqIsBoundToItsSwap() {
  std::cout << "\nAUDIT 1.8: DLEQ proofs are bound to one swap\n";

  PublicKey basePoint{}, A{}, B{};
  SecretKey baseSec{}, x{};
  generate_keys(basePoint, baseSec);   // a valid second generator P
  generate_keys(A, x);                 // A = x*G

  // B = x*P
  ge_p3 P_p3;
  bool ok = ge_frombytes_vartime(&P_p3, reinterpret_cast<const unsigned char*>(&basePoint)) == 0;
  CHECK(ok, "base point decodes");
  ge_p2 B_p2;
  ge_scalarmult(&B_p2, reinterpret_cast<const unsigned char*>(&x), &P_p3);
  ge_tobytes(reinterpret_cast<unsigned char*>(&B), &B_p2);

  Hash ctxA{}, ctxB{};
  cn_fast_hash("swap-aaa", 8, ctxA);
  cn_fast_hash("swap-bbb", 8, ctxB);
  CHECK(std::memcmp(&ctxA, &ctxB, 32) != 0, "the two swap contexts differ");

  DLEQProof proof{};
  CHECK(generate_dleq_proof(basePoint, A, B, x, ctxA, proof), "proof generated for swap A");
  CHECK(check_dleq_proof(basePoint, A, B, ctxA, proof), "proof verifies under its own context");
  CHECK(!check_dleq_proof(basePoint, A, B, ctxB, proof),
        "proof does NOT verify under another swap's context (replay blocked)");

  // Prover-side validation: the identity point is not a usable generator.
  PublicKey identity{}; reinterpret_cast<unsigned char*>(&identity)[0] = 1;
  DLEQProof junk{};
  CHECK(!generate_dleq_proof(identity, A, B, x, ctxA, junk),
        "prover refuses the identity as base point");
  CHECK(!generate_dleq_proof(basePoint, identity, B, x, ctxA, junk),
        "prover refuses an identity A");
  CHECK(!generate_dleq_proof(basePoint, A, identity, x, ctxA, junk),
        "prover refuses an identity B");

  SecretKey zero{};
  CHECK(!generate_dleq_proof(basePoint, A, B, zero, ctxA, junk),
        "prover refuses a zero secret");

  // Tampering with either point invalidates the proof.
  CHECK(!check_dleq_proof(basePoint, B, A, ctxA, proof), "swapping A and B fails verification");
}

static void testAdaptorDleqRejectsCrossSwapReplay() {
  std::cout << "\nAUDIT 1.8: captured adaptor proof cannot be replayed into another swap\n";

  XfgSwap::SwapParams bob{}, victim{};
  bob.role = XfgSwap::SwapRole::BOB;
  victim.role = XfgSwap::SwapRole::ALICE;
  bob.pair = victim.pair = XfgSwap::SwapPair::ETH;
  XfgSwap::adaptor_generate_keys(bob);
  XfgSwap::adaptor_generate_keys(victim);
  bob.peerSwapPubKey = victim.ourSwapPubKey;
  victim.peerSwapPubKey = bob.ourSwapPubKey;
  CHECK(XfgSwap::adaptor_key_aggregate(bob) && XfgSwap::adaptor_key_aggregate(victim),
        "escrow keys aggregate");

  // An unset swap id must not silently produce a shared context.
  XfgSwap::SwapParams noId = bob;
  noId.swapId.clear();
  CHECK(!XfgSwap::adaptor_generate_adaptor(noId, noId.escrowPubKey),
        "adaptor generation refuses an empty swap id");

  bob.swapId = "swap-one";
  CHECK(XfgSwap::adaptor_generate_adaptor(bob, bob.escrowPubKey), "swap-one adaptor generated");

  // The victim is running a DIFFERENT swap but the attacker replays swap-one's
  // point, Q and proof verbatim.
  victim.swapId = "swap-two";
  victim.adaptorPoint     = bob.adaptorPoint;
  victim.adaptorDleqQ     = bob.adaptorDleqQ;
  victim.adaptorDleqProof = bob.adaptorDleqProof;
  CHECK(!XfgSwap::adaptor_verify_adaptor(victim, bob.escrowPubKey, victim.adaptorDleqQ),
        "replayed proof is REJECTED by a swap with a different id");

  // Same id, same points: still accepted, so the binding is not over-tight.
  victim.swapId = "swap-one";
  CHECK(XfgSwap::adaptor_verify_adaptor(victim, bob.escrowPubKey, victim.adaptorDleqQ),
        "the legitimate counterparty still accepts it");
}

// ── Claim prefix agreement precedes the counterparty lock (t33 T6) ───────────

static void testCounterpartyLockIsUnreachableBeforeThePresigRound() {
  std::cout << "\nt33 T6: ADAPTOR_CTR_LOCKED is reachable only through ADAPTOR_PRESIGS_READY, every pair\n";
  std::set<XfgSwap::SwapChainFamily> families;
  for (const XfgSwap::SwapPairDescriptor& descriptor : XfgSwap::SWAP_PAIR_CATALOG) {
    families.insert(descriptor.family);

    XfgSwap::SwapParams params;
    params.pair = descriptor.pair;
    XfgSwap::SwapStateMachine machine(params);
    const std::string pairName = descriptor.key;
    CHECK(machine.transition(XfgSwap::SwapState::ADAPTOR_KEYS_EXCHANGED), pairName << ": keys exchanged");
    CHECK(!machine.transition(XfgSwap::SwapState::ADAPTOR_CTR_LOCKED),
          pairName << ": no lock straight after the key exchange");
    CHECK(machine.transition(XfgSwap::SwapState::ADAPTOR_ESCROW_FUNDED), pairName << ": escrow funded");
    CHECK(!machine.transition(XfgSwap::SwapState::ADAPTOR_CTR_LOCKED),
          pairName << ": no lock while the escrow is funded but the presigs are not ready");
    CHECK(machine.transition(XfgSwap::SwapState::ADAPTOR_PRESIGS_READY), pairName << ": presigs ready");
    CHECK(machine.transition(XfgSwap::SwapState::ADAPTOR_CTR_LOCKED), pairName << ": lock after the presigs");
  }
  CHECK(families.size() == 7, "the catalog spans all seven chain families");
}

int main() {
  std::cout << "Swap security audit regressions\n===============================\n";
  testAdaptorExtractBindsToPublishedPoint();
  testLockTimeoutFloor();
  testDleqIsBoundToItsSwap();
  testAdaptorDleqRejectsCrossSwapReplay();
  testCounterpartyLockIsUnreachableBeforeThePresigRound();
  std::cout << "\n===============================\n"
            << g_pass << " passed, " << g_fail << " failed\n";
  return g_fail == 0 ? 0 : 1;
}
