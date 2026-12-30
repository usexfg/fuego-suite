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

#include "SwapDaemon/Utxo/UtxoFullNode.h"
#include "SwapDaemon/Utxo/UtxoHtlc.h"
#include "SwapDaemon/Utxo/UtxoPointLock.h"
#include "SwapDaemon/Bitcoin/BtcChainClient.h"
#include "SwapDaemon/Bitcoin/BtcRpcClient.h"
#include "SwapDaemon/BitcoinCash/BchChainClient.h"
#include "SwapDaemon/Utxo/BchPointLockSwap.h"
#include "SwapDaemon/Utxo/UtxoPointLockSwap.h"
#include <HTTP/httplib.h>
#include <thread>

#include <secp256k1.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL  %s\n", label);
  }
}
static void check(bool condition, const std::string& label) { check(condition, label.c_str()); }

static std::array<uint8_t, 32> filledKey(uint8_t byte) {
  std::array<uint8_t, 32> key;
  key.fill(byte);
  return key;
}

static std::vector<uint8_t> hex(const std::string& s) {
  std::vector<uint8_t> bytes;
  decodeHex(s, bytes);
  return bytes;
}

static const char* const LOCK_TXID = "4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b";
static const uint64_t LOCK_VALUE = 1234567;
static const uint64_t FEE = 2000;
static const uint32_t TIMEOUT = 850000;

static const char* const HTLC_SCRIPT =
    "63a820deb0e38ced1e41de6f92e70e80c418d2d356afaaa99e26f5939dbc7d3ef4772a882102466d7fcae563e5cb"
    "09a0d1870bb580344804617879a14949cf22285f1bae3f27ac670350f80cb17521034f355bdcb7cc0af728ef3cce"
    "b9615d90684bb5b2ca5f859ab0f0b704075871aaac68";

static const char* const P2WSH_CLAIM =
    "020000000001013ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a0100000000fdff"
    "ffff01b7ce1200000000001976a914531260aa2a199e228c537dfa42c82bea2c7c1f4d88ac0447304402205083a1"
    "7905e4cf413a191b0b6e5593b65df79860083a778f8703cb2d5dfb27d30220499132bbb11df2a91025baba21706d"
    "203b536c70a5bd24ddc3e7c5c483b6b64c0120333333333333333333333333333333333333333333333333333333"
    "333333333301017263a820deb0e38ced1e41de6f92e70e80c418d2d356afaaa99e26f5939dbc7d3ef4772a882102"
    "466d7fcae563e5cb09a0d1870bb580344804617879a14949cf22285f1bae3f27ac670350f80cb17521034f355bdc"
    "b7cc0af728ef3cceb9615d90684bb5b2ca5f859ab0f0b704075871aaac6800000000";
static const char* const P2WSH_REFUND =
    "020000000001013ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a0100000000feff"
    "ffff01b7ce1200000000001976a914fc7250a211deddc70ee5a2738de5f07817351cef88ac03473044022047f331"
    "fde789745d6303e7b2fb3e4b0503020e3498a3b5a53c3ba68d22874655022049d5d27735a2e4ee60cd62e1c7be9d"
    "d1324a4f5278ea5b47ad12c2bfd8ad5e2301007263a820deb0e38ced1e41de6f92e70e80c418d2d356afaaa99e26"
    "f5939dbc7d3ef4772a882102466d7fcae563e5cb09a0d1870bb580344804617879a14949cf22285f1bae3f27ac67"
    "0350f80cb17521034f355bdcb7cc0af728ef3cceb9615d90684bb5b2ca5f859ab0f0b704075871aaac6850f80c00";
static const char* const P2SH_CLAIM =
    "02000000013ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a01000000de47304402"
    "205e3c7e62f826d3733a9e00f4bcbdfdc53df7eb591410f631afda7599a1bd9c5e02204d9cd1d30a185d4aacf5da"
    "d82ecc57640d73fee8c391ed0db4fc9eda45deba5941203333333333333333333333333333333333333333333333"
    "333333333333333333514c7263a820deb0e38ced1e41de6f92e70e80c418d2d356afaaa99e26f5939dbc7d3ef477"
    "2a882102466d7fcae563e5cb09a0d1870bb580344804617879a14949cf22285f1bae3f27ac670350f80cb1752103"
    "4f355bdcb7cc0af728ef3cceb9615d90684bb5b2ca5f859ab0f0b704075871aaac68fdffffff01b7ce1200000000"
    "001976a914531260aa2a199e228c537dfa42c82bea2c7c1f4d88ac00000000";
static const char* const P2SH_REFUND =
    "02000000013ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a01000000bd47304402"
    "205fa0accbe73779a30880d707e98ab77b589fdf4610195d824e752a758ee995f6022001876c26e8ebb2a9899af7"
    "267f8c73e3fb5b342f71da6685b9fefc1dc90d647c41004c7263a820deb0e38ced1e41de6f92e70e80c418d2d356"
    "afaaa99e26f5939dbc7d3ef4772a882102466d7fcae563e5cb09a0d1870bb580344804617879a14949cf22285f1b"
    "ae3f27ac670350f80cb17521034f355bdcb7cc0af728ef3cceb9615d90684bb5b2ca5f859ab0f0b704075871aaac"
    "68feffffff01b7ce1200000000001976a914fc7250a211deddc70ee5a2738de5f07817351cef88ac50f80c00";

// Sighash digests of the four transactions above, computed independently with
// python-bitcoinlib 0.11.2: SignatureHash(script, tx, 0, hashtype,
// amount=1234567, sigversion=SIGVERSION_WITNESS_V0), hashtype 0x01 for P2WSH
// and 0x41 (ALL|FORKID, BCH) for P2SH. See tests/vectors/utxo_htlc_sighash.py.
static const char* const P2WSH_CLAIM_DIGEST = "f6569368496949ca0b929137b630602a3dff1638740828fa150c83cd4a326e4c";
static const char* const P2WSH_REFUND_DIGEST = "cc4cb1006376fc2c0af9c323173f739b0132f709a2d643c4b65c528b965bfcd5";
static const char* const P2SH_CLAIM_DIGEST = "07f860638cb6c7f2a589a37d492e48e4bfc947990fa2f172f91164571e328ed1";
static const char* const P2SH_REFUND_DIGEST = "4416a31dae6df14d2cddf9bffbba77d985bb79b91142b8bb001ba8e15e82a2d8";

struct Fixture {
  std::vector<uint8_t> secret = std::vector<uint8_t>(32, 0x33);
  std::vector<uint8_t> alicePub;
  std::vector<uint8_t> bobPub;
  UtxoHtlcTerms terms;
  std::vector<uint8_t> script;

  Fixture() {
    compressedPublicKey(filledKey(0x11), alicePub);
    compressedPublicKey(filledKey(0x22), bobPub);
    terms.hashLock = sha256Digest(secret);
    terms.recipientPubKey = bobPub;
    terms.senderPubKey = alicePub;
    terms.timeoutBlock = TIMEOUT;
    script = buildHtlcScript(terms);
  }

  UtxoHtlcSpend claimSpend() const {
    UtxoHtlcSpend spend;
    spend.lock = {LOCK_TXID, 1};
    spend.lockValue = LOCK_VALUE;
    spend.htlcScript = script;
    spend.signingKey = filledKey(0x22);
    spend.destinationScript = p2pkhScriptForPubKey(bobPub);
    spend.fee = FEE;
    return spend;
  }

  UtxoHtlcSpend refundSpend() const {
    UtxoHtlcSpend spend = claimSpend();
    spend.signingKey = filledKey(0x11);
    spend.destinationScript = p2pkhScriptForPubKey(alicePub);
    return spend;
  }
};

// The DER signature is the first witness item (P2WSH) or the first push of
// the scriptSig (P2SH); both begin with a one-byte length here.
static std::vector<uint8_t> firstSignature(const std::vector<uint8_t>& rawTx, bool witness) {
  if (witness) {
    const size_t outputEnd = 4 + 2 + 1 + 36 + 1 + 4 + 1 + 8 + 1 + 25;
    const size_t sigLen = rawTx[outputEnd + 1];
    return std::vector<uint8_t>(rawTx.begin() + outputEnd + 2, rawTx.begin() + outputEnd + 2 + sigLen);
  }
  const size_t scriptSigStart = 4 + 1 + 36 + 1;
  const size_t sigLen = rawTx[scriptSigStart];
  return std::vector<uint8_t>(rawTx.begin() + scriptSigStart + 1,
                              rawTx.begin() + scriptSigStart + 1 + sigLen);
}

static bool signatureVerifies(const std::vector<uint8_t>& derWithType, const std::string& digestHex,
                              const std::vector<uint8_t>& pubKey) {
  secp256k1_context* ctx = secp256k1_context_create(SECP256K1_CONTEXT_VERIFY);
  secp256k1_ecdsa_signature sig;
  secp256k1_pubkey pub;
  const std::vector<uint8_t> digest = hex(digestHex);
  const bool ok =
      derWithType.size() > 1 &&
      secp256k1_ecdsa_signature_parse_der(ctx, &sig, derWithType.data(), derWithType.size() - 1) &&
      secp256k1_ec_pubkey_parse(ctx, &pub, pubKey.data(), pubKey.size()) &&
      secp256k1_ecdsa_verify(ctx, &sig, digest.data(), &pub) == 1;
  secp256k1_context_destroy(ctx);
  return ok;
}

static void testScriptLayout() {
  Fixture f;
  check(encodeHex(f.script) == HTLC_SCRIPT, "HTLC script bytes are the reference layout");
  UtxoHtlcTerms parsed;
  check(parseHtlcScript(f.script, parsed) && parsed.timeoutBlock == TIMEOUT &&
            parsed.recipientPubKey == f.bobPub && parsed.senderPubKey == f.alicePub &&
            parsed.hashLock == f.terms.hashLock,
        "parse recovers every term");
  std::vector<uint8_t> extended = f.script;
  extended.push_back(0x51);
  check(!parseHtlcScript(extended, parsed), "trailing opcode rejected");
  std::vector<uint8_t> swapped = f.script;
  swapped[71] = 0x63;
  check(!parseHtlcScript(swapped, parsed), "altered opcode rejected");
  UtxoHtlcTerms singleOpcodeTimeout = f.terms;
  singleOpcodeTimeout.timeoutBlock = 16;
  check(buildHtlcScript(singleOpcodeTimeout).empty(), "timeouts that need OP_n are refused");
  UtxoHtlcTerms uncompressed = f.terms;
  uncompressed.senderPubKey[0] = 0x04;
  check(buildHtlcScript(uncompressed).empty(), "non-compressed sender key refused");
}

static void testSpendTransactions() {
  Fixture f;
  struct Case {
    UtxoHtlcEncoding encoding;
    bool claim;
    const char* expected;
    const char* digest;
    const char* label;
  } cases[] = {
      {UtxoHtlcEncoding::P2WSH, true, P2WSH_CLAIM, P2WSH_CLAIM_DIGEST, "P2WSH claim"},
      {UtxoHtlcEncoding::P2WSH, false, P2WSH_REFUND, P2WSH_REFUND_DIGEST, "P2WSH refund"},
      {UtxoHtlcEncoding::P2SH_FORKID, true, P2SH_CLAIM, P2SH_CLAIM_DIGEST, "P2SH claim"},
      {UtxoHtlcEncoding::P2SH_FORKID, false, P2SH_REFUND, P2SH_REFUND_DIGEST, "P2SH refund"},
  };
  for (const Case& c : cases) {
    std::vector<uint8_t> rawTx;
    std::string error;
    const bool built = c.claim ? buildHtlcClaim(c.encoding, f.claimSpend(), f.secret, rawTx, error)
                               : buildHtlcRefund(c.encoding, f.refundSpend(), rawTx, error);
    const std::string label(c.label);
    check(built && encodeHex(rawTx) == c.expected, (label + " bytes are stable").c_str());
    const std::vector<uint8_t> signer = c.claim ? f.bobPub : f.alicePub;
    check(signatureVerifies(firstSignature(rawTx, c.encoding == UtxoHtlcEncoding::P2WSH), c.digest, signer),
          (label + " signature verifies against the independent digest").c_str());
    std::vector<UtxoTxOutput> outputs;
    check(parseTransactionOutputs(rawTx, outputs) && outputs.size() == 1 &&
              outputs[0].value == LOCK_VALUE - FEE,
          (label + " pays the lock value minus fee").c_str());
    check(rawTx.size() <= htlcSpendVirtualSize(c.encoding, c.claim) * 4,
          (label + " fits its size estimate").c_str());
  }
}

static void testSpendRefusals() {
  Fixture f;
  std::vector<uint8_t> rawTx;
  std::string error;
  UtxoHtlcSpend wrongClaimer = f.claimSpend();
  wrongClaimer.signingKey = filledKey(0x11);
  check(!buildHtlcClaim(UtxoHtlcEncoding::P2WSH, wrongClaimer, f.secret, rawTx, error),
        "claim with the sender's key refused");
  check(!buildHtlcRefund(UtxoHtlcEncoding::P2WSH, f.claimSpend(), rawTx, error),
        "refund with the recipient's key refused");
  std::vector<uint8_t> wrongSecret(32, 0x34);
  check(!buildHtlcClaim(UtxoHtlcEncoding::P2WSH, f.claimSpend(), wrongSecret, rawTx, error),
        "claim with a wrong preimage refused");
  UtxoHtlcSpend dust = f.claimSpend();
  dust.fee = LOCK_VALUE;
  check(!buildHtlcClaim(UtxoHtlcEncoding::P2WSH, dust, f.secret, rawTx, error),
        "fee consuming the whole lock refused");
}

static void testPreimageExtraction() {
  Fixture f;
  const UtxoOutpoint lock{LOCK_TXID, 1};
  std::vector<uint8_t> preimage;
  check(extractHtlcPreimage(UtxoHtlcEncoding::P2WSH, hex(P2WSH_CLAIM), lock, f.script, preimage) &&
            preimage == f.secret,
        "P2WSH claim reveals the secret");
  preimage.clear();
  check(extractHtlcPreimage(UtxoHtlcEncoding::P2SH_FORKID, hex(P2SH_CLAIM), lock, f.script, preimage) &&
            preimage == f.secret,
        "P2SH claim reveals the secret");
  check(!extractHtlcPreimage(UtxoHtlcEncoding::P2WSH, hex(P2WSH_REFUND), lock, f.script, preimage),
        "refund reveals nothing");
  const UtxoOutpoint otherOutput{LOCK_TXID, 0};
  check(!extractHtlcPreimage(UtxoHtlcEncoding::P2WSH, hex(P2WSH_CLAIM), otherOutput, f.script, preimage),
        "claim of another outpoint is not this lock's claim");
}

// The byte sequence `find` occurs once in `rawTx`; the copy has `replacement` there.
static std::vector<uint8_t> withBytesReplaced(std::vector<uint8_t> rawTx, const std::vector<uint8_t>& find,
                                              const std::vector<uint8_t>& replacement) {
  const auto at = std::search(rawTx.begin(), rawTx.end(), find.begin(), find.end());
  if (at == rawTx.end() || std::search(at + 1, rawTx.end(), find.begin(), find.end()) != rawTx.end()) return {};
  const size_t offset = static_cast<size_t>(at - rawTx.begin());
  rawTx.erase(rawTx.begin() + offset, rawTx.begin() + offset + find.size());
  rawTx.insert(rawTx.begin() + offset, replacement.begin(), replacement.end());
  return rawTx;
}

// The claimer picks how the branch selector is encoded. A reader that knew
// only OP_1 could be kept from the secret by a claim that is still valid.
static void testPreimageExtractionIgnoresTheSelectorEncoding() {
  Fixture f;
  const UtxoOutpoint lock{LOCK_TXID, 1};
  std::vector<uint8_t> selectorThenScript = {0x51, 0x4c, static_cast<uint8_t>(f.script.size())};
  selectorThenScript.insert(selectorThenScript.end(), f.script.begin(), f.script.end());
  for (const uint8_t selector : {0x52, 0x60, 0x4f}) {
    std::vector<uint8_t> otherSelector = selectorThenScript;
    otherSelector[0] = selector;
    const std::vector<uint8_t> claim = withBytesReplaced(hex(P2SH_CLAIM), selectorThenScript, otherSelector);
    std::vector<uint8_t> preimage;
    check(!claim.empty() && extractHtlcPreimage(UtxoHtlcEncoding::P2SH_FORKID, claim, lock, f.script, preimage) &&
              preimage == f.secret,
          ("a P2SH claim with selector opcode " + std::to_string(selector) + " still reveals the secret").c_str());
  }
  std::vector<uint8_t> witnessSelectorThenScript = {0x01, 0x01, static_cast<uint8_t>(f.script.size())};
  witnessSelectorThenScript.insert(witnessSelectorThenScript.end(), f.script.begin(), f.script.end());
  std::vector<uint8_t> otherWitnessSelector = witnessSelectorThenScript;
  otherWitnessSelector[1] = 0x02;
  const std::vector<uint8_t> witnessClaim =
      withBytesReplaced(hex(P2WSH_CLAIM), witnessSelectorThenScript, otherWitnessSelector);
  std::vector<uint8_t> preimage;
  check(!witnessClaim.empty() &&
            extractHtlcPreimage(UtxoHtlcEncoding::P2WSH, witnessClaim, lock, f.script, preimage) &&
            preimage == f.secret,
        "a P2WSH claim with a non-minimal selector still reveals the secret");
}

static void testAmountsAndKeys() {
  uint64_t units = 0;
  check(formatCoinAmount(12345678) == "0.12345678", "8 decimals kept");
  check(formatCoinAmount(2100000000000000ULL) == "21000000.00000000", "supply formats exactly");
  check(parseCoinAmount(Common::JsonValue::fromString("[0.12345678]")[0], units) && units == 12345678,
        "decimal amount parses exactly");
  check(parseCoinAmount(Common::JsonValue::fromString("[20999999.9769]")[0], units) &&
            units == 2099999997690000ULL,
        "large decimal amount parses exactly");
  check(parseCoinAmount(Common::JsonValue::fromString("[3]")[0], units) && units == 300000000,
        "integer amount parses");
  check(!parseCoinAmount(Common::JsonValue::fromString("[-0.1]")[0], units), "negative amount refused");

  // WIF of key 0x11..11, compressed, mainnet version 0x80.
  const std::string mainnetWif = "KwntMbt59tTsj8xqpqYqRRWufyjGunvhSyeMo3NTYpFYzZbXJ5Hp";
  std::array<uint8_t, 32> key{};
  check(decodeWif(bitcoinNetworkParams(UtxoNetwork::MAINNET), mainnetWif, key) && key == filledKey(0x11),
        "mainnet WIF decodes on mainnet");
  check(!decodeWif(bitcoinNetworkParams(UtxoNetwork::REGTEST), mainnetWif, key),
        "mainnet WIF refused on regtest");

  Fixture f;
  std::vector<uint8_t> script;
  const std::string address = p2pkhAddress(bitcoinNetworkParams(UtxoNetwork::REGTEST), f.bobPub);
  check(p2pkhScriptForAddress(bitcoinNetworkParams(UtxoNetwork::REGTEST), address, script) &&
            script == p2pkhScriptForPubKey(f.bobPub),
        "regtest P2PKH address round-trips");
  check(!p2pkhScriptForAddress(bitcoinNetworkParams(UtxoNetwork::MAINNET), address, script),
        "regtest address refused on mainnet");
  // References: python-bitcoinlib segwit_addr.encode, which reproduces BIP173's vectors.
  check(htlcFundingAddress(UtxoHtlcEncoding::P2WSH, bitcoinNetworkParams(UtxoNetwork::REGTEST), f.script) ==
            "bcrt1q2jw0l8yerf4rrkyjvwsz45dw240t8lnpk0ww2973xy870ywsvp7qltr72w",
        "regtest P2WSH lock address");
  check(htlcFundingAddress(UtxoHtlcEncoding::P2WSH, bitcoinNetworkParams(UtxoNetwork::MAINNET), f.script) ==
            "bc1q2jw0l8yerf4rrkyjvwsz45dw240t8lnpk0ww2973xy870ywsvp7q96lh9m",
        "mainnet P2WSH lock address");
  check(htlcFundingAddress(UtxoHtlcEncoding::P2WSH, litecoinNetworkParams(UtxoNetwork::REGTEST), f.script) ==
            "rltc1q2jw0l8yerf4rrkyjvwsz45dw240t8lnpk0ww2973xy870ywsvp7qhgfp9r",
        "Litecoin regtest P2WSH lock address");
  const std::vector<uint8_t> bip173Script = hex(
      "210279be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798ac");
  check(htlcFundingAddress(UtxoHtlcEncoding::P2WSH, bitcoinNetworkParams(UtxoNetwork::TESTNET), bip173Script) ==
            "tb1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3q0sl5k7",
        "BIP173 P2WSH test vector");
}

// ── A scripted full node ─────────────────────────────────────────────────

struct FakeNode {
  std::vector<std::string> sent;
  struct Block {
    std::string hash;
    std::vector<std::string> txJson;
  };
  std::vector<Block> chain;  // index = height
  std::map<std::string, std::string> unspent;  // "txid:vout" → gettxout JSON
  std::string chainName = "regtest";
  bool initialDownload = false;
  bool walletLoaded = true;
  bool privateKeys = true;
  std::string walletTxJson;
  std::string walletListJson = "[]";
  int sendErrorCode = 0;
  std::vector<std::string> calls;

  static std::string blockHash(uint64_t height, char fork) {
    std::string h(64, '0');
    const std::string tail = std::to_string(height);
    h.replace(64 - tail.size(), tail.size(), tail);
    h[0] = fork;
    return h;
  }

  void growTo(uint64_t height, char fork) {
    chain.resize(height + 1);
    for (uint64_t h = 0; h <= height; ++h)
      if (chain[h].hash.empty()) chain[h].hash = blockHash(h, fork);
  }

  UtxoRpcCall rpc() {
    return [this](const std::string& method, const std::string& params, Common::JsonValue& result,
                  std::string& error) {
      calls.push_back(method);
      const Common::JsonValue args = Common::JsonValue::fromString(params);
      std::string json;
      if (method == "getblockcount") {
        json = std::to_string(chain.size() - 1);
      } else if (method == "getblockhash") {
        const uint64_t h = static_cast<uint64_t>(args[0].getInteger());
        if (h >= chain.size()) {
          error = "Block height out of range";
          return false;
        }
        json = "\"" + chain[h].hash + "\"";
      } else if (method == "getblock") {
        for (const auto& block : chain) {
          if (block.hash != args[0].getString()) continue;
          json = "{\"tx\":[";
          for (size_t i = 0; i < block.txJson.size(); ++i) json += (i ? "," : "") + block.txJson[i];
          json += "]}";
        }
        if (json.empty()) {
          error = "Block not found";
          return false;
        }
      } else if (method == "sendrawtransaction") {
        sent.push_back(args[0].getString());
        json = "\"" + std::string(64, 'c') + "\"";
      } else if (method == "getrawtransaction" && !sent.empty()) {
        json = "{\"hex\":\"" + sent.back() + "\",\"confirmations\":0}";
      } else if (method == "gettxout") {
        const std::string key = args[0].getString() + ":" + std::to_string(args[1].getInteger());
        auto it = unspent.find(key);
        json = it == unspent.end() ? "null" : it->second;
      } else if (method == "getblockchaininfo") {
        json = "{\"chain\":\"" + chainName + "\",\"initialblockdownload\":" +
               (initialDownload ? "true" : "false") + "}";
      } else if (method == "getwalletinfo") {
        if (!walletLoaded) {
          error = "No wallet is loaded";
          return false;
        }
        json = std::string("{\"private_keys_enabled\":") + (privateKeys ? "true" : "false") + "}";
      } else if (method == "sendtoaddress") {
        error = utxoRpcError(method, Common::JsonValue::fromString("{\"code\":" + std::to_string(sendErrorCode) +
                                                                   ",\"message\":\"m\"}"));
        return false;
      } else if (method == "listtransactions") {
        json = walletListJson;
      } else if (method == "gettransaction") {
        json = walletTxJson;
      } else {
        error = "Method not found";
        return false;
      }
      result = Common::JsonValue::fromString("[" + json + "]")[0];
      return true;
    };
  }
};

static std::string spendingTxJson(const std::string& txid, const std::string& rawHex) {
  return "{\"txid\":\"" + txid + "\",\"hex\":\"" + rawHex + "\",\"vin\":[{\"txid\":\"" +
         std::string(LOCK_TXID) + "\",\"vout\":1}]}";
}

static std::string unrelatedTxJson() {
  return "{\"txid\":\"" + std::string(64, 'e') + "\",\"hex\":\"00\",\"vin\":[{\"coinbase\":\"00\"}]}";
}

static void testSpendTracker() {
  const UtxoOutpoint lock{LOCK_TXID, 1};
  const std::string claimTxid(64, 'c');
  FakeNode node;
  node.growTo(103, 'a');
  for (auto& block : node.chain) block.txJson.push_back(unrelatedTxJson());
  node.unspent[lock.key()] = "{\"value\":0.01234567,\"confirmations\":4,\"scriptPubKey\":{\"hex\":\"00\"}}";

  UtxoSpendTracker tracker(2);
  UtxoSpend spend;
  std::string error;
  check(!tracker.findSpend(node.rpc(), lock, 100, spend, error) && error.empty(),
        "unspent lock: no spend and no block scan");
  check(std::count(node.calls.begin(), node.calls.end(), "getblock") == 0, "unspent lock costs no getblock");

  node.unspent.clear();
  node.chain[102].txJson.push_back(spendingTxJson(claimTxid, P2WSH_CLAIM));
  check(!tracker.findSpend(node.rpc(), lock, 100, spend, error) && error.empty(),
        "spend beyond the per-call budget is not found yet");
  check(tracker.findSpend(node.rpc(), lock, 100, spend, error) && spend.blockHeight == 102 &&
            spend.confirmations == 2 && spend.spendingTxid == claimTxid &&
            encodeHex(spend.rawTx) == P2WSH_CLAIM,
        "spend found in block 102 with 2 confirmations");

  node.growTo(104, 'a');
  check(tracker.findSpend(node.rpc(), lock, 100, spend, error) && spend.confirmations == 3,
        "confirmations grow with the tip");

  // Reorg: blocks 102.. are replaced; the claim lands in the new block 103.
  node.chain.resize(102);
  node.growTo(104, 'b');
  node.chain[103].txJson.push_back(spendingTxJson(claimTxid, P2WSH_CLAIM));
  node.calls.clear();
  bool found = false;
  for (int i = 0; i < 4 && !found; ++i) found = tracker.findSpend(node.rpc(), lock, 100, spend, error);
  check(found && spend.blockHeight == 103 && spend.confirmations == 2,
        "reorged claim rediscovered in its new block");

  // Reorg that removes the claim entirely: lock unspent again.
  node.chain.resize(103);
  node.growTo(104, 'd');
  node.unspent[lock.key()] = "{\"value\":0.01234567,\"confirmations\":5,\"scriptPubKey\":{\"hex\":\"00\"}}";
  check(!tracker.findSpend(node.rpc(), lock, 100, spend, error) && error.empty(),
        "claim reorged out: lock reported unspent");

  check(!tracker.findSpend(node.rpc(), lock, 0, spend, error) && !error.empty(),
        "unknown lock height refused");
}

static void testLockVerification() {
  Fixture f;
  const UtxoOutpoint lock{LOCK_TXID, 1};
  FakeNode node;
  node.growTo(10, 'a');
  UtxoLockExpectation expected;
  expected.scriptPubKey = htlcScriptPubKey(UtxoHtlcEncoding::P2WSH, f.script);
  expected.minValue = LOCK_VALUE;
  expected.minConfirmations = 3;
  const std::string spk = encodeHex(expected.scriptPubKey);

  check(!verifyLockedOutput(node.rpc(), lock, expected).success, "missing output fails");
  node.unspent[lock.key()] = "{\"value\":0.01234567,\"confirmations\":3,\"scriptPubKey\":{\"hex\":\"" + spk + "\"}}";
  const ChainClientResult ok = verifyLockedOutput(node.rpc(), lock, expected);
  check(ok.success && ok.confirmations == 3 && ok.outputIndex == 1, "exact lock verifies");
  node.unspent[lock.key()] = "{\"value\":0.01234566,\"confirmations\":3,\"scriptPubKey\":{\"hex\":\"" + spk + "\"}}";
  check(!verifyLockedOutput(node.rpc(), lock, expected).success, "one unit short fails");
  node.unspent[lock.key()] = "{\"value\":0.01234567,\"confirmations\":2,\"scriptPubKey\":{\"hex\":\"" + spk + "\"}}";
  check(!verifyLockedOutput(node.rpc(), lock, expected).success, "too few confirmations fails");
  node.unspent[lock.key()] = "{\"value\":0.01234567,\"confirmations\":3,\"scriptPubKey\":{\"hex\":\"0014" +
                             std::string(40, '0') + "\"}}";
  check(!verifyLockedOutput(node.rpc(), lock, expected).success, "different script fails");
  const UtxoOutpoint injected{"\",\"x", 0};
  check(!verifyLockedOutput(node.rpc(), injected, expected).success, "non-hex txid never reaches the node");
}

static void testWalletOutputIndex() {
  FakeNode node;
  node.walletTxJson = std::string("{\"hex\":\"") + P2WSH_CLAIM + "\",\"blockhash\":\"" + std::string(64, 'b') + "\"}";
  uint32_t vout = 9;
  std::string error;
  Fixture f;
  check(findWalletOutputIndex(node.rpc(), LOCK_TXID, p2pkhScriptForPubKey(f.bobPub), vout, error) && vout == 0,
        "wallet output index found by script");
  check(!findWalletOutputIndex(node.rpc(), LOCK_TXID, p2pkhScriptForPubKey(f.alicePub), vout, error),
        "absent script reported");
}

static void testWalletTransactionPays() {
  FakeNode node;
  node.walletTxJson = std::string("{\"hex\":\"") + P2WSH_CLAIM + "\"}";
  Fixture f;
  std::vector<uint8_t> raw;
  std::vector<UtxoTxOutput> outputs;
  check(decodeHex(P2WSH_CLAIM, raw) && parseTransactionOutputs(raw, outputs) && !outputs.empty(),
        "claim vector parses");
  if (outputs.empty()) return;
  const std::vector<uint8_t> paid = p2pkhScriptForPubKey(f.bobPub);
  check(walletTransactionPays(node.rpc(), LOCK_TXID, paid, outputs[0].value),
        "a prior send is recognised by script and exact value, whatever address format the node reports");
  check(!walletTransactionPays(node.rpc(), LOCK_TXID, paid, outputs[0].value + 1),
        "a send of another amount is not the lock");
  check(!walletTransactionPays(node.rpc(), LOCK_TXID, p2pkhScriptForPubKey(f.alicePub), outputs[0].value),
        "a send to another script is not the lock");
}

static void testNodeHealth() {
  FakeNode node;
  check(checkNodeHealth(node.rpc(), "regtest").ready, "synced regtest node with wallet is ready");
  check(!checkNodeHealth(node.rpc(), "main").ready, "chain mismatch not ready");
  node.initialDownload = true;
  check(!checkNodeHealth(node.rpc(), "regtest").ready, "initial block download not ready");
  node.initialDownload = false;
  node.walletLoaded = false;
  check(!checkNodeHealth(node.rpc(), "regtest").ready, "no wallet not ready");
  node.walletLoaded = true;
  node.privateKeys = false;
  check(!checkNodeHealth(node.rpc(), "regtest").ready, "watch-only wallet not ready");
}

// The answer to the buyer's lock was lost: all that is left is the wallet's own
// payment, which the seller may since have spent.
static void testPointLockIsTakenUpFromTheWalletsPayment() {
  Fixture f;
  FakeNode node;
  node.growTo(103, 'a');

  httplib::Server server;
  server.Post("/", [&node](const httplib::Request& request, httplib::Response& response) {
    const Common::JsonValue call = Common::JsonValue::fromString(request.body);
    Common::JsonValue result;
    std::string error;
    const bool ok = node.rpc()(call("method").getString(), call("params").toString(), result, error);
    std::string body = ok ? "{\"result\":" + result.toString() + "}" : "{\"error\":{\"message\":\"" + error + "\"}}";
    if (call("method").getString() == "sendtoaddress")
      body = "{\"error\":{\"code\":" + std::to_string(node.sendErrorCode) + ",\"message\":\"m\"}}";
    response.set_content(body, "application/json");
  });
  const int port = server.bind_to_any_port("127.0.0.1");
  std::thread serving([&server] { server.listen_after_bind(); });

  std::vector<uint8_t> pointKey;
  compressedPublicKey(filledKey(0x44), pointKey);
  SwapParams params;
  params.swapId = "lost";
  params.pair = SwapPair::BTC;
  params.role = SwapRole::ALICE;
  params.lockType = SwapLockType::PTLC;
  params.ctrPubKey = encodeHex(f.bobPub);
  params.secpPubHex = encodeHex(pointKey);
  params.ctrDeadline = 500;
  params.ctrAmount = LOCK_VALUE;

  PointLockTerms terms;
  std::copy(f.alicePub.begin() + 1, f.alicePub.end(), terms.aliceKey.begin());
  std::copy(f.bobPub.begin() + 1, f.bobPub.end(), terms.bobKey.begin());
  terms.timeoutBlock = 500;
  std::copy(pointKey.begin(), pointKey.end(), terms.adaptorPoint.begin());
  std::vector<uint8_t> script;
  check(pointLockScriptPubKey(terms, script) && script.size() == 34, "the point lock's script");
  std::vector<uint8_t> value;
  for (int i = 0; i < 8; ++i) value.push_back(static_cast<uint8_t>(static_cast<uint64_t>(LOCK_VALUE) >> (8 * i)));
  const std::string payment = "02000000" "01" + std::string(64, '0') + "00000000" "00" "ffffffff" "01" +
                              encodeHex(value) + "22" + encodeHex(script) + "00000000";
  node.walletTxJson = "{\"hex\":\"" + payment + "\"}";

  {
    BtcChainClient client(std::make_unique<BtcRpcClient>("127.0.0.1", static_cast<uint16_t>(port), "u", "p"),
                          "KwntMbt59tTsj8xqpqYqRRWufyjGunvhSyeMo3NTYpFYzZbXJ5Hp", UtxoNetwork::MAINNET);
    ChainClientResult found;
    check(client.findLock(params, found) == IChainClient::LockSearch::UNKNOWN,
          "a wallet that shows no payment proves nothing");
    node.walletListJson = "[{\"category\":\"send\",\"amount\":-0.01234567,\"txid\":\"" +
                          std::string(LOCK_TXID) + "\"}]";
    check(client.findLock(params, found) == IChainClient::LockSearch::FOUND && found.txId == LOCK_TXID,
          "the payment is found among the wallet's sends");

    params.ctrLockTxId = LOCK_TXID;
    node.calls.clear();
    const ChainClientResult taken = client.matchOwnLock(params);
    check(taken.success && !taken.chainState.empty() && taken.outputIndex == 0,
          "the lock is rebuilt from it although its output is already spent");
    check(std::count(node.calls.begin(), node.calls.end(), "sendtoaddress") == 0, "and nothing is paid again");

    // A payment the wallet replaced, dropped or gave up is not the lock.
    const std::string live(64, '5'), mined(64, '6');
    const auto entry = [](const std::string& txid, const std::string& extra) {
      return "{\"category\":\"send\",\"amount\":-0.01234567,\"txid\":\"" + txid + "\"" + extra + "}";
    };
    for (const std::string dead : {",\"abandoned\":true", ",\"confirmations\":-2", ",\"replaced_by_txid\":\"aa\""}) {
      node.walletListJson = "[" + entry(LOCK_TXID, dead) + "]";
      check(client.findLock(params, found) == IChainClient::LockSearch::UNKNOWN, ("a dead payment: " + dead).c_str());
      node.walletListJson = "[" + entry(live, ",\"confirmations\":0") + "," + entry(LOCK_TXID, dead) + "]";
      check(client.findLock(params, found) == IChainClient::LockSearch::FOUND && found.txId == live,
            "the live one beside it");
    }
    node.walletListJson = "[" + entry(live, ",\"confirmations\":0") + "," + entry(mined, ",\"confirmations\":3") + "]";
    check(client.findLock(params, found) == IChainClient::LockSearch::FOUND && found.txId == mined,
          "a mined payment is preferred");

    node.walletListJson = "[" + entry(live, ",\"confirmations\":1") + "]";
    node.walletTxJson = "{\"hex\":\"" + payment + "\",\"details\":[{\"abandoned\":true}]}";
    const ChainClientResult refused = client.matchOwnLock(params);
    check(!refused.success && refused.error.find("was replaced or given up") != std::string::npos,
          "record-lock refuses a dead payment");
    node.walletTxJson = "{\"hex\":\"" + payment + "\",\"confirmations\":-1}";
    check(!client.matchOwnLock(params).success, "and a conflicted one");
    node.walletTxJson = "{\"hex\":\"" + payment + "\"}";

    // Only the wallet's own refusal clears the intent.
    node.walletListJson = "[]";
    for (const int code : {-6, -13, -4, 0}) {
      node.sendErrorCode = code;
      const ChainClientResult sent = client.lock(params);
      check(!sent.success && sent.nothingSent == (code == -6 || code == -13),
            ("sendtoaddress error " + std::to_string(code)).c_str());
    }

    SwapParams other = params;
    other.ctrAmount = LOCK_VALUE + 1;
    check(!client.matchOwnLock(other).success, "a payment of another amount is not the lock");
  }
  server.stop();
  serving.join();
}

// Point-lock records, and their output scripts, as the encoder of the build before
// the lock committed to T wrote them: Alice's key is 0x11.., Bob's 0x22.., t 0x44..,
// lock aa..:1 of LOCK_VALUE, timeout 2000.
static const char* const EARLIER_TAPROOT_STATE =
    "tr1:4f355bdcb7cc0af728ef3cceb9615d90684bb5b2ca5f859ab0f0b704075871aa:466d7fcae563e5cb09a0d1870bb5803"
    "44804617879a14949cf22285f1bae3f27:2000:1000:03bb0bbf63a8b614f7f1dc4b43aa96da3908bcc266f30f27d5442975"
    "e7d7e43d37:9fd8ecb14038d3a59d3f19c25a71426798f0524910ad02afe964f5126f77d878:3000:02cc1783346c3621b37"
    "2a8a161c4ee6b92520ca74bbb0dca58ff2e7508293cc451:4a16059056d31c00b1f204cd3bd11978761608d6ff14b69693d8"
    "162231ec3582:9000:0303213405d5af8703be64d19077e1790af8a15084d276f646e162c3c8565adf78:b8c97c20c27d8a8"
    "83bc7bc0c02c21b6ea083590f39cdfb6aced16371eaa38761:27000:0229f143a7c73e49138b9d4002fe88518d21d33050d0"
    "079e63ac2aa50503c32c10:4d1f72c017e5db0a8fe81de1cb62e9bea84d9a9d6cdb6bae6ba689f1340a878a";
static const char* const EARLIER_TAPROOT_SCRIPT =
    "51200c6b7a6d32f1be93a2542e6864bca5ef8e983bd398a40bba3a2d78176e818e80";
static const char* const EARLIER_BCH_STATE =
    "bs1:034f355bdcb7cc0af728ef3cceb9615d90684bb5b2ca5f859ab0f0b704075871aa:02466d7fcae563e5cb09a0d1870bb"
    "580344804617879a14949cf22285f1bae3f27:2000:1000:0368d03194ebcd3b492439eea156eee7708a0e389df72dc96189"
    "0111cff2037eb3:8c477ece34fab1a0559894f478b4aa9b8fdb3cac4f87773598986567433df024:3000:03dd10150f791ee"
    "6c65783c8aa3142572b7f58f9e08712a978b25ba2e2c3765e95:946171a040b83d6309b136ae63587d0434f77061d1ffc347"
    "51e1a31044d602f9:9000:03bfc84e0ed35418c126c1e42e41ef1594367cada19e4608e6e1325de4abd61a5e:c0ae629b575"
    "cce858119df7968ded3204135567300b6d9f99fa1f89a22adb0ae:27000:0206687bb0c0a22d1494a007bf49ce14132cb293"
    "a5eefeb901c77eda05d018710d:091577aa63ca46582fe3fba90226c490fdc24a55ca6ac9e0f5a30bf390c43630";
static const char* const EARLIER_BCH_SCRIPT =
    "a914c2c56543da875edcb6c40fef9ed81af3c255ef1687";

template <typename Client, typename Rpc>
static void testAnEarlierBuildsRecordOpensItsLock(SwapPair pair, const std::string& chainState,
                                                  const std::string& script) {
  const std::string name = pair == SwapPair::BTC ? "tr1" : "bs1";
  FakeNode node;
  node.growTo(103, 'a');
  httplib::Server server;
  server.Post("/", [&node](const httplib::Request& request, httplib::Response& response) {
    const Common::JsonValue call = Common::JsonValue::fromString(request.body);
    Common::JsonValue result;
    std::string error;
    const bool ok = node.rpc()(call("method").getString(), call("params").toString(), result, error);
    response.set_content(ok ? "{\"result\":" + result.toString() + "}" : "{\"error\":{\"message\":\"" + error + "\"}}",
                         "application/json");
  });
  const uint16_t port = static_cast<uint16_t>(server.bind_to_any_port("127.0.0.1"));
  std::thread serving([&server] { server.listen_after_bind(); });

  std::vector<uint8_t> point;
  compressedPublicKey(filledKey(0x44), point);
  SwapParams params{};
  params.swapId = "earlier";
  params.pair = pair;
  params.lockType = SwapLockType::PTLC;
  params.secpPubHex = encodeHex(point);
  params.chainState = chainState;
  params.ctrLockTxId = std::string(64, 'a');
  params.ctrLockVout = 1;
  params.ctrDeadline = 2000;
  params.ctrAmount = LOCK_VALUE;
  node.unspent[params.ctrLockTxId + ":1"] =
      "{\"value\":0.01234567,\"confirmations\":10,\"scriptPubKey\":{\"hex\":\"" + script + "\"}}";

  Client bob(std::make_unique<Rpc>("127.0.0.1", port, "u", "p"),
             "KxN4XYdzu6f9j3EMryaMwZvUVLk3y29M4QZ2xwPoFP2zwka1aWxU", UtxoNetwork::MAINNET);
  Client alice(std::make_unique<Rpc>("127.0.0.1", port, "u", "p"),
               "KwntMbt59tTsj8xqpqYqRRWufyjGunvhSyeMo3NTYpFYzZbXJ5Hp", UtxoNetwork::MAINNET);

  params.role = SwapRole::BOB;
  std::memset(&params.adaptorSecret, 0x44, sizeof(params.adaptorSecret));
  const ChainClientResult verified = bob.verifyLock(params);
  check(verified.success, name + ": the recorded output is the lock on the chain: " + verified.error);
  const ChainClientResult claimed = bob.claim(params);
  check(claimed.success && node.sent.size() == 1, name + ": it is claimed: " + claimed.error);
  params.ctrClaimTxId = claimed.txId;
  if (pair == SwapPair::BTC) {
    const ChainClientResult raised = bob.bumpClaim(params);
    check(raised.success && node.sent.size() == 2 && node.sent[1] != node.sent[0],
          name + ": the claim's fee is raised: " + raised.error);
  }

  params.role = SwapRole::ALICE;
  std::memset(&params.adaptorSecret, 0, sizeof(params.adaptorSecret));
  std::vector<uint8_t> claimTx;
  if (!node.sent.empty() && decodeHex(node.sent[0], claimTx)) {
    PointLockState state;
    BchPointLockState bchState;
    const std::string secret =
        pair == SwapPair::BTC
            ? (recordedPointLock(params, state) ? secretFromPointClaim(params, state, claimTx) : std::string())
            : (recordedBchPointLock(params, bchState) ? secretFromBchPointClaim(params, bchState, claimTx)
                                                      : std::string());
    std::string expected;
    for (int i = 0; i < 32; ++i) expected += "44";
    check(secret == expected, name + ": Alice reads t from the claim");
  }
  node.growTo(2001, 'a');
  node.sent.clear();
  const ChainClientResult refunded = alice.refund(params);
  check(refunded.success && node.sent.size() == 1, name + ": it is refunded after the timeout: " + refunded.error);
  // A refund of another output would open neither the script-path nor the script hash.
  if (node.sent.size() == 1) {
    PointLockState state;
    BchPointLockState bchState;
    std::vector<uint8_t> expected;
    if (pair == SwapPair::BTC) {
      check(recordedPointLock(params, state) && !state.terms.boundToAdaptorPoint &&
                pointLockScriptPubKey(state.terms, expected) && encodeHex(expected) == script &&
                encodePointLockState(state) == chainState,
            name + ": the record builds its own output and is written back as it was");
      check(node.sent[0].find("50929b74c1a04954b78b4b6035e97a5e078a5a0f28ec96d547bfee9ace803ac0") != std::string::npos,
            name + ": the control block holds the unbound internal key");
    } else {
      check(recordedBchPointLock(params, bchState) && !bchState.terms.boundToAdaptorPoint &&
                encodeHex(bchPointLockScriptPubKey(bchState.terms)) == script &&
                encodeBchPointLockState(bchState) == chainState,
            name + ": the record builds its own script and is written back as it was");
      check(node.sent[0].find(encodeHex(bchPointLockScript(bchState.terms))) != std::string::npos,
            name + ": the refund shows the old redeem script");
    }
  }

  server.stop();
  serving.join();
}

int main() {
  testScriptLayout();
  testSpendTransactions();
  testSpendRefusals();
  testPreimageExtraction();
  testPreimageExtractionIgnoresTheSelectorEncoding();
  testAmountsAndKeys();
  testPointLockIsTakenUpFromTheWalletsPayment();
  testSpendTracker();
  testLockVerification();
  testWalletOutputIndex();
  testWalletTransactionPays();
  testNodeHealth();
  testAnEarlierBuildsRecordOpensItsLock<BtcChainClient, BtcRpcClient>(SwapPair::BTC, EARLIER_TAPROOT_STATE,
                                                                      EARLIER_TAPROOT_SCRIPT);
  testAnEarlierBuildsRecordOpensItsLock<BchChainClient, BchRpcClient>(SwapPair::BCH, EARLIER_BCH_STATE,
                                                                      EARLIER_BCH_SCRIPT);
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
