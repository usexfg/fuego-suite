// Copyright (c) 2026 Fuego Developers
//
// Consensus-adjacent unit tests for the F0–F3 fixes:
//  - BankingIndex: EF bucket vs overall burn tally, per-height entries,
//    popBlock reversal, serialization roundtrip.
//  - 50/50 EF/PWR split consistency (dust ≤ 1 atomic).
//  - ammMintLpShares: no single-sided mints; balanced min-ratio.
//  - ammGetSpotPrice: canonical HEAT/XFG × COIN scale.
//  - AuntPolFund tx-extra tag: writer/reader roundtrip.

#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/BankingIndex.h"
#include "CryptoNoteCore/AmmPool.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/OrderbookAuction.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteCore/CommitmentIndex.h"
#include "CryptoNoteCore/NoteDenominations.h"
#include "CryptoNoteCore/WalletOutputs.h"
#include "CryptoNoteCore/Currency.h"
#include "AuntPol/VaultUtxoSet.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "Common/Int128.h"
#include "crypto/keccak.h"
#include "crypto/crypto.h"
#include "Logging/LoggerGroup.h"
#include "CryptoNoteCore/Blockchain.h"
#include "Rpc/CoreRpcServerCommandsDefinitions.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/ITimeProvider.h"
#include "CryptoNoteCore/TransactionPool.h"
#include "Serialization/ISerializer.h"
#include "Serialization/BinarySerializationTools.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Common/MemoryInputStream.h"
#include "Common/VectorOutputStream.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>
#include <filesystem>
#include <functional>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

using namespace CryptoNote;

static long currentProcessId() {
#ifdef _WIN32
  return _getpid();
#else
  return static_cast<long>(::getpid());
#endif
}

static int tests_run = 0;
static int tests_passed = 0;

#define TEST(name) do { \
  tests_run++; \
  if (!(name)) { \
    fprintf(stderr, "FAIL: %s (%s:%d)\n", #name, __FILE__, __LINE__); \
  } else { \
    tests_passed++; \
  } \
} while(0)

namespace {

// Minimal in-memory serializer for roundtrip tests.
class MemorySerializer : public ISerializer {
public:
  std::string buffer;
  bool output;

  explicit MemorySerializer(bool out) : output(out), pos(0) {}

  SerializerType type() const override { return output ? SerializerType::OUTPUT : SerializerType::INPUT; }

  bool beginObject(Common::StringView) override { return true; }
  void endObject() override {}

  bool beginArray(size_t& size, Common::StringView) override {
    if (output) {
      uint64_t v = size;
      writeBytes(&v, sizeof(v));
    } else {
      uint64_t v = 0;
      if (!readBytes(&v, sizeof(v))) return false;
      size = (size_t)v;
    }
    return true;
  }
  void endArray() override {}

  bool operator()(uint8_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(int16_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(uint16_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(int32_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(uint32_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(int64_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(uint64_t& v, Common::StringView) override { return scalar(v); }
  bool operator()(double& v, Common::StringView) override { return scalar(v); }
  bool operator()(bool& v, Common::StringView) override {
    uint8_t b = v ? 1 : 0;
    if (!scalar(b)) return false;
    v = (b != 0);
    return true;
  }
  bool operator()(std::string& v, Common::StringView) override {
    if (output) {
      uint64_t len = v.size();
      scalar(len);
      buffer.append(v.data(), v.size());
    } else {
      uint64_t len = 0;
      scalar(len);
      if (pos + len > buffer.size()) return false;
      v.assign(buffer.data() + pos, (size_t)len);
      pos += (size_t)len;
    }
    return true;
  }

  bool binary(void* v, size_t sz, Common::StringView) override {
    if (output) { buffer.append((const char*)v, sz); return true; }
    return readBytes(v, sz);
  }
  bool binary(std::string& v, Common::StringView) override {
    if (output) { buffer += v; return true; }
    if (pos + v.size() > buffer.size()) return false;
    memcpy(&v[0], buffer.data() + pos, v.size());
    pos += v.size();
    return true;
  }

private:
  size_t pos;

  bool readBytes(void* v, size_t sz) {
    if (pos + sz > buffer.size()) return false;
    memcpy(v, buffer.data() + pos, sz);
    pos += sz;
    return true;
  }
  void writeBytes(const void* v, size_t sz) {
    buffer.append((const char*)v, sz);
  }

  template <typename T>
  bool scalar(T& v) {
    if (output) {
      writeBytes(&v, sizeof(T));
    } else {
      if (!readBytes(&v, sizeof(T))) return false;
    }
    return true;
  }
};

void testBankingIndexTallyAndReversal() {
  // Burn entries are keyed by the height they occur at and reversed by
  // popBlock — interleave adds with pushes exactly like block processing.
  BankingIndex idx;
  idx.pushBlock(0, 0);  // block at height 0
  idx.addForeverDeposit(50, 0);   // EF share
  idx.addTotalBurn(100, 0);       // full burn
  idx.pushBlock(0, 0);  // block at height 1
  idx.addForeverDeposit(50, 1);
  idx.addTotalBurn(100, 1);
  idx.pushBlock(0, 0);  // block at height 2
  idx.addForeverDeposit(60, 2);
  idx.addTotalBurn(120, 2);

  TEST(idx.getBurnedXfgAmount() == 160);
  TEST(idx.getTotalBurnedXfg() == 320);
  TEST(idx.getBurnedXfgAtHeight(0) == 50);
  TEST(idx.getBurnedXfgAtHeight(1) == 100);
  TEST(idx.getBurnedXfgAtHeight(2) == 160);
  TEST(idx.getTotalBurnedXfgAtHeight(2) == 320);

  idx.popBlock();
  TEST(idx.getBurnedXfgAmount() == 100);
  TEST(idx.getTotalBurnedXfg() == 200);
  idx.popBlock();
  TEST(idx.getBurnedXfgAmount() == 50);
  TEST(idx.getTotalBurnedXfg() == 100);
  idx.popBlock();
  TEST(idx.getBurnedXfgAmount() == 0);
  TEST(idx.getTotalBurnedXfg() == 0);
}

void testBankingIndexSerializationRoundtrip() {
  BankingIndex idx;
  idx.pushBlock(0, 0);
  idx.addForeverDeposit(50, 0);
  idx.addTotalBurn(100, 0);
  idx.pushBlock(0, 0);
  idx.addForeverDeposit(75, 1);
  idx.addTotalBurn(150, 1);

  MemorySerializer out(true);
  idx.serialize(out);

  BankingIndex restored;
  MemorySerializer in(false);
  in.buffer = out.buffer;
  restored.serialize(in);

  TEST(restored.getBurnedXfgAmount() == idx.getBurnedXfgAmount());
  TEST(restored.getTotalBurnedXfg() == idx.getTotalBurnedXfg());
  TEST(restored.getBurnedXfgAtHeight(0) == idx.getBurnedXfgAtHeight(0));
  TEST(restored.getBurnedXfgAtHeight(1) == idx.getBurnedXfgAtHeight(1));
  TEST(restored.getTotalBurnedXfgAtHeight(1) == idx.getTotalBurnedXfgAtHeight(1));
}

void testFiftyFiftySplitDust() {
  // ef + pwr must equal total or total-1 (single odd atomic) — never more.
  for (uint64_t amount : {1ULL, 2ULL, 99ULL, 100ULL, 101ULL, 999999999ULL, 1000000001ULL}) {
    uint64_t ef = (amount * parameters::MINT_BURN_EF_PCT) / 100;
    uint64_t pwr = (amount * parameters::MINT_BURN_PWR_PCT) / 100;
    TEST(ef + pwr == amount || ef + pwr + 1 == amount);
  }
}

void testNoSingleSidedLpMints() {
  TEST(ammMintLpShares(0, 100, 1000, 1000, 2000) == 0);
  TEST(ammMintLpShares(100, 0, 1000, 1000, 2000) == 0);
  TEST(ammMintLpShares(0, 100, 0, 0, 0) == 0);
  TEST(ammMintLpShares(100, 0, 0, 0, 0) == 0);
  // Balanced first deposit works.
  TEST(ammMintLpShares(10000, 5000, 0, 0, 0) > 0);
  // Balanced proportional: min ratio.
  uint64_t shares = ammMintLpShares(100, 500, 1000, 1000, 5000);
  uint64_t expectA = static_cast<uint64_t>(((uint128_t)100 * 1000) / 1000);
  uint64_t expectB = static_cast<uint64_t>(((uint128_t)500 * 1000) / 5000);
  TEST(shares == (expectA < expectB ? expectA : expectB));
  // Zero reserve with live shares mints nothing (no div-by-zero).
  TEST(ammMintLpShares(10, 10, 1000, 0, 5000) == 0);
}

void testCanonicalSpotPriceScale() {
  // Seed pool 8000 XFG : 1000 HEAT → 8 XFG per HEAT → HEAT/XFG = 0.125
  // Canonical price = HEAT atomics per XFG atomic × COIN = 0.125 × 1e7.
  uint64_t price = ammGetSpotPrice(8000 * parameters::COIN, 1000 * parameters::COIN);
  TEST(price == parameters::COIN / 8);
  // Zero XFG reserve → no price (fail closed).
  TEST(ammGetSpotPrice(0, 1000 * parameters::COIN) == 0);
}

void testAuntPolFundTagRoundtrip() {
  // Write a AuntPolFund extra via the writer and parse it back.
  std::vector<uint8_t> extra;
  TEST(addAuntPolFundToExtra(extra, 1, 123456789ULL));
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields));
  TEST(fields.size() == 1);
  TEST(fields[0].type() == typeid(TransactionExtraAuntPolFund));
  const auto& fund = boost::get<TransactionExtraAuntPolFund>(fields[0]);
  TEST(fund.asset == 1);
  TEST(fund.amount == 123456789ULL);

  // XFG variant.
  std::vector<uint8_t> extra2;
  TEST(addAuntPolFundToExtra(extra2, 0, 42));
  std::vector<TransactionExtraField> fields2;
  TEST(parseTransactionExtra(extra2, fields2));
  TEST(fields2.size() == 1);
  const auto& fund2 = boost::get<TransactionExtraAuntPolFund>(fields2[0]);
  TEST(fund2.asset == 0);
  TEST(fund2.amount == 42);
}

void testLimitWithdrawOwnershipProofRoundtrip() {
  Crypto::PublicKey spendPublicKey{};
  Crypto::SecretKey spendSecretKey{};
  Crypto::PublicKey viewPublicKey{};
  Crypto::SecretKey viewSecretKey{};
  Crypto::generate_keys(spendPublicKey, spendSecretKey);
  Crypto::generate_keys(viewPublicKey, viewSecretKey);
  (void)viewSecretKey;

  Crypto::Hash orderId{};
  Crypto::generate_random_bytes(sizeof(orderId.data), orderId.data);
  uint8_t addressData[sizeof(spendPublicKey.data) + sizeof(viewPublicKey.data)];
  memcpy(addressData, spendPublicKey.data, sizeof(spendPublicKey.data));
  memcpy(addressData + sizeof(spendPublicKey.data), viewPublicKey.data, sizeof(viewPublicKey.data));
  Crypto::Hash addressHash{};
  Crypto::cn_fast_hash(addressData, sizeof(addressData), addressHash);

  std::vector<TransactionOutput> outputs;
  TransactionOutput output;
  output.amount = 123;
  KeyOutput keyOutput;
  keyOutput.key = spendPublicKey;
  output.target = keyOutput;
  outputs.push_back(output);
  Crypto::Hash outputsHash = getLimitWithdrawOutputHash(outputs);
  Crypto::Hash authHash = getLimitWithdrawAuthHash(orderId, addressHash, outputsHash);
  Crypto::Signature proof{};
  Crypto::generate_signature(authHash, spendPublicKey, spendSecretKey, proof);

  std::vector<uint8_t> extra;
  TEST(addLimitWithdrawToExtra(extra, orderId, spendPublicKey, viewPublicKey, outputsHash, proof));
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields));
  TEST(fields.size() == 1);
  TEST(fields[0].type() == typeid(TransactionExtraLimitWithdraw));
  const auto& withdraw = boost::get<TransactionExtraLimitWithdraw>(fields[0]);
  TEST(memcmp(withdraw.orderId.data, orderId.data, sizeof(orderId.data)) == 0);
  TEST(memcmp(withdraw.spendPublicKey.data, spendPublicKey.data, sizeof(spendPublicKey.data)) == 0);
  TEST(memcmp(withdraw.viewPublicKey.data, viewPublicKey.data, sizeof(viewPublicKey.data)) == 0);
  TEST(memcmp(withdraw.outputsHash.data, outputsHash.data, sizeof(outputsHash.data)) == 0);
  TEST(Crypto::check_signature(authHash, withdraw.spendPublicKey, withdraw.proof));

  Crypto::Hash wrongOrder = orderId;
  wrongOrder.data[0] ^= 1;
  TEST(!Crypto::check_signature(getLimitWithdrawAuthHash(wrongOrder, addressHash, outputsHash),
                                withdraw.spendPublicKey, withdraw.proof));
  outputs[0].amount++;
  TEST(!Crypto::check_signature(getLimitWithdrawAuthHash(
                                  orderId, addressHash, getLimitWithdrawOutputHash(outputs)),
                                withdraw.spendPublicKey, withdraw.proof));

  std::vector<uint8_t> legacyExtra;
  legacyExtra.push_back(TX_EXTRA_LIMIT_WITHDRAW);
  legacyExtra.insert(legacyExtra.end(), orderId.data, orderId.data + sizeof(orderId.data));
  std::vector<TransactionExtraField> legacyFields;
  TEST(!parseTransactionExtra(legacyExtra, legacyFields));
}

void testCdBonusClaimTagRoundtrip() {
  TransactionExtraCdBonusClaim claim;
  claim.inputIndex = 3;
  claim.claimedBonus = 0x0102030405060708ull;
  std::vector<uint8_t> extra;
  TEST(addCdBonusClaimToExtra(extra, claim));
  TEST(extra.size() == 10);  // tag + inputIndex + 8-byte LE amount

  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields));
  TEST(fields.size() == 1);
  TEST(fields[0].type() == typeid(TransactionExtraCdBonusClaim));
  const auto& parsed = boost::get<TransactionExtraCdBonusClaim>(fields[0]);
  TEST(parsed.inputIndex == 3);
  TEST(parsed.claimedBonus == 0x0102030405060708ull);

  TransactionExtraCdBonusClaim out;
  TEST(getCdBonusClaimFromExtra(extra, out));
  TEST(out.inputIndex == 3);
  TEST(out.claimedBonus == 0x0102030405060708ull);

  // Truncated payload must fail cleanly (no over-read).
  std::vector<uint8_t> truncated(extra.begin(), extra.begin() + 6);
  TEST(!getCdBonusClaimFromExtra(truncated, out));
}


void testVaultSpendNoSurplusBurn() {
  VaultUtxoSet vault;
  Crypto::Hash txHash{};
  Crypto::PublicKey key{};
  vault.addUtxo(100, 6, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  vault.addUtxo(101, 9, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 15);

  // Overshooting spend: 6 + 9 selected for 10 needed — surplus 5 must be
  // reported as change, not destroyed (W-3).
  auto r = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 10);
  TEST(r.amountSpent == 15);
  TEST(r.changeAmount == 5);
  TEST(r.changeSourceIndex == 101);
  TEST(r.spentIndices.size() == 2);
  // Caller mints the change back (mirrors Blockchain::mintVaultChangeUtxo).
  vault.addUtxo(102, r.changeAmount, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 5);

  // Exact spend → no change.
  auto r2 = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 5);
  TEST(r2.amountSpent == 5);
  TEST(r2.changeAmount == 0);

  // Pop symmetry: unspend both spends, drop the change UTXO → originals
  // restored (6 + 9), change gone with its spender.
  vault.unSpendUtxos(r2.spentIndices);
  vault.removeAboveIndex(102);
  vault.unSpendUtxos(r.spentIndices);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 15);
}





// ---------------------------------------------------------------------------
// Vault partition isolation: UTXOs in different partitions cannot be spent
// from the wrong partition.
// ---------------------------------------------------------------------------
void testVaultPartitionIsolation() {
  VaultUtxoSet vault;
  Crypto::Hash txHash{};
  Crypto::PublicKey key{};

  // Seed three partitions with 100 HEAT each.
  vault.addUtxo(0, 100, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  vault.addUtxo(1, 100, AssetType::HEAT, VaultPartition::BONUS_VAULT, txHash);
  vault.addUtxo(2, 100, AssetType::HEAT, VaultPartition::GENERAL_RESERVE, txHash);

  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 100);
  TEST(vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT) == 100);
  TEST(vault.partitionBalance(VaultPartition::GENERAL_RESERVE, AssetType::HEAT) == 100);

  // Spending from CD_APY_POOL must not touch BONUS_VAULT or GENERAL_RESERVE.
  auto r1 = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 50);
  TEST(r1.amountSpent == 100);  // overshoot: only one UTXO (100) available
  TEST(r1.changeAmount == 50);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 0);
  TEST(vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT) == 100);
  TEST(vault.partitionBalance(VaultPartition::GENERAL_RESERVE, AssetType::HEAT) == 100);

  // Spending from BONUS_VAULT.
  auto r2 = vault.spendUtxos(VaultPartition::BONUS_VAULT, AssetType::HEAT, 100);
  TEST(r2.amountSpent == 100);
  TEST(r2.changeAmount == 0);
  TEST(vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT) == 0);
  TEST(vault.partitionBalance(VaultPartition::GENERAL_RESERVE, AssetType::HEAT) == 100);

  // Spending more than available from GENERAL_RESERVE → empty.
  auto r3 = vault.spendUtxos(VaultPartition::GENERAL_RESERVE, AssetType::HEAT, 200);
  TEST(r3.amountSpent == 100);
  TEST(r3.changeAmount == 0);
  TEST(vault.partitionBalance(VaultPartition::GENERAL_RESERVE, AssetType::HEAT) == 0);
  TEST(vault.totalUtxos() == 3);  // unspent entries still present
}

// ---------------------------------------------------------------------------
// Surplus-mint roundtrip across partitions: spend overshoots, mint change
// back to same partition, verify final balances.
// ---------------------------------------------------------------------------
void testVaultSurplusMintRoundtrip() {
  VaultUtxoSet vault;
  Crypto::Hash txHash{};
  Crypto::PublicKey key{};

  vault.addUtxo(0, 30, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  vault.addUtxo(1, 70, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 100);

  // Spend 25: selects UTXO 0 (30), surplus = 5.
  auto r = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 25);
  TEST(r.amountSpent == 30);
  TEST(r.changeAmount == 5);
  TEST(r.changeSourceIndex == 0);

  // Mint change back (index 2 = 5 HEAT).
  vault.addUtxo(2, r.changeAmount, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 75);

  // Spend 50: selectUtxos sorts ascending [5(idx2), 70(idx1)].
  // Selects both: 5 + 70 = 75, surplus = 25.
  auto r2 = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 50);
  TEST(r2.amountSpent == 75);
  TEST(r2.changeAmount == 25);
  TEST(r2.changeSourceIndex == 1);
  vault.addUtxo(3, r2.changeAmount, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 25);
}

// ---------------------------------------------------------------------------
// Pop symmetry: model the real blockchain pop pattern — remove block outputs
// first, then unspend inputs the block consumed. Verify the vault returns to
// its pre-block state.
// ---------------------------------------------------------------------------
void testVaultPopSymmetry() {
  VaultUtxoSet vault;
  Crypto::Hash txHash{};
  Crypto::PublicKey key{};

  // Pre-existing UTXO from a prior block (index 0).
  vault.addUtxo(0, 50, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 50);

  // Block connects: adds its output at index 1, and during the block's
  // transaction processing the pre-existing UTXO 0 is consumed (spent).
  vault.addUtxo(1, 50, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 100);

  // The block's claim tx spends UTXO 0 (pre-existing input consumed).
  std::vector<uint64_t> spentIndices = {0};
  vault.markSpent(0);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 50);
  TEST(vault.totalUtxos() == 2);

  // --- Pop the block ---
  // Step 1: remove block outputs (indices >= 1, i.e. index 1).
  vault.removeAboveIndex(1);
  TEST(vault.totalUtxos() == 1);
  // UTXO 0 is still spent, so balance is 0.
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 0);

  // Step 2: unspend the inputs the block consumed.
  vault.unSpendUtxos(spentIndices);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 50);
  TEST(vault.totalUtxos() == 1);
}


} // anonymous namespace

// CD interest accrues per epoch and COMPOUNDS into the principal each epoch.
// An auto-rolled CD stops compounding at its original maturity (rolloverEpoch)
// while continuing to accrue on the frozen base. Nothing else pinned this, and
// it is money math, so the exact figures are asserted rather than the shape.
void testCdInterestCompounding() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();
  CommitmentIndex ci(currency);

  const uint64_t RATE = 100000;  // 10% of FEE_POOL_RATE_PRECISION (1e6)
  const uint64_t ED = parameters::EPOCH_DURATION_BLOCKS;
  for (uint64_t e = 0; e <= 5; ++e) ci.recordEpochFeeRate(e, RATE, 100, 1000);

  // 1000 over epochs 0..5 at 10%: 100,110,121,133,146,161 = 771.
  // Simple interest would be 600 — compounding is deliberate.
  uint64_t interest = currency.calculateCdInterest(1000, 0, (uint32_t)(5 * ED),
                                                   ci, 0, false);
  TEST(interest == 771);

  // Auto-rolled with a 2-epoch original term. Since AUDIT 2.4 accrual also
  // stops at maturity, so this covers epochs 0..2 only: 100 + 110 + 121 = 331.
  // (Before the maturity clamp this ran to epoch 5 and returned >600.)
  uint64_t rolled = currency.calculateCdInterest(1000, 0, (uint32_t)(5 * ED),
                                                 ci, (uint32_t)(2 * ED), true);
  TEST(rolled == 331);
  TEST(rolled < interest);

  // No elapsed time accrues nothing.
  TEST(currency.calculateCdInterest(1000, 100, 100, ci, 0, false) == 0);
  TEST(currency.calculateCdInterest(1000, 200, 100, ci, 0, false) == 0);

  // Interest scales linearly in principal at equal terms.
  uint64_t small = currency.calculateCdInterest(1000, 0, (uint32_t)(2 * ED), ci, 0, false);
  uint64_t big   = currency.calculateCdInterest(10000, 0, (uint32_t)(2 * ED), ci, 0, false);
  TEST(big >= small * 10 - 10 && big <= small * 10 + 10);
}

// AUDIT 2.1: legacy XFG term deposits earn no on-chain interest — all yield is
// via HEAT CDs. calculateInterest() returning 0 must NOT strand a matured
// legacy deposit: getTransactionInputAmount values the input at principal, so a
// principal-minus-fee withdrawal still passes money conservation. The old body
// computed a rate, a 128-bit product and an early-deposit multiplier, then
// returned a variable that was initialised to 0 and never assigned — so it
// always returned 0 too. This pins that equivalence.
void testLegacyDepositWithdrawsForPrincipal() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();

  const uint64_t principal = 800000;  // 0.08 XFG in atomic units

  // Interest is zero at every term and height, including the early-deposit
  // window that used to carry a multiplier.
  TEST(currency.calculateInterest(principal, 0, 0) == 0);
  TEST(currency.calculateInterest(principal, parameters::DEPOSIT_MIN_TERM, 1) == 0);
  TEST(currency.calculateInterest(principal, parameters::DEPOSIT_MAX_TERM, 1000000) == 0);
  TEST(currency.calculateInterest(std::numeric_limits<uint64_t>::max(),
                                  parameters::DEPOSIT_MAX_TERM, 1) == 0);

  // A term deposit is valued at exactly its principal, so it remains spendable.
  MultisignatureInput term{};
  term.amount = principal;
  term.signatureCount = 1;
  term.outputIndex = 0;
  term.term = parameters::DEPOSIT_MAX_TERM;
  TransactionInput termIn = term;
  TEST(currency.getTransactionInputAmount(termIn, 1000000) == principal);

  // Term 0 (a plain multisig output, never a deposit) is unchanged.
  MultisignatureInput plain = term;
  plain.term = 0;
  TransactionInput plainIn = plain;
  TEST(currency.getTransactionInputAmount(plainIn, 1000000) == principal);

  // Valuation does not drift with height — a deposit held longer is still
  // worth its principal, which is what keeps withdrawal conservation stable.
  TEST(currency.getTransactionInputAmount(termIn, 1) ==
       currency.getTransactionInputAmount(termIn, 5000000));
}


// AUDIT 2.4: base CD interest must stop accruing at maturity. Before the fix,
// `term` had no effect on the payout — it appears only in rolloverEpoch, which
// collapses to endEpoch while auto-roll is disabled — so a 1-block commitment
// earned the same per-epoch yield as a DEPOSIT_MAX_TERM CD, defeating
// DEPOSIT_MIN_TERM. calculateCdBonus already clamped; these now agree.
void testCdInterestStopsAtMaturity() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();
  CommitmentIndex ci(currency);

  const uint64_t RATE = 100000;  // 10% per epoch
  const uint64_t ED = parameters::EPOCH_DURATION_BLOCKS;
  for (uint64_t e = 0; e <= 5; ++e) ci.recordEpochFeeRate(e, RATE, 100, 1000);

  // Held six epochs. A CD whose term expires after two must not be paid for six.
  uint64_t shortTerm = currency.calculateCdInterest(1000, 0, (uint32_t)(5 * ED),
                                                    ci, (uint32_t)(2 * ED), false);
  uint64_t noTerm    = currency.calculateCdInterest(1000, 0, (uint32_t)(5 * ED),
                                                    ci, 0, false);
  TEST(shortTerm < noTerm);

  // Accrual is frozen after maturity: holding longer pays no more.
  uint64_t atMaturity = currency.calculateCdInterest(1000, 0, (uint32_t)(2 * ED),
                                                     ci, (uint32_t)(2 * ED), false);
  TEST(shortTerm == atMaturity);

  // A one-block "CD" earns essentially nothing rather than a full epoch's yield.
  uint64_t oneBlock = currency.calculateCdInterest(1000, 0, (uint32_t)(5 * ED),
                                                   ci, 1, false);
  TEST(oneBlock < noTerm);
  TEST(oneBlock <= 100);   // at most the first epoch's simple yield

  // Longer term pays more than shorter, all else equal — term now matters.
  uint64_t longTerm = currency.calculateCdInterest(1000, 0, (uint32_t)(5 * ED),
                                                   ci, (uint32_t)(4 * ED), false);
  TEST(longTerm > shortTerm);

  // Bonus and base now clamp identically.
  uint64_t bonusShort = currency.calculateCdBonus(1000, 0, (uint32_t)(5 * ED), ci, (uint32_t)(2 * ED));
  uint64_t bonusLong  = currency.calculateCdBonus(1000, 0, (uint32_t)(5 * ED), ci, (uint32_t)(4 * ED));
  TEST(bonusShort <= bonusLong);
}


// The Bonus Vault is a YIELD FLOOR, not a pro-rata tier pool. In any epoch whose
// fee-derived rate fell below CD_YIELD_FLOOR_RATE, the vault tops each CD up to
// the floor. There is no shared denominator, so a CD's top-up depends only on
// its own principal and the global epoch rate — nothing another depositor does
// can change it.
void testCdYieldFloor() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();
  CommitmentIndex ci(currency);

  const uint64_t FLOOR = parameters::CD_YIELD_FLOOR_RATE;
  const uint64_t PREC  = parameters::FEE_POOL_RATE_PRECISION;
  const uint64_t ED    = parameters::EPOCH_DURATION_BLOCKS;
  const uint32_t TERM  = parameters::DEPOSIT_MAX_TERM;

  // epoch 0 fat (at the floor), epochs 1-2 lean (half the floor), epoch 3 fat.
  ci.recordEpochFeeRate(0, FLOOR,     100, 1000);
  ci.recordEpochFeeRate(1, FLOOR / 2, 100, 1000);
  ci.recordEpochFeeRate(2, FLOOR / 2, 100, 1000);
  ci.recordEpochFeeRate(3, FLOOR * 4, 100, 1000);

  const uint64_t P = 1000000;  // principal

  // A fat epoch alone tops up nothing.
  TEST(currency.calculateCdBonus(P, 0, (uint32_t)(0 * ED + 1), ci, TERM) == 0);

  // One lean epoch pays exactly the shortfall on this CD's own principal.
  uint64_t oneLean = currency.calculateCdBonus(P, (uint32_t)ED, (uint32_t)(ED + 1), ci, TERM);

  // uint128_t (Common/Int128.h), not the __uint128_t GCC/Clang builtin: MSVC
  // has no such type and only this line used it. Mirrors the same computation
  // in Currency::calculateCdBonus, which this asserts against.
  uint64_t expect1 = static_cast<uint64_t>(((uint128_t)P * (FLOOR - FLOOR / 2)) / PREC);
  TEST(oneLean == expect1);

  // Two lean epochs pay twice as much; the fat epochs contribute nothing.
  uint64_t twoLean = currency.calculateCdBonus(P, 0, (uint32_t)(3 * ED), ci, TERM);
  TEST(twoLean == expect1 * 2);

  // Linear in principal — no denominator, so no interaction between depositors.
  TEST(currency.calculateCdBonus(P * 10, 0, (uint32_t)(3 * ED), ci, TERM) == twoLean * 10);

  // Flat in term: the floor is the same guarantee whatever the lock length.
  uint64_t shortTerm = currency.calculateCdBonus(P, 0, (uint32_t)(3 * ED), ci,
                                                 (uint32_t)(6 * ED));
  uint64_t longTerm  = currency.calculateCdBonus(P, 0, (uint32_t)(3 * ED), ci, TERM);
  TEST(shortTerm == longTerm);

  // Still clamped at maturity — a matured CD stops collecting the floor.
  uint64_t matured = currency.calculateCdBonus(P, 0, (uint32_t)(3 * ED), ci, (uint32_t)ED);
  TEST(matured < twoLean);

  // No elapsed time, and unrecorded epochs, pay nothing.
  TEST(currency.calculateCdBonus(P, 100, 100, ci, TERM) == 0);
  TEST(currency.calculateCdBonus(P, 200, 100, ci, TERM) == 0);
  CommitmentIndex empty(currency);
  TEST(currency.calculateCdBonus(P, 0, (uint32_t)(3 * ED), empty, TERM) == 0);
}



// The v11 rate denominator counts a CD from creation until the boundary that
// closes cdLastCreditedEpoch, then drops it. That is only correct if the
// payout credits exactly the same window — otherwise the denominator either
// dilutes epochs nobody is paid for or omits epochs somebody is paid for.
// Probe each epoch in turn with a lone nonzero rate.
void testCdEarningWindowMatchesPayout() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();
  const uint64_t ED = parameters::EPOCH_DURATION_BLOCKS;
  const uint32_t heights[] = {0, 1, (uint32_t)(ED - 1), (uint32_t)ED, (uint32_t)(ED + 17), (uint32_t)(3 * ED + 450)};
  const uint32_t terms[] = {parameters::DEPOSIT_MIN_TERM, (uint32_t)(18 * ED), parameters::DEPOSIT_MAX_TERM,
                            (uint32_t)(6 * ED + 1), (uint32_t)(6 * ED - 1)};
  bool allMatch = true;
  for (uint32_t c : heights) {
    for (uint32_t t : terms) {
      const uint64_t first = c / ED;
      const uint64_t last = currency.cdLastCreditedEpoch(c, t);
      if (last != (uint64_t(c) + t) / ED) allMatch = false;
      for (uint64_t probe = (first > 0 ? first - 1 : 0); probe <= last + 1; ++probe) {
        CommitmentIndex ci(currency);
        for (uint64_t e = 0; e <= last + 2; ++e) {
          ci.recordEpochFeeRate(e, e == probe ? 10000 : 0, 100, 1000);
        }
        const uint32_t farFuture = (uint32_t)((last + 3) * ED);
        const bool paid = currency.calculateCdInterest(1000000, c, farFuture, ci, t, false) > 0;
        const bool inWindow = probe >= first && probe <= last;
        if (paid != inWindow) allMatch = false;
      }
    }
  }
  TEST(allMatch);
}

// One asset per commitment term, used by both sides of the per-asset balance.
// Term 0 is plain HEAT: it used to be minted as HEAT but spent as XFG.
void testCommitmentAssetClassification() {
  const uint32_t terms[] = {0, parameters::DEPOSIT_MIN_TERM, parameters::DEPOSIT_MAX_TERM,
                            parameters::HEAT_TERM, parameters::DEPOSIT_TERM_LP,
                            parameters::DEPOSIT_TERM_POOL_XFG, parameters::DEPOSIT_TERM_POOL_HEAT,
                            parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG, parameters::DIGM_TERM};
  bool sidesAgree = true;
  for (uint32_t term : terms) {
    TransactionOutputNote out;
    out.term = term;
    if (Currency::classifyOutputAsset(out, term) != Currency::classifyCommitmentTermAsset(term))
      sidesAgree = false;
  }
  TEST(sidesAgree);
  TEST(Currency::classifyCommitmentTermAsset(0) == AssetType::HEAT);
  TEST(Currency::classifyCommitmentTermAsset(parameters::DEPOSIT_MIN_TERM) == AssetType::HEAT);
  TEST(Currency::classifyCommitmentTermAsset(parameters::HEAT_TERM) == AssetType::HEAT);
  TEST(Currency::classifyCommitmentTermAsset(parameters::DEPOSIT_TERM_LP) == AssetType::LP);
  TEST(Currency::classifyCommitmentTermAsset(parameters::DEPOSIT_TERM_POOL_XFG) == AssetType::XFG);
  TEST(Currency::classifyCommitmentTermAsset(parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG) == AssetType::XFG);
}

// A real Blockchain at genesis in a temp directory: Hearth pool seeded, no
// TWAP yet. Removes its directory on scope exit.
struct TestChain {
  Logging::LoggerGroup log;
  Currency currency;
  RealTimeProvider timeProvider;
  tx_memory_pool pool;
  Blockchain chain;
  std::filesystem::path dir;
  bool ok = false;
  bool keepDirectory = false;

  explicit TestChain(const std::string& tag, bool testnet = false)
      : TestChain(tag, [testnet](CurrencyBuilder& builder) { builder.testnet(testnet); }) {}

  TestChain(const std::string& tag, const std::function<void(CurrencyBuilder&)>& configure)
      : currency(configuredCurrency(log, configure)),
        pool(currency, chain, timeProvider, log),
        chain(currency, pool, log, false, false),
        dir(std::filesystem::temp_directory_path() /
            ("fuego_core_tests_" + tag + "_" + std::to_string(currentProcessId()))) {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    ok = chain.init(dir.string(), false);
  }
  static Currency configuredCurrency(Logging::ILogger& logger, const std::function<void(CurrencyBuilder&)>& configure) {
    CurrencyBuilder builder(logger);
    configure(builder);
    return builder.currency();
  }

  ~TestChain() {
    if (keepDirectory) {
      return;
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

// rebuildCache() replays the chain from scratch and must start from the same
// Hearth pool a fresh sync starts from. It used to reset the pool to empty and
// never re-seed it, so every node that rebuilt its cache — including every
// node crossing a cache-version bump — diverged from the rest of the network.
void testRebuildCacheKeepsHearthSeed() {
  TestChain t("rebuild");
  TEST(t.ok);
  const uint64_t seedXfg = parameters::HEARTH_POOL_SEED_XFG * parameters::COIN;
  const uint64_t seedHeat = parameters::HEARTH_POOL_SEED_HEAT * parameters::COIN;
  TEST(t.chain.getAmmPool().reserveXfg == seedXfg);
  TEST(t.chain.getAmmPool().reserveHeat == seedHeat);

  // The seed carries its provider's LP shares: √(xfg · heat).
  const uint64_t seedShares = ammInitialLpShares(seedXfg, seedHeat);
  TEST(seedShares > 0 && t.chain.getAmmPool().totalLpShares == seedShares);

  t.chain.rebuildCache();
  TEST(t.chain.getAmmPool().reserveXfg == seedXfg);
  TEST(t.chain.getAmmPool().reserveHeat == seedHeat);
  TEST(t.chain.getAmmPool().totalLpShares == seedShares);
}

// With seed shares, a first LP deposit earns its fair slice: 1% of both
// reserves earns 1% of the shares. Without them it earned every share — and
// with them the whole pool, seed included.
void testSeedLpSharesMakeFirstDepositFair() {
  TestChain t("seedshares");
  TEST(t.ok);
  const auto& pool = t.chain.getAmmPool();
  const uint64_t shares = ammMintLpShares(pool.reserveXfg / 100, pool.reserveHeat / 100,
                                          pool.totalLpShares, pool.reserveXfg, pool.reserveHeat);
  TEST(shares == pool.totalLpShares / 100);
  // Without the seed's shares the same deposit took everything.
  TEST(ammMintLpShares(pool.reserveXfg / 100, pool.reserveHeat / 100, 0, 0, 0) > 0);
}

// The /heat_metrics redemption price is the pool's XFG-per-HEAT ratio at COIN
// scale. At the genesis seed it must be exactly 80,000,000 / 10,000,000.
void testHeatMetricsSeedRedemptionPrice() {
  Logging::LoggerGroup log;
  Currency currency(CurrencyBuilder(log).currency());
  core heatCore(currency, nullptr, log, false, false);

  const uint64_t C = parameters::COIN;
  const auto& pool = heatCore.get_blockchain_storage().getAmmPool();
  TEST(pool.reserveXfg == 8000 * C);
  TEST(pool.reserveHeat == 1000 * C);

  const auto metrics = heatCore.getHeatMetrics();
  TEST(metrics.redemptionPriceNum == 80000000);
  TEST(metrics.redemptionPriceDenom == C);
}


TransactionOutput keyOut(uint64_t amount) {
  TransactionOutput out;
  out.amount = amount;
  KeyOutput target{};
  Crypto::SecretKey unused;
  Crypto::generate_keys(target.key, unused);
  out.target = target;
  return out;
}

TransactionOutput commitmentOut(uint64_t amount, uint32_t term) {
  TransactionOutputNote commitment{};
  commitment.term = term;
  TransactionOutput out;
  out.amount = amount;
  out.target = commitment;
  return out;
}

TransactionOutput legacyCommitmentOut(uint64_t amount, uint32_t term) {
  TransactionOutputCommitment commitment{};
  commitment.term = term;
  TransactionOutput out;
  out.amount = amount;
  out.target = commitment;
  return out;
}

// XFG key inputs only: validateSettlement neither resolves nor signs them.
Transaction settlementTx(const std::vector<uint64_t>& xfgInputs,
                         const std::vector<TransactionOutput>& outputs,
                         const std::vector<uint8_t>& extra) {
  Transaction tx{};
  for (uint64_t amount : xfgInputs) {
    KeyInput in{};
    in.amount = amount;
    tx.inputs.push_back(in);
  }
  tx.outputs = outputs;
  tx.extra = extra;
  return tx;
}

// The v11 balance rule: the fee is the XFG surplus only; HEAT and LP balance
// exactly, counting declared sources and sinks.
void testSettleAssetFlows() {
  const uint64_t C = parameters::COIN;
  uint64_t fee = 0;

  // A mint burns 100 XFG and creates 9 HEAT, paying a 1 XFG fee. The v10 rule
  // summed the assets: its "fee" was 100 + 1 − 9 = 92, all paid to the miner.
  AssetFlows mint;
  mint.in.xfg = 101 * C;
  mint.xfgSink = 100 * C;
  mint.heatSource = 9 * C;
  mint.out.heat = 9 * C;
  TEST(settleAssetFlows(mint, fee) && fee == 1 * C);

  // HEAT beyond the declared source is refused, and so is HEAT left over.
  AssetFlows more = mint;
  more.out.heat += 1;
  TEST(!settleAssetFlows(more, fee));
  AssetFlows less = mint;
  less.out.heat -= 1;
  TEST(!settleAssetFlows(less, fee));

  // LP shares balance exactly too.
  AssetFlows lp;
  lp.in.xfg = 1 * C;
  lp.lpSource = 5;
  lp.out.lp = 6;
  TEST(!settleAssetFlows(lp, fee));

  // Outputs above inputs: refused, never an underflowed fee.
  AssetFlows over;
  over.in.xfg = 1 * C;
  over.out.xfg = 2 * C;
  TEST(!settleAssetFlows(over, fee));

  // Sums that overflow are refused.
  AssetFlows wrap;
  wrap.in.xfg = UINT64_MAX;
  wrap.xfgSource = 1;
  TEST(!settleAssetFlows(wrap, fee));
}

// validateSettlement on a real chain: fees, conversions, retired tags.
void testValidateSettlementBasics() {
  TestChain t("settle");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto check = [&](const Transaction& tx) {
    Blockchain::SettlementScratch scratch;
    return t.chain.validateSettlement(tx, 1, scratch, flows, fee, err);
  };

  // From v11 the 0xFF fund carries HEAT only: an XFG donation is refused.
  std::vector<uint8_t> fund;
  addAuntPolFundToExtra(fund, 0, 50 * C);
  TEST(!check(settlementTx({100 * C}, {keyOut(49 * C)}, fund)) && err.find("HEAT only") != std::string::npos);

  // A plain transaction cannot turn XFG into HEAT.
  TEST(!check(settlementTx({100 * C}, {commitmentOut(90 * C, parameters::HEAT_TERM)}, {})));

  // A mint is priced by the 8-block TWAP; at genesis there is none.
  std::vector<uint8_t> mint;
  addHeatMintAuthToExtra(mint, 10 * C, 1 * C);
  TEST(!check(settlementTx({11 * C}, {commitmentOut(1 * C, parameters::HEAT_TERM)}, mint)));

  // The retired 0x08 burn tag is refused: its amount was never checked
  // against a burn, yet it raised the Eternal Flame and the block reward.
  std::vector<uint8_t> legacyBurn;
  TransactionExtraHeatCommitment claimed{};
  claimed.amount = 1000000 * C;
  addHeatCommitmentToExtra(legacyBurn, claimed);
  TEST(!check(settlementTx({10 * C}, {keyOut(9 * C)}, legacyBurn)));

  // One settlement tag per transaction.
  std::vector<uint8_t> twoTags;
  addAuntPolFundToExtra(twoTags, 0, 1 * C);
  addAuntPolFundToExtra(twoTags, 0, 1 * C);
  TEST(!check(settlementTx({10 * C}, {keyOut(7 * C)}, twoTags)));

  // Before v11 the pool's fee is inputs minus outputs; outputs above inputs
  // are refused even with a mint tag (it used to underflow the fee).
  uint64_t legacyFee = 0;
  TEST(t.chain.checkTransactionSettlement(settlementTx({10 * C}, {keyOut(9 * C)}, {}), legacyFee) &&
       legacyFee == 1 * C);
  TEST(!t.chain.checkTransactionSettlement(
      settlementTx({1 * C}, {commitmentOut(100 * C, parameters::HEAT_TERM)}, mint), legacyFee));
  // Before v11 the pool relays no HEAT, Hearth or 0x08 tag at all, even on a
  // balanced transaction: v10 has no mint price and never checked a 0x08 burn.
  TEST(!t.chain.checkTransactionSettlement(settlementTx({10 * C}, {keyOut(9 * C)}, legacyBurn), legacyFee));
  TEST(!t.chain.checkTransactionSettlement(settlementTx({10 * C}, {keyOut(9 * C)}, mint), legacyFee));
  TEST(!t.chain.checkTransactionSettlement(settlementTx({10 * C}, {keyOut(8 * C)}, fund), legacyFee));
}

// The pre-v11 tag cutoff defaults to the v11 height on mainnet, so it changes
// no v10 block until a release moves it earlier; testnet is at v11 already.
void testHeatwaveTagCutoffHeight() {
  Logging::LoggerGroup nullLog;
  Currency mainnet = CurrencyBuilder(nullLog).currency();
  TEST(mainnet.heatwaveTagCutoffHeight() == parameters::HEATWAVE_TAG_CUTOFF_HEIGHT);
  TEST(mainnet.heatwaveTagCutoffHeight() <= mainnet.upgradeHeight(BLOCK_MAJOR_VERSION_11));
  Currency testnet = CurrencyBuilder(nullLog).testnet(true).currency();
  TEST(testnet.heatwaveTagCutoffHeight() == testnet.upgradeHeight(BLOCK_MAJOR_VERSION_11));
}

// Swaps are priced on the constant-product curve, not linearly at spot.
void testValidateSettlementSwapCurve() {
  TestChain t("swap");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint64_t rX = t.chain.getAmmPool().reserveXfg;
  const uint64_t rH = t.chain.getAmmPool().reserveHeat;
  const uint64_t input = rX / 10;
  const uint64_t gross = ammGetOutputAmount(input, rX, rH, 0);
  const uint64_t net = static_cast<uint64_t>(
      ((uint128_t)gross * (parameters::HEARTH_FEE_DIVISOR - parameters::HEARTH_FEE_BPS)) /
      parameters::HEARTH_FEE_DIVISOR);
  // /amm_quote uses this same helper; a wallet quote above net cannot settle.
  TEST(net == ammSwapNetOutput(input, rX, rH));
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto swap = [&](uint64_t output, uint64_t marker, uint64_t minOutput) {
    std::vector<uint8_t> extra;
    addAmmSwapAuthToExtra(extra, 0, input, output, minOutput);
    std::vector<TransactionOutput> outs{commitmentOut(output, parameters::HEAT_TERM)};
    if (marker > 0) outs.push_back(commitmentOut(marker, parameters::DEPOSIT_TERM_POOL_XFG));
    Blockchain::SettlementScratch scratch;
    return t.chain.validateSettlement(settlementTx({input + 1 * C}, outs, extra), 1, scratch,
                                      flows, fee, err);
  };

  // The curve's net output settles, the deposit carried by a pool marker.
  TEST(swap(net, input, 0) && fee == 1 * C);
  // Or with no marker at all: the declared input is the sink either way.
  TEST(swap(net, 0, 0) && fee == 1 * C);
  // One atom above the curve is refused.
  TEST(!swap(net + 1, input, 0));
  // The old linear price paid a 10%-of-reserve swap ~10% more than the curve.
  const uint64_t linear = static_cast<uint64_t>(
      ((uint128_t)input * rH / rX) * (parameters::HEARTH_FEE_DIVISOR - parameters::HEARTH_FEE_BPS) /
      parameters::HEARTH_FEE_DIVISOR);
  TEST(linear > net && !swap(linear, input, 0));
  // A marker may not carry more than the declared input.
  TEST(!swap(net, input + 1, 0));
  // The taker's own minimum is enforced.
  TEST(!swap(net, input, net + 1));
}

// Limit deposits escrow the declared amount; order ids are single-use.
void testValidateSettlementLimitDeposit() {
  TestChain t("limit");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  Crypto::Hash orderId;
  memset(orderId.data, 7, sizeof(orderId.data));
  const Crypto::Hash addressHash{};
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto deposit = [&](uint64_t price) {
    std::vector<uint8_t> extra;
    addLimitDepositToExtra(extra, 1, 100 * C, price, 1000, orderId, addressHash);
    return settlementTx({101 * C}, {commitmentOut(100 * C, parameters::DEPOSIT_TERM_POOL_XFG)}, extra);
  };

  Blockchain::SettlementScratch block;
  TEST(t.chain.validateSettlement(deposit(10 * parameters::ORDER_PRICE_TICK), 1, block, flows, fee, err) &&
       fee == 1 * C);
  // The same order id again in the same block is refused.
  TEST(!t.chain.validateSettlement(deposit(10 * parameters::ORDER_PRICE_TICK), 1, block, flows, fee, err));
  // Off-tick prices are refused.
  Blockchain::SettlementScratch fresh;
  TEST(!t.chain.validateSettlement(deposit(10 * parameters::ORDER_PRICE_TICK + 1), 1, fresh, flows, fee, err));
  // Audit 2026-11-11 M1: a 0.01 tick put the 0.125 launch price on an 8% grid.
  // 0.12512 HEAT/XFG — 0.1% off it — is a valid limit price.
  Blockchain::SettlementScratch nearLaunch;
  TEST(t.chain.validateSettlement(deposit(1251200), 1, nearLaunch, flows, fee, err));
}

// The interest-claim floor and the CD output gate must name the same height:
// a ring member below the floor may be a legacy deposit, and no CD exists
// before the first v12 block on either network.
void testCdActivationHeight() {
  Logging::LoggerGroup nullLog;
  Currency mainnet = CurrencyBuilder(nullLog).currency();
  TEST(mainnet.cdActivationHeight() == parameters::CD_ACTIVATION_HEIGHT);
  TEST(mainnet.cdActivationHeight() == mainnet.upgradeHeight(BLOCK_MAJOR_VERSION_12));
  Currency testnet = CurrencyBuilder(nullLog).testnet(true).currency();
  TEST(testnet.cdActivationHeight() == testnet.upgradeHeight(BLOCK_MAJOR_VERSION_12));
  TEST(testnet.cdActivationHeight() > testnet.upgradeHeight(BLOCK_MAJOR_VERSION_11));
  for (const Currency* network : {&mainnet, &testnet}) {
    const uint32_t lastLegacyCapableHeight = network->upgradeHeight(BLOCK_MAJOR_VERSION_11);
    TEST(network->blockMajorVersionAtHeight(lastLegacyCapableHeight) < BLOCK_MAJOR_VERSION_11);
    TEST(lastLegacyCapableHeight < network->cdActivationHeight());
    TEST(network->blockMajorVersionAtHeight(network->cdActivationHeight()) < BLOCK_MAJOR_VERSION_12);
    TEST(network->blockMajorVersionAtHeight(network->cdActivationHeight() + 1) == BLOCK_MAJOR_VERSION_12);
  }
}

// Testnet must run v11 rules past the Hearth bootstrap for long enough to exercise
// the call auction and two FCI quarters of vote tallies before v12 starts. At the
// old v12 height (180) the auction ran for 79 blocks (102..180).
void testTestnetRunsV11PastTheBootstrap() {
  Logging::LoggerGroup nullLog;
  Currency testnet = CurrencyBuilder(nullLog).testnet(true).currency();
  TEST(testnet.upgradeHeight(BLOCK_MAJOR_VERSION_11) == parameters::TESTNET_UPGRADE_HEIGHT_V11);
  TEST(testnet.upgradeHeight(BLOCK_MAJOR_VERSION_12) == parameters::TESTNET_UPGRADE_HEIGHT_V12);
  TEST(parameters::TESTNET_UPGRADE_HEIGHT_V12 == 1000);
  TEST(testnet.hasIncreasingUpgradeSchedule());
  TEST(CurrencyBuilder(nullLog).currency().hasIncreasingUpgradeSchedule());
  const uint32_t auctionStart = testnet.upgradeHeight(BLOCK_MAJOR_VERSION_11) + testnet.bootstrapBlocks();
  const uint32_t twoFciQuarters =
      2 * parameters::FCI_EPOCHS_PER_QUARTER * static_cast<uint32_t>(parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  TEST(testnet.upgradeHeight(BLOCK_MAJOR_VERSION_12) >= auctionStart + twoFciQuarters);
  TEST(testnet.blockMajorVersionAtHeight(auctionStart + twoFciQuarters) == BLOCK_MAJOR_VERSION_11);
}

// Limit fills are priced on the curve: an order's limit holds for its average
// price over the fill, and a sell/buy round trip no longer profits.
void testLimitFillsOnTheCurve() {
  const uint64_t C = parameters::COIN;
  const uint64_t X = 10000 * C, H = 1000 * C;

  // Selling f pays an average of H/(X+f); at 0.08 HEAT/XFG that allows 2,500.
  const uint64_t sellLimit = 8 * C / 100;
  const uint64_t f = ammLimitSellCapacity(X, H, sellLimit);
  TEST(f == 2500 * C);
  const uint64_t gross = ammGetOutputAmount(f, X, H, 0);
  TEST((uint128_t)gross * C >= (uint128_t)sellLimit * f);
  const uint64_t past = ammGetOutputAmount(f + C, X, H, 0);
  TEST((uint128_t)past * C < (uint128_t)sellLimit * (f + C));

  // Taking g costs an average of H/(X−g); at 0.125 HEAT/XFG that allows 2,000.
  const uint64_t buyLimit = 125 * C / 1000;
  const uint64_t g = ammLimitBuyCapacity(X, H, buyLimit);
  TEST(g == 2000 * C);
  const uint64_t cost = ammCostToTake(g, H, X);
  TEST((uint128_t)cost * C <= (uint128_t)buyLimit * g);
  // The cost rounds up, so the product of the reserves never shrinks.
  TEST((uint128_t)(H + cost) * (X - g) >= (uint128_t)H * X);
  TEST(ammCostToTake(X, H, X) == 0);

  // Round trip at the 5% backstop cap: sell 500 XFG, buy back with all the
  // HEAT received. At the old flat spot price it came back ~8% ahead.
  const uint64_t sell = X / 20;
  const uint64_t heatGot = ammGetOutputAmount(sell, X, H, 0) / 100 * 99;
  const uint64_t xfgBack = ammGetOutputAmount(heatGot, H - heatGot, X + sell, 0) / 100 * 99;
  TEST(xfgBack < sell);
  const uint64_t flatHeat = static_cast<uint64_t>((uint128_t)sell * H / X) / 100 * 99;
  const uint64_t flatBack = static_cast<uint64_t>(
      (uint128_t)flatHeat * (X + sell) / (H - flatHeat)) / 100 * 99;
  TEST(flatBack > sell);
}

// Swaps may move the pool at most HEARTH_MAX_BLOCK_PRICE_MOVE_PCT from the
// block's opening price: 100 = double or half.
void testSwapPriceBand() {
  TestChain t("band");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint64_t rX = t.chain.getAmmPool().reserveXfg;
  const uint64_t rH = t.chain.getAmmPool().reserveHeat;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto sell = [&](uint64_t input) {
    const uint64_t output = ammSwapNetOutput(input, rX, rH);
    std::vector<uint8_t> extra;
    addAmmSwapAuthToExtra(extra, 0, input, output, 0);
    Blockchain::SettlementScratch scratch;
    scratch.openingSpot = ammGetSpotPrice(rX, rH);
    return t.chain.validateSettlement(
        settlementTx({input + 1 * C}, {commitmentOut(output, parameters::HEAT_TERM),
                                       commitmentOut(input, parameters::DEPOSIT_TERM_POOL_XFG)}, extra),
        1, scratch, flows, fee, err);
  };
  // Selling 30% of the XFG reserve leaves the price at ~0.59× — inside.
  TEST(sell(rX * 3 / 10));
  // Selling 50% leaves it at ~0.44× — past half, refused for that reason.
  TEST(!sell(rX / 2) && err.find("band") != std::string::npos);
}

// Regression: the coinbase blacklist must cover every settlement tag.
//
// prevalidate_miner_transaction used to keep its own hand-maintained list of
// settlement tags. That list had drifted from isHeatwaveTag: it omitted the two
// RETIRED legacy LP tags (TransactionExtraAmmAddLiquidity / AmmRemoveLiquidity).
// The coinbase is pushed BEFORE the settlement loop, so validateSettlement -- which
// rejects those tags for regular transactions -- never sees it, and the legacy
// branch in pushTransaction would add the tag's self-asserted amounts straight into
// m_ammPool reserves. m_ammPool is not persisted, so a corrupted reserve reproduces
// on every resync.
//
// The blacklist is now derived from isHeatwaveTag, so this asserts the property
// that makes it safe: every settlement tag is one the coinbase path rejects, so the
// two lists cannot drift apart again.
// Test-only access to Blockchain's private prevalidate_miner_transaction, declared
// as a friend in Blockchain.h. The coinbase settlement-tag check had NO coverage,
// which is how its blacklist drifted out of sync with isHeatwaveTag and admitted
// the retired legacy AMM LP tags.
namespace CryptoNote {
class CoreInputCheckTestAccess {
 public:
  static bool mixinAccepted(core& node, const Transaction& tx, uint8_t blockMajorVersion, bool keptByBlock) {
    return node.check_tx_mixin(tx, blockMajorVersion, keptByBlock);
  }
};

class VaultCoreTestAccess {
public:
  static bool prevalidateCoinbase(Blockchain& chain, const Block& b, uint32_t height) {
    return chain.prevalidate_miner_transaction(b, height);
  }
  static uint64_t ammReserveXfg(const Blockchain& chain) { return chain.m_ammPool.reserveXfg; }
  static uint64_t ammReserveHeat(const Blockchain& chain) { return chain.m_ammPool.reserveHeat; }
  static size_t coinbaseUnlockWindow(const Blockchain& chain) { return chain.m_currency.minedMoneyUnlockWindow(); }
  static bool unusableRingMemberFromV11(const Blockchain& chain, const CommitmentOutputRef& ref) {
    return chain.isUnspendableAfterHeatwave(ref);
  }
  // Block validation must judge its transactions by the block's OWN version.
  // checkCommitmentSpendInput used to derive it from getBlockMajorVersionForHeight(H+1),
  // which during a block's validation is the NEXT height's rules.
  static bool txOutputsValid(Blockchain& chain, const Transaction& tx, uint32_t height, uint8_t v) {
    return chain.check_tx_outputs(tx, height, v);
  }
  // The fallback used when the caller passes 0. Reproduced here from the public
  // authority so the test pins the convention the mempool and template paths use.
  static uint8_t derivedVersion(const Blockchain& chain, uint32_t height) {
    return chain.getBlockMajorVersionForHeight(height);
  }
  static uint8_t getBlockMajorVersionForHeightForTest(const Blockchain& chain, uint32_t height) {
    return chain.getBlockMajorVersionForHeight(height);
  }
  static uint32_t m_currency_upgrade_height_v11(const Blockchain& chain) {
    return chain.m_currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  }
  static void setAuntPolHearthLegs(Blockchain& chain, uint64_t xfg, uint64_t heat) {
    chain.m_auntPolHearthPendingXfg = xfg;
    chain.m_auntPolHearthHeatReserve = heat;
  }
  static bool runEpochWork(Blockchain& chain, const Block& b, uint32_t height, uint64_t auntPolFees = 0) {
    return chain.processBlockEpochWork(b, height, Crypto::Hash{}, auntPolFees);
  }
  static uint64_t auntPolFeesInBlock(const Blockchain& chain, const Blockchain::BlockEntry& block) {
    return chain.auntPolFeesInBlock(block);
  }
  static void setEpochAuntPolFees(Blockchain& chain, uint64_t fees) { chain.m_currentEpochAuntPolFees = fees; }
  static uint64_t totalAuntPolFeesCollected(const Blockchain& chain) { return chain.m_totalAuntPolFeesCollected; }
  static bool coinbaseValid(Blockchain& chain, const Block& b, uint32_t height, uint64_t alreadyGenerated, uint64_t fee) {
    uint64_t reward = 0;
    int64_t emissionChange = 0;
    return chain.validate_miner_transaction(b, height, 0, alreadyGenerated, fee, reward, emissionChange, {}, 0);
  }
  static auto emptyBlock() { return Blockchain::BlockEntry{}; }
  static bool connectBlock(Blockchain& chain, Blockchain::BlockEntry& block) {
    for (uint16_t t = 1; t < block.transactions.size(); ++t) {
      if (!chain.pushTransaction(block, getObjectHash(block.transactions[t].tx), TxIndex{block.height, t})) return false;
    }
    if (!chain.pushBlock(block)) return false;
    chain.pushToBankingIndex(block, 0);
    return true;
  }
  static bool connectWithMiner(Blockchain& chain, Blockchain::BlockEntry& block) {
    block.transactions[0].tx = block.bl.baseTransaction;
    if (!chain.pushTransaction(block, getObjectHash(block.bl.baseTransaction), TxIndex{block.height, 0})) return false;
    if (block.height > 0 && block.height % epochDuration(chain) == 0) chain.recordEpochSnapshot(block.height);
    return connectBlock(chain, block);
  }
  static uint64_t epochSnapshotCarryAfterRoundTrip(const Blockchain& chain) {
    auto snapshot = chain.m_epochSnapshots.back().second;
    std::vector<uint8_t> bytes;
    Common::VectorOutputStream sink(bytes);
    BinaryOutputStreamSerializer writer(sink);
    snapshot.serialize(writer);
    Blockchain::EpochStateSnapshot restored{};
    Common::MemoryInputStream source(bytes.data(), bytes.size());
    BinaryInputStreamSerializer reader(source);
    restored.serialize(reader);
    return restored.auntPolFeeCarryXfg;
  }
  static void clearFeeContributions(Blockchain& chain) {
    chain.m_blockAuntPolFeeContributions.clear();
    chain.m_blockEpochDistributions.clear();
  }
  // The newest epoch snapshot written to bytes and read back, as the block cache does.
  static std::pair<uint64_t, uint64_t> epochSnapshotFeesAfterRoundTrip(const Blockchain& chain) {
    auto snapshot = chain.m_epochSnapshots.back().second;
    std::vector<uint8_t> bytes;
    Common::VectorOutputStream sink(bytes);
    BinaryOutputStreamSerializer writer(sink);
    snapshot.serialize(writer);
    Blockchain::EpochStateSnapshot restored{};
    Common::MemoryInputStream source(bytes.data(), bytes.size());
    BinaryInputStreamSerializer reader(source);
    restored.serialize(reader);
    return {restored.epochAuntPolFees, restored.totalAuntPolFeesCollected};
  }
  static FuegoCostIndex::Snapshot fciState(const Blockchain& chain) { return chain.m_fuegoCostIndex.snapshot(); }
  static Block blockAt(Blockchain& chain, uint32_t height) { return chain.m_blocks[height].bl; }
  static void rollbackTipVoteAs(Blockchain& chain, uint8_t majorVersion) {
    Block& tip = const_cast<Blockchain::BlockEntry&>(chain.m_blocks.back()).bl;
    const uint8_t mined = tip.majorVersion;
    tip.majorVersion = majorVersion;
    chain.rollbackFciBlock(chain.m_blocks.size() - 1);
    tip.majorVersion = mined;
  }
  static void disconnectBlock(Blockchain& chain) { chain.popBlock(get_block_hash(chain.m_blocks.back().bl)); }
  static bool spentKeyImage(const Blockchain& chain, const Crypto::KeyImage& keyImage) {
    return chain.m_indexManager.spentKeys().contains(keyImage);
  }
  static uint64_t epochDuration(const Blockchain& chain) {
    return chain.m_currency.isTestnet() ? parameters::TESTNET_EPOCH_DURATION_BLOCKS
                                        : parameters::EPOCH_DURATION_BLOCKS;
  }
  static void runOrderbookBlock(Blockchain& chain, uint32_t height) {
    Block b{};
    b.majorVersion = BLOCK_MAJOR_VERSION_11;
    chain.processOrderbookForBlock(b, {}, height);
  }
  static void addLimitDeposit(Blockchain& chain, const Crypto::Hash& orderId, uint8_t side,
                              uint64_t amount, uint64_t targetPrice, uint32_t height,
                              const Crypto::Hash* addressHash = nullptr) {
    Blockchain::LimitDepositInfo dep{side, amount, targetPrice, 0, addressHash ? *addressHash : orderId, false};
    dep.depositedAmount = amount;
    dep.createdHeight = height;
    chain.m_limitDeposits[orderId] = dep;
    chain.indexLimitOrder(orderId);
    (side == 1 ? chain.m_ammPool.pendingXfg : chain.m_ammPool.pendingHeat) += amount;
  }
  static uint64_t proceedsHeat(const Blockchain& chain, const Crypto::Hash& orderId) {
    return chain.m_limitDeposits.at(orderId).proceedsHeat;
  }
  static uint64_t proceedsXfg(const Blockchain& chain, const Crypto::Hash& orderId) {
    return chain.m_limitDeposits.at(orderId).proceedsXfg;
  }
  static uint64_t escrowLeft(const Blockchain& chain, const Crypto::Hash& orderId) {
    return chain.m_limitDeposits.at(orderId).amount;
  }
  static std::vector<uint8_t> saveOrderbookState(Blockchain& chain) {
    std::vector<uint8_t> bytes;
    Common::VectorOutputStream out(bytes);
    BinaryOutputStreamSerializer s(out);
    chain.serializeOrderbookState(s);
    return bytes;
  }
  static void resetToStartup(Blockchain& chain) { chain.rebuildCache(); }
  static size_t epochSnapshotCount(const Blockchain& chain) { return chain.m_epochSnapshots.size(); }
  static uint32_t newestEpochSnapshotHeight(const Blockchain& chain) { return chain.m_epochSnapshots.back().first; }
  static bool pushBlockWithTransactions(Blockchain& chain, const Block& block, const std::vector<Transaction>& transactions) {
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    Crypto::Hash id;
    return get_block_hash(block, id) &&
           chain.pushBlock(block, transactions, id, bvc, chain.getCurrentBlockchainHeight()) &&
           bvc.m_added_to_main_chain && !bvc.m_verification_failed;
  }
  static void setAmmReserves(Blockchain& chain, uint64_t xfg, uint64_t heat) {
    chain.m_ammPool.reserveXfg = xfg;
    chain.m_ammPool.reserveHeat = heat;
  }
  static uint64_t buyOraclePriceBefore(const Blockchain& chain, uint32_t height) {
    return chain.hearthBuyOraclePriceBefore(height);
  }
  static void expireDeposit(Blockchain& chain, const Crypto::Hash& orderId) {
    chain.m_limitDeposits.at(orderId).expired = true;
    chain.indexLimitOrder(orderId);
  }
  static void setAuntPolFeeCarry(Blockchain& chain, uint64_t carry) { chain.m_auntPolFeeCarryXfg = carry; }
  static uint32_t callAuctionStart(const Blockchain& chain) { return chain.callAuctionStartHeight(); }
  static void setHeatOnDeposit(Blockchain& chain, uint64_t heat) { chain.m_heatOnDeposit = heat; }
  static void emptyAmmPool(Blockchain& chain) { chain.m_ammPool = AmmPoolState{}; }
  static void recordSpots(Blockchain& chain, uint32_t fromHeight, uint32_t count, uint64_t price) {
    for (uint32_t i = 0; i < count; ++i) chain.m_blockSpotHistory.push_back({fromHeight + i, price});
  }
  static void markWithdrawn(Blockchain& chain, const Crypto::Hash& orderId, uint32_t height) {
    auto& dep = chain.m_limitDeposits.at(orderId);
    (dep.side == 1 ? chain.m_ammPool.pendingXfg : chain.m_ammPool.pendingHeat) -= dep.amount;
    dep.withdrawnAmount = dep.amount;
    dep.withdrawn = true;
    dep.withdrawnHeight = height;
    chain.indexLimitOrder(orderId);
  }
  // One transaction at index 1 of a block at `height`, version `v` (index 0 is
  // the coinbase slot), driven through the production push/pop.
  static Blockchain::BlockEntry blockWith(const Transaction& tx, uint32_t height, uint8_t v) {
    Blockchain::BlockEntry block{};
    block.bl.majorVersion = v;
    block.height = height;
    block.transactions.resize(2);
    block.transactions[1].tx = tx;
    return block;
  }
  static bool orderbookInBootstrapAfter(Blockchain& chain, uint32_t height) {
    Block block;
    block.majorVersion = BLOCK_MAJOR_VERSION_11;
    chain.processOrderbookForBlock(block, {}, height);
    return chain.isOrderbookInBootstrap();
  }
  static uint32_t indexMultisigOutputInTip(Blockchain& chain, const Transaction& tx, uint64_t amount) {
    Blockchain::BlockEntry tip = chain.m_blocks.back();
    const uint32_t tipIndex = static_cast<uint32_t>(chain.m_blocks.size() - 1);
    Blockchain::TransactionEntry entry{};
    entry.tx = tx;
    tip.transactions.push_back(entry);
    chain.m_blocks.pop_back();
    chain.m_blocks.push_back(tip);
    chain.m_bankingIndex.popBlock();
    chain.pushToBankingIndex(tip, 0);
    auto& usages = chain.m_indexManager.multisigOutputs()[amount];
    usages.push_back({TxIndex{tipIndex, static_cast<uint16_t>(tip.transactions.size() - 1)}, 0, false});
    return static_cast<uint32_t>(usages.size() - 1);
  }
  static bool multisigOutputSpent(Blockchain& chain, uint64_t amount, uint32_t outputIndex) {
    return chain.m_indexManager.multisigOutputs().data().at(amount).at(outputIndex).isUsed;
  }
  static bool inputsValidAt(Blockchain& chain, const Transaction& tx, uint8_t blockMajorVersion) {
    return chain.checkTransactionInputs(tx, nullptr, blockMajorVersion);
  }
  static bool pushTx(Blockchain& chain, Blockchain::BlockEntry& block) {
    return chain.pushTransaction(block, getObjectHash(block.transactions[1].tx), TxIndex{block.height, 1});
  }
  static void popTx(Blockchain& chain, const Blockchain::BlockEntry& block) {
    chain.popTransaction(block.transactions[1].tx, getObjectHash(block.transactions[1].tx),
                         block.height, block.bl.majorVersion);
  }
  // The transaction in slot 0, where a coinbase sits.
  static Blockchain::BlockEntry coinbaseBlockWith(const Transaction& tx, uint32_t height, uint8_t v) {
    Blockchain::BlockEntry block{};
    block.bl.majorVersion = v;
    block.height = height;
    block.transactions.resize(1);
    block.transactions[0].tx = tx;
    return block;
  }
  static bool pushCoinbaseTx(Blockchain& chain, Blockchain::BlockEntry& block) {
    return chain.pushTransaction(block, getObjectHash(block.transactions[0].tx), TxIndex{block.height, 0});
  }
  static void popCoinbaseTx(Blockchain& chain, const Blockchain::BlockEntry& block) {
    chain.popTransaction(block.transactions[0].tx, getObjectHash(block.transactions[0].tx),
                         block.height, block.bl.majorVersion);
  }
  static LegacySpendCap legacyCap(const Blockchain& chain) { return chain.m_legacySpendCap; }
  static void setPendingXfg(Blockchain& chain, uint64_t amount) { chain.m_ammPool.pendingXfg = amount; }
  static uint64_t pendingXfg(const Blockchain& chain) { return chain.m_ammPool.pendingXfg; }
  static void addLegacySpend(Blockchain& chain, const SpendIndex& index) {
    chain.m_legacySpendCap.addSpends({{index, 1}});
  }
  static void removeLegacySpend(Blockchain& chain, const SpendIndex& index) {
    chain.m_legacySpendCap.removeSpends({{index, 1}});
  }
  static bool legacyCapAdmits(Blockchain& chain, const Transaction& tx, uint8_t blockMajorVersion) {
    return chain.checkLegacySpendCap(tx, SpendTally(), blockMajorVersion);
  }
  static void recordRemint(Blockchain& chain, uint32_t height, uint64_t amount) {
    chain.recordRemint(height, amount);
  }
  static void unrecordRemint(Blockchain& chain, uint32_t height) { chain.unrecordRemint(height); }
  static bool indexAlias(Blockchain& chain, const TransactionExtraAliasRegistration& registration) {
    AliasEntry entry;
    entry.alias = registration.alias;
    entry.ownerAddress = registration.ownerAddress;
    entry.aliasHash = registration.aliasHash;
    entry.addressHash = registration.addressHash;
    entry.aliasType = registration.aliasType;
    return chain.m_aliasIndex.registerAlias(entry);
  }
  static bool unindexAlias(Blockchain& chain, const std::string& alias) { return chain.m_aliasIndex.removeAlias(alias); }
  static bool validateCoinbase(Blockchain& chain, const Block& b, uint32_t height, uint64_t alreadyGenerated,
                               uint64_t remint) {
    uint64_t reward = 0;
    int64_t emissionChange = 0;
    return chain.validate_miner_transaction(b, height, 0, alreadyGenerated, 0, reward, emissionChange, {}, remint);
  }
  static void bankBlock(Blockchain& chain, const Blockchain::BlockEntry& block) {
    chain.pushToBankingIndex(block, 0);
  }
  static void addCommitmentRingMember(Blockchain& chain, uint64_t amount, uint32_t term, uint32_t height,
                                      const Crypto::PublicKey& commitKey) {
    CommitmentOutputRef ref{};
    ref.term = term;
    ref.transactionIndex.block = height;
    ref.transactionIndex.transaction = 1;
    ref.commitKey = commitKey;
    chain.m_indexManager.commitmentOutputs()[amount].push_back(ref);
  }
  static bool commitmentSpendValid(Blockchain& chain, const TransactionInputCommitmentSpend& input,
                                   const Crypto::Hash& prefixHash, const std::vector<Crypto::Signature>& signatures,
                                   uint8_t blockMajorVersion) {
    return chain.checkCommitmentSpendInput(input, prefixHash, signatures, nullptr, blockMajorVersion);
  }
  static bool commitmentTransferValid(Blockchain& chain, const TransactionInputCommitmentTransfer& input,
                                      const Crypto::Hash& prefixHash, const std::vector<Crypto::Signature>& signatures,
                                      uint8_t blockMajorVersion) {
    return chain.checkCommitmentTransferInput(input, prefixHash, signatures, nullptr, blockMajorVersion);
  }
  static void markLastRingMemberSlashed(Blockchain& chain, uint64_t amount) {
    chain.m_indexManager.commitmentOutputs()[amount].back().isSlashed = true;
  }
  static std::vector<uint32_t> nodeDecoyIndexes(Blockchain& chain, uint64_t amount, uint32_t ringTerm) {
    std::vector<COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry> decoys;
    chain.getRandomCommitmentOutputsForAmount(amount, 64, decoys, 0, ringTerm);
    std::vector<uint32_t> indexes;
    for (const auto& decoy : decoys) indexes.push_back(decoy.global_amount_index);
    std::sort(indexes.begin(), indexes.end());
    return indexes;
  }
  static std::vector<CommitmentOutputRef> commitmentRingMembers(const Blockchain& chain, uint64_t amount) {
    const auto it = chain.m_indexManager.commitmentOutputs().find(amount);
    return it == chain.m_indexManager.commitmentOutputs().end() ? std::vector<CommitmentOutputRef>()
                                                                : std::vector<CommitmentOutputRef>(it->second.begin(), it->second.end());
  }
  static size_t keyOutputCount(const Blockchain& chain) {
    size_t count = 0;
    for (const auto& amountOutputs : chain.m_indexManager.outputs().data()) count += amountOutputs.second.size();
    return count;
  }
  static void addHeatRingMember(Blockchain& chain, uint64_t amount) {
    CommitmentOutputRef ref{};
    ref.term = parameters::HEAT_TERM;
    ref.transactionIndex.transaction = 1;
    chain.m_indexManager.commitmentOutputs()[amount].push_back(ref);
  }
  static void markExpired(Blockchain& chain, const Crypto::Hash& orderId) {
    chain.m_limitDeposits.at(orderId).expired = true;
    chain.indexLimitOrder(orderId);
  }
  static bool isResting(const Blockchain& chain, const Crypto::Hash& orderId) {
    return chain.m_restingLimitOrders.count(orderId) > 0;
  }
  static bool limitOrderIndexMatchesDeposits(const Blockchain& chain) {
    std::set<Crypto::Hash, Blockchain::HashLess> resting, withdrawn;
    for (const auto& kv : chain.m_limitDeposits) {
      if (kv.second.withdrawn) withdrawn.insert(kv.first);
      else if (!kv.second.expired) resting.insert(kv.first);
    }
    return resting == chain.m_restingLimitOrders && withdrawn == chain.m_withdrawnLimitOrders;
  }
  static void reverseOrderFills(Blockchain& chain, uint32_t height) { chain.reverseOrderFillsFor(height); }
  static bool hasLimitDeposit(const Blockchain& chain, const Crypto::Hash& orderId) {
    return chain.m_limitDeposits.count(orderId) > 0;
  }
  static uint64_t cdFeeHeatFromXfg(const Blockchain& chain) { return chain.m_cdFeeHeatFromXfg; }
  static bool auctionFillsSettle(const Blockchain& chain, const AuctionResult& auction) {
    return chain.auctionFillsSettle(auction);
  }
  static void popOrderbookBlock(Blockchain& chain, uint32_t height) {
    chain.restoreOrderbookSnapshotFor(height);
  }
  static void recordBlockSpot(Blockchain& chain, uint32_t height, uint64_t spot) {
    chain.recordBlockSpot(height, spot);
  }
  static void dropBlockSpot(Blockchain& chain, uint32_t height) { chain.dropBlockSpot(height); }
  static size_t maxRollbackHistory() { return Blockchain::MAX_ROLLBACK_HISTORY; }
  static void setRemintBurned(Blockchain& chain, uint64_t amount) { chain.m_remintBurnedXfg = amount; }
  static uint64_t oraclePriceBefore(const Blockchain& chain, uint32_t height) {
    return chain.hearthOraclePriceBefore(height);
  }
  static void loadOrderbookState(Blockchain& chain, const std::vector<uint8_t>& bytes) {
    Common::MemoryInputStream in(bytes.data(), bytes.size());
    BinaryInputStreamSerializer s(in);
    chain.serializeOrderbookState(s);
  }
};
} // namespace CryptoNote

// Regression: the v11+ AuntPoLHearth (AuntPoL) must run at the epoch
// boundary. It was nested inside the pre-v11 GENERAL_RESERVE convert branch
// (`majorVersion < V11 && pending > 0`), so from v11 on the premium legs
// accumulated forever, no protocol LP shares were ever minted, and the
// bootstrap seed could never be repaid. Legs are paired at the pool ratio and
// the unpaired excess carries to the next epoch.
void testAuntPolHearthPairsAtV11EpochBoundary() {
  TestChain t("auntpol");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  const uint64_t xfgBefore = pool.reserveXfg, heatBefore = pool.reserveHeat;
  const uint64_t sharesBefore = pool.totalLpShares;
  TEST(t.chain.getProtocolLpShares() == 0);

  // 80 XFG pairs with 10 HEAT at the 8:1 seed ratio; 2 HEAT is excess.
  const uint64_t legXfg = 80 * C, legHeat = 12 * C;
  const uint64_t pairedHeat = static_cast<uint64_t>(
      ((uint128_t)legXfg * heatBefore) / xfgBefore);
  TEST(pairedHeat == 10 * C);
  VaultCoreTestAccess::setAuntPolHearthLegs(t.chain, legXfg, legHeat);

  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  const uint32_t h = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  VaultCoreTestAccess::recordSpots(t.chain, 0, h, ammGetSpotPrice(xfgBefore, heatBefore));
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, h));

  const uint64_t shares = t.chain.getProtocolLpShares();
  TEST(shares > 0);
  TEST(shares == ammMintLpShares(legXfg, pairedHeat, sharesBefore, xfgBefore, heatBefore));
  TEST(pool.reserveXfg == xfgBefore + legXfg);
  TEST(pool.reserveHeat == heatBefore + pairedHeat);
  TEST(pool.totalLpShares == sharesBefore + shares);
  TEST(t.chain.getAuntPolHearthPendingXfg() == 0);
  TEST(t.chain.getAuntPolHearthHeatReserve() == legHeat - pairedHeat);
  // Owned value is far below the two-leg seed obligation: not repaid yet.
  TEST(!t.chain.isBootstrapRepaid());
}

// Regression: a coinbase must not be able to create AMM pool state, at any version.
//
// prevalidate_miner_transaction kept a hand-maintained list of settlement tags that
// had drifted from isHeatwaveTag: it omitted the two RETIRED legacy LP tags. The
// coinbase is pushed BEFORE the settlement loop, so validateSettlement -- which
// rejects those tags for regular transactions -- never saw it, and the (now deleted)
// legacy branch in pushTransaction would apply the tag's self-asserted amounts
// straight into m_ammPool. One miner could set AMM reserves network-wide; m_ammPool
// is serialized, so a corrupted cache would persist it.
//
// This calls the REAL function, so it fails if the coinbase check regresses.
void testCoinbaseRejectsEverySettlementTag() {
  auto tagIn = [](const std::vector<uint8_t>& extra) {
    std::vector<TransactionExtraField> fields;
    if (!parseTransactionExtra(extra, fields)) return TransactionExtraField{};
    return fields.empty() ? TransactionExtraField{} : fields[0];
  };

  TestChain t("coinbase_tags");
  TEST(t.ok);
  const uint64_t reserveXfgBefore = VaultCoreTestAccess::ammReserveXfg(t.chain);
  const uint64_t reserveHeatBefore = VaultCoreTestAccess::ammReserveHeat(t.chain);

  auto coinbaseWith = [&](const std::vector<uint8_t>& extra, uint8_t version = BLOCK_MAJOR_VERSION_11) {
    // Must be a VALID coinbase apart from the extra, otherwise prevalidate returns
    // false early (input count/type, blockIndex, unlockTime, outputs) and the
    // settlement-tag check never runs -- which would make every assertion below
    // pass for the wrong reason.
    const uint32_t h = 1;
    Block b{};
    b.majorVersion = version;
    b.minorVersion = BLOCK_MINOR_VERSION_1;
    b.timestamp = 1;
    b.baseTransaction.inputs.push_back(BaseInput{h});
    b.baseTransaction.unlockTime = h + VaultCoreTestAccess::coinbaseUnlockWindow(t.chain);
    b.baseTransaction.outputs.push_back(keyOut(50 * parameters::COIN));
    b.baseTransaction.extra = extra;
    return b;
  };

  // Sanity: a coinbase with NO extra passes prevalidation, so the rejections below
  // are attributable to the settlement tag and nothing else.
  TEST(VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith({}), 1));

  // The two tags the old blacklist MISSED. Each must now be refused at v11.
  std::vector<uint8_t> lpAdd;
  TEST(addAmmAddLiquidityToExtra(lpAdd, 1000 * parameters::COIN, 0));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(lpAdd), 1));

  std::vector<uint8_t> lpRemove;
  TEST(addAmmRemoveLiquidityToExtra(lpRemove, 500, 0, 0));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(lpRemove), 1));

  // A tag the old blacklist DID list, to prove the derived check did not narrow it.
  std::vector<uint8_t> fund;
  TEST(addAuntPolFundToExtra(fund, 0, 50 * parameters::COIN));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(fund), 1));

  std::vector<uint8_t> mint;
  TEST(addHeatMintAuthToExtra(mint, 10 * parameters::COIN, 1 * parameters::COIN));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(mint), 1));

  // From v11 the alias fee is burned in settlement, which the coinbase skips.
  TransactionExtraAliasRegistration coinbaseAlias;
  coinbaseAlias.alias = "minerals";
  coinbaseAlias.ownerAddress = "miner-owner";
  coinbaseAlias.aliasType = 1;
  std::vector<uint8_t> aliasExtra;
  TEST(addAliasToExtra(aliasExtra, coinbaseAlias));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(aliasExtra), 1));
  TEST(VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith({}, BLOCK_MAJOR_VERSION_12), 1));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(aliasExtra, BLOCK_MAJOR_VERSION_12), 1));
  // Nor may it release or transfer one: it is applied first in its block, ahead
  // of registrations settlement already admitted.
  TransactionExtraAliasTransfer coinbaseTransfer;
  coinbaseTransfer.alias = "minerals";
  coinbaseTransfer.oldOwnerAddress = "miner-owner";
  coinbaseTransfer.newOwnerAddress = "victim-owner";
  std::vector<uint8_t> transferExtra;
  TEST(addAliasTransferToExtra(transferExtra, coinbaseTransfer));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(transferExtra), 1));
  TransactionExtraAliasRelease coinbaseRelease;
  coinbaseRelease.alias = "minerals";
  coinbaseRelease.ownerAddress = "miner-owner";
  std::vector<uint8_t> releaseExtra;
  TEST(addAliasReleaseToExtra(releaseExtra, coinbaseRelease));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(releaseExtra), 1));
  std::vector<uint8_t> coinbaseBurn;
  TEST(addRemintBurnToExtra(coinbaseBurn, parameters::COIN));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWith(coinbaseBurn), 1));

  // The retired tags are still settlement tags, so they stay covered as the single
  // shared list evolves.
  TEST(isHeatwaveTag(tagIn(lpAdd)));
  TEST(isHeatwaveTag(tagIn(lpRemove)));

  // And the pool is untouched by prevalidation itself.
  TEST(VaultCoreTestAccess::ammReserveXfg(t.chain) == reserveXfgBefore);
  TEST(VaultCoreTestAccess::ammReserveHeat(t.chain) == reserveHeatBefore);

  // The retired tags are still refused on the regular-transaction path too.
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto settles = [&](const std::vector<uint8_t>& extra) {
    Blockchain::SettlementScratch scratch;
    return t.chain.validateSettlement(
      settlementTx({100 * parameters::COIN}, {keyOut(99 * parameters::COIN)}, extra),
      1, scratch, flows, fee, err);
  };
  TEST(!settles(lpAdd));
  TEST(!settles(lpRemove));
}


// Regression: a block rejected for cumulative size must unwind the state its
// transactions already connected.
//
// pushBlock connects the miner tx and every block tx as it goes. Three of the four
// exits in that range pop first (block.transactions.pop_back() + popTransactions);
// the cumulative-size exit did not. The block is never pushed, so nothing would
// ever pop those transactions, and the mutations were permanent:
//   - CD_APY_POOL vault UTXOs debited and change minted with no reversal,
//   - m_feePoolBalance decremented,
//   - key images stranded in spentKeys(), bricking a third party's pending CD
//     withdrawal and forking the node,
//   - phantom TxIndex entries left in the index; a later KeyInput naming that
//     offset reaches m_blocks[H] with m_blocks.size() == H, and
//     SwappedVector::operator[] throws with nothing catching it -> daemon death.
//
// This asserts the symmetry directly: popTransactions() must reverse every
// mutation a connect made, so a vault spend is fully un-spent and the fee pool is
// restored. The same exit is exercised whether the block is rejected at the size
// check or anywhere after the transactions landed.
void testRejectedBlockUnwindsVaultSpend() {
  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(100, 1000, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);
  vault.addUtxo(200, 1000, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);

  const uint64_t before = vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
  TEST(before == 2000);

  // A claim spends vault UTXOs and mints the overshoot back as change, exactly as
  // Blockchain.cpp:6303-6321 does for a CD-interest claim.
  VaultUtxoSet::SpendResult r =
      vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 300);
  TEST(r.amountSpent >= 300);
  TEST(!r.spentIndices.empty());
  const uint64_t debited = vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
  TEST(debited < before);

  // popTransactions() replays the reversal. Without the fix the rejected block
  // leaves `debited` in place forever -- the pool drained with no value created.
  vault.unSpendUtxos(r.spentIndices);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == before);
  TEST(vault.spentCount() == 0);
}

// An LP-denominated vault UTXO must survive a cache round-trip. The deserializer
// bounded the asset field against HEAT, so LP (2) was rejected, and the bare
// `return` left serialize() mid-stream so every field after auntpol_vault was read
// from the wrong offset.
void testVaultUtxoSetLpSurvivesSerialize() {
  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(100, 777, AssetType::LP, VaultPartition::LP_RESERVE, h);

  CryptoNote::BinaryArray blob = CryptoNote::storeToBinary<VaultUtxoSet>(vault);
  VaultUtxoSet restored;
  CryptoNote::loadFromBinary<VaultUtxoSet>(restored, blob);

  TEST(restored.totalUtxos() == 1);
  const VaultOutput* vo = restored.getOutput(100);
  TEST(vo != nullptr);
  if (vo) {
    TEST(vo->asset == AssetType::LP);
    TEST(vo->amount == 777);
  }
  TEST(restored.partitionBalance(VaultPartition::LP_RESERVE, AssetType::LP) == 777);
}

// A reorg that pops a vault UTXO must leave the older UTXOs in place.
void testVaultReorgKeepsOlderUtxos() {
  Crypto::Hash h{};
  VaultUtxoSet vault;
  vault.addUtxo(uint64_t(100) << 32 | 1, 1000, AssetType::HEAT,
                VaultPartition::CD_APY_POOL, h);
  vault.addUtxo(uint64_t(200) << 32 | 1, 1000, AssetType::HEAT,
                VaultPartition::CD_APY_POOL, h);

  vault.removeAboveIndex(uint64_t(200) << 32);
  TEST(vault.totalUtxos() == 1);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 1000);
}

// Adversarial: the cache is the only persisted copy of `spent` and `spentCount`.
void testVaultSpentSurvivesSerialize() {
  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(100, 777, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);
  vault.addUtxo(101, 500, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);
  vault.markSpent(101);
  TEST(vault.spentCount() == 1);

  CryptoNote::BinaryArray blob = CryptoNote::storeToBinary<VaultUtxoSet>(vault);

  VaultUtxoSet restored;
  CryptoNote::loadFromBinary<VaultUtxoSet>(restored, blob);

  TEST(restored.totalUtxos() == 2);
  TEST(restored.spentCount() == 1);
  const VaultOutput* spent = restored.getOutput(101);
  TEST(spent != nullptr && spent->spent);
  TEST(restored.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 777);

  // removeAboveIndex on a *spent* entry (the untested branch) must decrement
  // spentCount rather than underflow it.
  restored.removeAboveIndex(101);
  TEST(restored.totalUtxos() == 1);
  TEST(restored.spentCount() == 0);
}

// Regression (F2/R1): version-gated validation must key on the BLOCK's own
// majorVersion, resolved through the one consensus authority.
//
// Two bugs shared a root cause -- two helpers disagreed at an upgrade height:
// getBlockMajorVersionForHeight uses `height >` (consensus authority, enforced by
// checkBlockVersion), while inline checks used `height >= upgradeHeight(...)`. At
// exactly UPGRADE_HEIGHT_V11 that applied the v11 CD caps and v11 output rules to a
// block consensus versions as v10 and that settlement treats as v10.
//
// The previous version of this test was VACUOUS: it built a transaction whose only
// input was a BaseInput, which checkTransactionInputs rejects 268 lines before
// checkCommitmentSpendInput is reached, so it asserted nothing about the parameter.
// This version drives the real gate.
void testVersionGatesUseConsensusAuthority() {
  TestChain t("version_gates");
  TEST(t.ok);

  // The authority and the old inline comparison must disagree exactly at an upgrade
  // height. If they agree, the bug they caused is not observable and this test
  // proves nothing.
  const uint32_t atUpgrade = VaultCoreTestAccess::m_currency_upgrade_height_v11(t.chain);
  TEST(VaultCoreTestAccess::getBlockMajorVersionForHeightForTest(t.chain, atUpgrade)
       == BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::getBlockMajorVersionForHeightForTest(t.chain, atUpgrade + 1)
       == BLOCK_MAJOR_VERSION_11);

  // check_tx_outputs is the function that carried the off-by-one. Its v11 gate is
  // the commitment-term whitelist: a block at the upgrade height is v10 and must be
  // judged by v10 rules, so an arbitrary term that v10 accepts must still be
  // accepted there, while the same tx at upgrade+1 (v11) is refused.
  Transaction tx{};
  tx.inputs.push_back(BaseInput{0});
  // Term 0xDEADBEEF is in no recognized class: it is neither 0, HEAT_TERM, DIGM_TERM,
  // a pool/LP/swap marker, nor within [depositMinTerm, depositMaxTerm]. Only the
  // v11 whitelist rejects it.
  tx.outputs.push_back(legacyCommitmentOut(1, 0xDEADBEEFu));
  Transaction v11Tx = tx;
  v11Tx.outputs = {commitmentOut(1, 0xDEADBEEFu)};

  // v10 at the upgrade height: the v11 term whitelist must NOT apply.
  TEST(VaultCoreTestAccess::txOutputsValid(t.chain, tx, atUpgrade, BLOCK_MAJOR_VERSION_10));
  // v11 one block later: it must apply.
  TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, v11Tx, atUpgrade + 1, BLOCK_MAJOR_VERSION_11));

  // Passing 0 (the mempool/template convention) must resolve to the same version as
  // the height-derived lookup -- not height+1, which was the original defect.
  const uint8_t derived = VaultCoreTestAccess::derivedVersion(t.chain, atUpgrade);
  TEST(derived == BLOCK_MAJOR_VERSION_10);
}

// Regression (R2): the two block-version helpers must not disagree.
//
// Blockchain::getBlockMajorVersionForHeight uses `height > upgradeHeight(...)` and is
// what checkBlockVersion enforces. Currency::blockMajorVersionAtHeight used `>=`, so at
// exactly an upgrade height consensus said "old version" and Currency said "new
// version". Consumers included getTransactionFee -- a consensus fee path -- which was
// benign only because minimumFee() happens to be flat across v10/v11/v12.
void testVersionHelpersAgree() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();

  const uint32_t v11Height = currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(v11Height != static_cast<uint32_t>(-1));

  // The upgrade height itself is still the PREVIOUS version, by consensus convention.
  // This is the assertion that fails if either helper regresses to `>=`.
  TEST(currency.blockMajorVersionAtHeight(v11Height) < BLOCK_MAJOR_VERSION_11);
  TEST(currency.blockMajorVersionAtHeight(v11Height + 1) == BLOCK_MAJOR_VERSION_11);

  // Same at the v12 boundary.
  const uint32_t v12Height = currency.upgradeHeight(BLOCK_MAJOR_VERSION_12);
  TEST(v12Height != static_cast<uint32_t>(-1));
  TEST(currency.blockMajorVersionAtHeight(v12Height) < BLOCK_MAJOR_VERSION_12);
  TEST(currency.blockMajorVersionAtHeight(v12Height + 1) == BLOCK_MAJOR_VERSION_12);

  // The function is monotonic across the boundary -- never goes backwards.
  for (uint32_t h = v11Height - 2; h <= v11Height + 2; ++h) {
    TEST(currency.blockMajorVersionAtHeight(h) <= currency.blockMajorVersionAtHeight(h + 1));
  }
}

// Vault hardening: allBalances() sums unspent UTXO amounts into per-partition
// balances; the adds must saturate rather than wrap at UINT64_MAX.
void testVaultAllBalancesSaturate() {
  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(100, std::numeric_limits<uint64_t>::max(), AssetType::HEAT,
                VaultPartition::CD_APY_POOL, h);
  vault.addUtxo(101, 1, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);

  VaultBalance b = vault.allBalances();
  TEST(b.heatCdFeePool == std::numeric_limits<uint64_t>::max());
}

// Vault hardening: equal-amount UTXO selection must be deterministic — ties
// resolve by global index, not unordered-map iteration order.
void testVaultSelectUtxosDeterministicTies() {
  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(200, 5, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);
  vault.addUtxo(100, 5, AssetType::HEAT, VaultPartition::CD_APY_POOL, h);

  auto sel = vault.selectUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 5);
  TEST(!sel.empty());
  TEST(sel.size() == 1);
  TEST(sel[0].globalOutputIndex == 100);
}

// The Hearth tests below drive the production per-block path
// (processOrderbookForBlock) on a v11 height past the 144-block bootstrap.
namespace {

uint32_t enterHearthAuctionPhase(TestChain& t) {
  uint32_t height = VaultCoreTestAccess::m_currency_upgrade_height_v11(t.chain);
  for (int i = 0; i < 400 && t.chain.isOrderbookInBootstrap(); ++i) {
    VaultCoreTestAccess::runOrderbookBlock(t.chain, height++);
  }
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height++);
  return height;
}

Crypto::Hash hearthOrderId(uint8_t tag) {
  Crypto::Hash h{};
  h.data[0] = 0x5A;
  h.data[1] = tag;
  return h;
}

uint128_t poolProduct(const AmmPoolState& pool) {
  return (uint128_t)pool.reserveXfg * pool.reserveHeat;
}

// HEAT that the block created (positive) or destroyed (negative) across every
// ledger a fill can touch: pool reserves, limit escrow, proceeds, CD accumulator.
int64_t heatCreatedByBlock(const AmmPoolState& before, const AmmPoolState& after,
                           uint64_t proceedsBefore, uint64_t proceedsAfter) {
  return (int64_t)(after.reserveHeat - before.reserveHeat) +
         (int64_t)(after.pendingHeat - before.pendingHeat) +
         (int64_t)(proceedsAfter - proceedsBefore) +
         (int64_t)(after.cdHearthFeeAccumulator - before.cdHearthFeeAccumulator);
}

int64_t xfgCreatedByBlock(const AmmPoolState& before, const AmmPoolState& after,
                          uint64_t proceedsBefore, uint64_t proceedsAfter) {
  return (int64_t)(after.reserveXfg - before.reserveXfg) +
         (int64_t)(after.pendingXfg - before.pendingXfg) +
         (int64_t)(proceedsAfter - proceedsBefore);
}

const int64_t HEARTH_ROUNDING_DUST = 64;

} // namespace

// Regression (audit 2026-11-11 C2): a user sell smaller than the pool's bid
// band left the pool as the rationed side. The pool was then the taker: its
// fee and the user's maker rebate were paid by nobody, which created 1% of
// every such fill as HEAT.
void testHearthSellIntoPoolBandConservesHeat() {
  TestChain t("hearth_sell");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);
  TEST(!t.chain.isOrderbookInBootstrap());

  const Crypto::Hash id = hearthOrderId(1);
  VaultCoreTestAccess::addLimitDeposit(t.chain, id, 1, 50 * parameters::COIN,
                                       parameters::ORDER_PRICE_TICK, height - 1);
  const AmmPoolState before = t.chain.getAmmPool();
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  const AmmPoolState after = t.chain.getAmmPool();

  TEST(VaultCoreTestAccess::escrowLeft(t.chain, id) == 0);
  const int64_t heatCreated = heatCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsHeat(t.chain, id));
  const int64_t xfgCreated = xfgCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsXfg(t.chain, id));
  TEST(heatCreated <= 0 && heatCreated >= -HEARTH_ROUNDING_DUST);
  TEST(xfgCreated == 0);
  TEST(poolProduct(after) >= poolProduct(before));
}

void testHearthBuyFromPoolBandConservesHeat() {
  TestChain t("hearth_buy");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);

  const Crypto::Hash id = hearthOrderId(2);
  VaultCoreTestAccess::addLimitDeposit(t.chain, id, 0, 5 * parameters::COIN,
                                       parameters::COIN, height - 1);
  const AmmPoolState before = t.chain.getAmmPool();
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  const AmmPoolState after = t.chain.getAmmPool();

  TEST(VaultCoreTestAccess::proceedsXfg(t.chain, id) > 0);
  const int64_t heatCreated = heatCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsHeat(t.chain, id));
  const int64_t xfgCreated = xfgCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsXfg(t.chain, id));
  TEST(heatCreated <= 0 && heatCreated >= -HEARTH_ROUNDING_DUST);
  TEST(xfgCreated <= 0 && xfgCreated >= -HEARTH_ROUNDING_DUST);
  TEST(poolProduct(after) >= poolProduct(before));
}

// Regression (audit 2026-11-11 C1): the band quoted 10% of the reserves at
// prices inside ±0.42% of P_clear, so one sweep bought it ~10% better than
// the curve and lowered the product of the reserves. Every sweep size, on
// either side and over consecutive blocks, must leave the product no lower.
void testHearthBandSweepsNeverLowerK() {
  TestChain t("hearth_sweep");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);
  const uint64_t C = parameters::COIN;
  const uint64_t sellSizes[] = {1 * C, 37 * C, 400 * C, 900 * C, 3000 * C};
  const uint64_t buyBudgets[] = {1 * C, 9 * C, 60 * C, 140 * C, 400 * C};
  uint8_t tag = 10;
  bool kHeld = true, heatHeld = true;
  for (int round = 0; round < 5; ++round) {
    const Crypto::Hash sellId = hearthOrderId(tag++);
    const Crypto::Hash buyId = hearthOrderId(tag++);
    VaultCoreTestAccess::addLimitDeposit(t.chain, sellId, 1, sellSizes[round], parameters::ORDER_PRICE_TICK, height - 1);
    AmmPoolState before = t.chain.getAmmPool();
    VaultCoreTestAccess::runOrderbookBlock(t.chain, height++);
    AmmPoolState after = t.chain.getAmmPool();
    kHeld = kHeld && poolProduct(after) >= poolProduct(before);
    heatHeld = heatHeld && heatCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsHeat(t.chain, sellId)) <= 0;

    VaultCoreTestAccess::addLimitDeposit(t.chain, buyId, 0, buyBudgets[round], parameters::COIN, height - 1);
    before = t.chain.getAmmPool();
    VaultCoreTestAccess::runOrderbookBlock(t.chain, height++);
    after = t.chain.getAmmPool();
    kHeld = kHeld && poolProduct(after) >= poolProduct(before);
    heatHeld = heatHeld && heatCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsHeat(t.chain, buyId)) <= 0;
  }
  TEST(kHeld);
  TEST(heatHeld);
}

// Regression (audit 2026-11-11 C3): the auction's clearing price, bootstrap
// counters, depth band, volatility history and fill rollback records were
// process memory only. A node restarted from its cache re-entered bootstrap
// and stopped running auctions its peers ran. Restoring the cached state into
// a process holding start-up state must reproduce the next block exactly.
void testHearthOrderbookStateSurvivesRestart() {
  TestChain t("hearth_restart");
  TEST(t.ok);
  VaultCoreTestAccess::resetToStartup(t.chain);
  const std::vector<uint8_t> startupState = VaultCoreTestAccess::saveOrderbookState(t.chain);
  uint32_t height = enterHearthAuctionPhase(t);
  VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(40), 1, 20 * parameters::COIN,
                                       parameters::ORDER_PRICE_TICK, height - 1);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height++);

  const std::vector<uint8_t> cached = VaultCoreTestAccess::saveOrderbookState(t.chain);
  TEST(cached != startupState);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  const std::vector<uint8_t> nextBlockState = VaultCoreTestAccess::saveOrderbookState(t.chain);

  VaultCoreTestAccess::loadOrderbookState(t.chain, startupState);
  TEST(t.chain.isOrderbookInBootstrap());
  VaultCoreTestAccess::loadOrderbookState(t.chain, cached);
  TEST(!t.chain.isOrderbookInBootstrap());
  TEST(VaultCoreTestAccess::saveOrderbookState(t.chain) == cached);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  TEST(VaultCoreTestAccess::saveOrderbookState(t.chain) == nextBlockState);
}

// Audit 2026-11-11 H2: the mint price was the mean of 8 end-of-block spots, so
// a few blocks of pushed price set what a mint paid. It is now the lower of
// the 8-block and the epoch median.
void testHearthOracleResistsShortPump() {
  TestChain t("hearth_oracle");
  TEST(t.ok);
  const uint64_t P = parameters::COIN / 8;
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, 10) == 0);
  VaultCoreTestAccess::recordSpots(t.chain, 0, epoch, P);
  VaultCoreTestAccess::recordSpots(t.chain, epoch, 8, 2 * P);
  TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, epoch + 8) == P);
  VaultCoreTestAccess::recordSpots(t.chain, epoch + 8, 8, P / 2);
  TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, epoch + 16) == P / 2);
  TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, epoch + 8) == P);
}

// Audit 2026-11-11 H2: mint size had no bound; one block may now mint at most
// HEARTH_MINT_MAX_BPS_PER_BLOCK of the pool's HEAT reserve.
void testHearthMintCapPerBlock() {
  TestChain t("hearth_mintcap");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, 0, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  std::vector<uint8_t> mint;
  addHeatMintAuthToExtra(mint, 100 * C, 12 * C);
  const Transaction mintTx = settlementTx({101 * C}, {commitmentOut(12 * C, parameters::HEAT_TERM)}, mint);

  Blockchain::SettlementScratch scratch;
  scratch.mintCapHeatLeft = hearthMintCapHeat(pool.reserveHeat);
  TEST(scratch.mintCapHeatLeft == 80 * C);
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  int accepted = 0;
  for (int i = 0; i < 7; ++i) {
    if (t.chain.validateSettlement(mintTx, 100, scratch, flows, fee, err)) ++accepted;
  }
  TEST(accepted == 6);
  TEST(err.find("mint cap") != std::string::npos);

  // Audit 2026-11-11 L2: the minimum mint was enforced by wallets only.
  std::vector<uint8_t> dust;
  addHeatMintAuthToExtra(dust, 1 * C, parameters::HEAT_MINT_MIN_HEAT - 1);
  Blockchain::SettlementScratch dustScratch;
  TEST(!t.chain.validateSettlement(
      settlementTx({2 * C}, {commitmentOut(parameters::HEAT_MINT_MIN_HEAT - 1, parameters::HEAT_TERM)}, dust),
      100, dustScratch, flows, fee, err) && err.find("minimum") != std::string::npos);
  TEST(t.chain.blockMintCapHeat() == 80 * C);
}

// Audit 2026-11-11 H3: AuntPoLHearth deposits at the pool ratio, so pairing while
// the pool is pushed off the oracle price sells the protocol's legs to the
// pusher. The epoch skips the pairing and the legs carry over.
void testAuntPolHearthSkipsPushedPool() {
  TestChain t("auntpol_pushed");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  const uint64_t xfgBefore = pool.reserveXfg, heatBefore = pool.reserveHeat;
  VaultCoreTestAccess::setAuntPolHearthLegs(t.chain, 80 * C, 12 * C);
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  const uint32_t h = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  VaultCoreTestAccess::recordSpots(t.chain, 0, h, 2 * ammGetSpotPrice(xfgBefore, heatBefore));
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, h));
  TEST(t.chain.getProtocolLpShares() == 0);
  TEST(pool.reserveXfg == xfgBefore && pool.reserveHeat == heatBefore);
  TEST(t.chain.getAuntPolHearthPendingXfg() == 80 * C);
}

// Audit 2026-11-11 H2: the backstop cap was 5× auction volume, so crossing
// one's own orders lifted it without bound. It is now at most 5% of the XFG
// reserve per block whatever the auction did.
void testHearthBackstopBoundedByReserves() {
  TestChain t("hearth_backstop");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);
  const AmmPoolState before = t.chain.getAmmPool();
  VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(60), 1, 3000 * parameters::COIN,
                                       parameters::ORDER_PRICE_TICK, height - 1);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  const AmmPoolState after = t.chain.getAmmPool();
  const uint64_t bidBandXfg = before.reserveXfg / 9 + parameters::COIN;
  const uint64_t backstopBound = (before.reserveXfg + bidBandXfg) * parameters::HEARTH_BACKSTOP_MAX_BPS / 10000;
  TEST(after.reserveXfg - before.reserveXfg <= bidBandXfg + backstopBound);
  TEST(VaultCoreTestAccess::escrowLeft(t.chain, hearthOrderId(60)) > 0);
}

// Audit 2026-11-11 H4: deposits had no minimum, no required expiry and no
// per-block cap, and every one is scanned every block forever.
void testLimitDepositBounds() {
  TestChain t("limit_bounds");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t height = 5000;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  uint8_t next = 0;
  auto deposit = [&](uint64_t amount, uint32_t expiration, Blockchain::SettlementScratch& scratch) {
    Crypto::Hash orderId{};
    orderId.data[0] = 0x6B;
    orderId.data[1] = next++;
    std::vector<uint8_t> extra;
    addLimitDepositToExtra(extra, 1, amount, 10 * parameters::ORDER_PRICE_TICK, expiration, orderId, Crypto::Hash{});
    return t.chain.validateSettlement(
        settlementTx({amount + C}, {commitmentOut(amount, parameters::DEPOSIT_TERM_POOL_XFG)}, extra),
        height, scratch, flows, fee, err);
  };
  Blockchain::SettlementScratch scratch;
  TEST(deposit(C, height + 100, scratch));
  TEST(!deposit(C - 1, height + 100, scratch) && err.find("minimum") != std::string::npos);
  TEST(!deposit(C, 0, scratch) && err.find("expiry") != std::string::npos);
  TEST(!deposit(C, height, scratch));
  TEST(!deposit(C, height + parameters::LIMIT_ORDER_MAX_TTL_BLOCKS + 1, scratch));
  TEST(deposit(C, height + parameters::LIMIT_ORDER_MAX_TTL_BLOCKS, scratch));

  Blockchain::SettlementScratch full;
  int accepted = 0;
  for (uint32_t i = 0; i <= parameters::LIMIT_DEPOSITS_MAX_PER_BLOCK; ++i) {
    if (deposit(C, height + 100, full)) ++accepted;
  }
  TEST(accepted == static_cast<int>(parameters::LIMIT_DEPOSITS_MAX_PER_BLOCK));
  TEST(err.find("cap") != std::string::npos);
}

// Audit 2026-11-11 H4: withdrawn deposits left the scanned set never. They are
// pruned past the rollback window, and a pop of the pruning block restores them.
void testWithdrawnDepositsPrunedAndRestored() {
  TestChain t("limit_prune");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);
  const Crypto::Hash oldId = hearthOrderId(70), recentId = hearthOrderId(71);
  VaultCoreTestAccess::addLimitDeposit(t.chain, oldId, 1, parameters::COIN, parameters::ORDER_PRICE_TICK, height - 1);
  VaultCoreTestAccess::addLimitDeposit(t.chain, recentId, 1, parameters::COIN, parameters::ORDER_PRICE_TICK, height - 1);
  VaultCoreTestAccess::markWithdrawn(t.chain, oldId, height - 1001);
  VaultCoreTestAccess::markWithdrawn(t.chain, recentId, height - 999);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  TEST(!VaultCoreTestAccess::hasLimitDeposit(t.chain, oldId));
  TEST(VaultCoreTestAccess::hasLimitDeposit(t.chain, recentId));
  TEST(VaultCoreTestAccess::limitOrderIndexMatchesDeposits(t.chain));
  VaultCoreTestAccess::popOrderbookBlock(t.chain, height);
  TEST(VaultCoreTestAccess::hasLimitDeposit(t.chain, oldId));
  TEST(VaultCoreTestAccess::limitOrderIndexMatchesDeposits(t.chain));
}

// Expired orders nobody withdraws stayed in the set every block walked, so
// the per-block cost grew with abandoned orders. Each block now walks only
// resting orders (neither withdrawn nor expired) and, for pruning, withdrawn
// ones; every deposit, stop, withdraw, expiry and their reversals keep both
// lists equal to what the deposits themselves say.
void testRestingOrderListFollowsEveryChange() {
  TestChain t("limit_resting");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t height = enterHearthAuctionPhase(t);
  Crypto::PublicKey walletSpendPublic;
  Crypto::SecretKey walletSpendSecret;
  Crypto::generate_keys(walletSpendPublic, walletSpendSecret);
  const Crypto::Hash orderId = hearthOrderId(130);
  LimitOrderKeys keys = deriveLimitOrderKeys(walletSpendSecret, orderId);
  auto indexed = [&] { return VaultCoreTestAccess::limitOrderIndexMatchesDeposits(t.chain); };
  auto spendingOwnKeyImage = [](Transaction tx, uint8_t tag) {
    boost::get<KeyInput>(tx.inputs[0]).keyImage.data[0] = tag;
    return tx;
  };

  std::vector<uint8_t> depositExtra;
  addLimitDepositToExtra(depositExtra, 1, 5 * C, parameters::ORDER_PRICE_TICK, height + 5, orderId, keys.addressHash);
  auto deposit = VaultCoreTestAccess::blockWith(
      spendingOwnKeyImage(settlementTx({6 * C}, {commitmentOut(5 * C, parameters::DEPOSIT_TERM_POOL_XFG)}, depositExtra), 1),
      height, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, deposit));
  TEST(VaultCoreTestAccess::isResting(t.chain, orderId) && indexed());

  Crypto::Signature stopProof;
  Crypto::generate_signature(getLimitCancelAuthHash(orderId, keys.addressHash), keys.spendPublicKey,
                             keys.spendSecretKey, stopProof);
  std::vector<uint8_t> stopExtra;
  addOrderCancelToExtra(stopExtra, orderId, keys.spendPublicKey, keys.viewPublicKey, stopProof);
  auto stop = VaultCoreTestAccess::blockWith(spendingOwnKeyImage(settlementTx({2 * C}, {keyOut(1 * C)}, stopExtra), 2), height + 1,
                                             BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, stop));
  TEST(!VaultCoreTestAccess::isResting(t.chain, orderId) && indexed());
  TEST(VaultCoreTestAccess::escrowLeft(t.chain, orderId) == 5 * C);
  VaultCoreTestAccess::popTx(t.chain, stop);
  TEST(VaultCoreTestAccess::isResting(t.chain, orderId) && indexed());
  TEST(VaultCoreTestAccess::escrowLeft(t.chain, orderId) == 5 * C);

  const std::vector<TransactionOutput> payout = {keyOut(5 * C)};
  const Crypto::Hash outputsHash = getLimitWithdrawOutputHash(payout);
  Crypto::Signature withdrawProof;
  Crypto::generate_signature(getLimitWithdrawAuthHash(orderId, keys.addressHash, outputsHash), keys.spendPublicKey,
                             keys.spendSecretKey, withdrawProof);
  std::vector<uint8_t> withdrawExtra;
  addLimitWithdrawToExtra(withdrawExtra, orderId, keys.spendPublicKey, keys.viewPublicKey, outputsHash, withdrawProof);
  auto withdraw = VaultCoreTestAccess::blockWith(spendingOwnKeyImage(settlementTx({1 * C}, payout, withdrawExtra), 3), height + 1,
                                                 BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, withdraw));
  TEST(!VaultCoreTestAccess::isResting(t.chain, orderId) && indexed());
  VaultCoreTestAccess::popTx(t.chain, withdraw);
  TEST(VaultCoreTestAccess::isResting(t.chain, orderId) && indexed());

  VaultCoreTestAccess::runOrderbookBlock(t.chain, height + 5);
  TEST(!VaultCoreTestAccess::isResting(t.chain, orderId) && VaultCoreTestAccess::hasLimitDeposit(t.chain, orderId));
  TEST(indexed());
  VaultCoreTestAccess::reverseOrderFills(t.chain, height + 5);
  VaultCoreTestAccess::popOrderbookBlock(t.chain, height + 5);
  TEST(VaultCoreTestAccess::isResting(t.chain, orderId) && indexed());

  VaultCoreTestAccess::popTx(t.chain, deposit);
  TEST(!VaultCoreTestAccess::hasLimitDeposit(t.chain, orderId) && indexed());
  wipeLimitOrderSecret(keys);
}

// Every v11 HEAT output is HEAT_TERM, so a HEAT ring is all HEAT_TERM. Before
// v11 HEAT_TERM outputs are burns: they may never be spent or stand in a ring.
void testHeatRingsAfterHeatwave() {
  TestChain t("heat_rings", true);
  TEST(t.ok);
  const uint64_t amount = 7 * parameters::COIN;
  const uint32_t lastPreHeatwaveHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  KeyPair owned = generateKeyPair();
  KeyPair decoy = generateKeyPair();
  KeyPair burn = generateKeyPair();
  VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, parameters::HEAT_TERM, lastPreHeatwaveHeight + 1, owned.publicKey);
  VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, parameters::HEAT_TERM, lastPreHeatwaveHeight + 4, decoy.publicKey);
  VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, parameters::HEAT_TERM, lastPreHeatwaveHeight, burn.publicKey);
  const std::vector<Crypto::PublicKey> memberKeys = {owned.publicKey, decoy.publicKey, burn.publicKey};

  auto spendRing = [&](const std::vector<uint32_t>& members, size_t realPosition, const KeyPair& signer,
                       uint8_t blockMajorVersion) {
    TransactionInputCommitmentSpend input{};
    input.amount = amount;
    Crypto::generate_key_image(signer.publicKey, signer.secretKey, input.keyImage);
    std::vector<const Crypto::PublicKey*> ring;
    uint32_t previous = 0;
    for (uint32_t member : members) {
      input.outputIndexes.push_back(member - previous);
      previous = member;
      ring.push_back(&memberKeys[member]);
    }
    Crypto::Hash prefixHash{};
    prefixHash.data[0] = 0x48;
    std::vector<Crypto::Signature> signatures(ring.size());
    Crypto::generate_ring_signature(prefixHash, input.keyImage, ring, signer.secretKey, realPosition, signatures.data());
    return VaultCoreTestAccess::commitmentSpendValid(t.chain, input, prefixHash, signatures, blockMajorVersion);
  };

  TEST(spendRing({0, 1}, 0, owned, BLOCK_MAJOR_VERSION_11));
  TEST(spendRing({0}, 0, owned, BLOCK_MAJOR_VERSION_11));
  TEST(!spendRing({0, 1}, 0, owned, BLOCK_MAJOR_VERSION_10));
  TEST(!spendRing({0, 2}, 0, owned, BLOCK_MAJOR_VERSION_11));
  TEST(!spendRing({2}, 0, burn, BLOCK_MAJOR_VERSION_11));
  TEST(!spendRing({2}, 0, burn, BLOCK_MAJOR_VERSION_10));
}

// Marker terms are not block counts. Read as one, LP shares and swap-receive XFG
// never matured, so neither could ever be spent. DIGM is disabled from v11.
void testMarkerTermRingsAfterHeatwave() {
  TestChain t("marker_rings", true);
  TEST(t.ok);
  const uint32_t firstHeatwaveHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  auto spendsAlone = [&](uint32_t term, uint64_t amount, uint8_t blockMajorVersion) {
    const KeyPair owner = generateKeyPair();
    VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, term, firstHeatwaveHeight, owner.publicKey);
    TransactionInputCommitmentSpend input{};
    input.amount = amount;
    input.outputIndexes = {0};
    Crypto::generate_key_image(owner.publicKey, owner.secretKey, input.keyImage);
    const std::vector<const Crypto::PublicKey*> ring = {&owner.publicKey};
    Crypto::Hash prefixHash{};
    prefixHash.data[0] = 0x4D;
    std::vector<Crypto::Signature> signatures(1);
    Crypto::generate_ring_signature(prefixHash, input.keyImage, ring, owner.secretKey, 0, signatures.data());
    return VaultCoreTestAccess::commitmentSpendValid(t.chain, input, prefixHash, signatures, blockMajorVersion);
  };
  TEST(spendsAlone(parameters::DEPOSIT_TERM_LP, 21 * parameters::COIN, BLOCK_MAJOR_VERSION_11));
  TEST(spendsAlone(parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG, 22 * parameters::COIN, BLOCK_MAJOR_VERSION_11));
  TEST(!spendsAlone(parameters::DIGM_TERM, 23 * parameters::COIN, BLOCK_MAJOR_VERSION_11));
  TEST(!spendsAlone(parameters::DEPOSIT_TERM_LP, 24 * parameters::COIN, BLOCK_MAJOR_VERSION_10));
  TEST(!spendsAlone(10, 25 * parameters::COIN, BLOCK_MAJOR_VERSION_11));
}

Crypto::SecretKey publicPoolCommitScalar() {
  static const char SEED[] = "fuego.hearth.pool.commit.key.v1";
  Crypto::Hash seedHash;
  Crypto::cn_fast_hash(SEED, sizeof(SEED) - 1, seedHash);
  Crypto::SecretKey scalar;
  Crypto::hash_to_scalar(&seedHash, sizeof(seedHash), scalar);
  return scalar;
}

// A pool escrow marker is keyed by a scalar anyone can recompute from a public
// seed. CommitmentSpend refused it as a ring member; CommitmentTransfer did not,
// so any party could sign for the marker and release the pool's escrow.
void testPoolMarkerIsNoRingMemberForTransferOrSpend() {
  TestChain t("pool_marker_ring", true);
  TEST(t.ok);
  const uint32_t firstHeatwaveHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  const Crypto::SecretKey poolScalar = publicPoolCommitScalar();
  const Crypto::PublicKey poolKey = computePoolCommitKey();
  Crypto::PublicKey derivedPoolKey;
  Crypto::secret_key_to_public_key(poolScalar, derivedPoolKey);
  TEST(derivedPoolKey == poolKey);

  struct SignedRing {
    std::vector<uint32_t> relativeIndexes;
    Crypto::KeyImage keyImage;
    std::vector<Crypto::Signature> signatures;
    Crypto::Hash prefixHash;
  };
  auto addRingAndSign = [&](uint64_t amount, uint32_t term, const Crypto::PublicKey& signerKey,
                            const Crypto::SecretKey& signerScalar) {
    const KeyPair decoy = generateKeyPair();
    const std::vector<Crypto::PublicKey> keys = {decoy.publicKey, signerKey};
    for (const auto& key : keys) {
      VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, term, firstHeatwaveHeight, key);
    }
    SignedRing ring{};
    ring.relativeIndexes = {0, 1};
    ring.prefixHash.data[0] = 0x5A;
    Crypto::generate_key_image(signerKey, signerScalar, ring.keyImage);
    const std::vector<const Crypto::PublicKey*> keyPointers = {&keys[0], &keys[1]};
    ring.signatures.resize(keys.size());
    Crypto::generate_ring_signature(ring.prefixHash, ring.keyImage, keyPointers, signerScalar, 1, ring.signatures.data());
    return ring;
  };
  auto transferInput = [](uint64_t amount, const SignedRing& ring) {
    TransactionInputCommitmentTransfer input{};
    input.amount = amount;
    input.outputIndexes = ring.relativeIndexes;
    input.keyImage = ring.keyImage;
    input.newTerm = 5;
    return input;
  };
  auto spendInput = [](uint64_t amount, const SignedRing& ring) {
    TransactionInputCommitmentSpend input{};
    input.amount = amount;
    input.outputIndexes = ring.relativeIndexes;
    input.keyImage = ring.keyImage;
    return input;
  };

  const uint64_t ownedAmount = 31 * parameters::COIN;
  const KeyPair owner = generateKeyPair();
  const SignedRing owned = addRingAndSign(ownedAmount, parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG, owner.publicKey, owner.secretKey);
  TEST(VaultCoreTestAccess::commitmentTransferValid(t.chain, transferInput(ownedAmount, owned), owned.prefixHash,
                                                    owned.signatures, BLOCK_MAJOR_VERSION_11));
  TEST(VaultCoreTestAccess::commitmentSpendValid(t.chain, spendInput(ownedAmount, owned), owned.prefixHash,
                                                 owned.signatures, BLOCK_MAJOR_VERSION_11));

  uint64_t amount = 32 * parameters::COIN;
  for (uint32_t poolTerm : {parameters::DEPOSIT_TERM_POOL_XFG, parameters::DEPOSIT_TERM_POOL_HEAT}) {
    const SignedRing pool = addRingAndSign(amount, poolTerm, poolKey, poolScalar);
    TEST(!VaultCoreTestAccess::commitmentTransferValid(t.chain, transferInput(amount, pool), pool.prefixHash,
                                                       pool.signatures, BLOCK_MAJOR_VERSION_11));
    TEST(!VaultCoreTestAccess::commitmentSpendValid(t.chain, spendInput(amount, pool), pool.prefixHash,
                                                    pool.signatures, BLOCK_MAJOR_VERSION_11));

    Transaction tx{};
    tx.version = TRANSACTION_VERSION_2;
    tx.inputs.push_back(transferInput(amount, pool));
    KeyOutput payout;
    payout.key = generateKeyPair().publicKey;
    tx.outputs.push_back(TransactionOutput{amount - parameters::MINIMUM_FEE_V2, payout});
    const Crypto::Hash prefixHash = getObjectHash(*static_cast<const TransactionPrefix*>(&tx));
    const Crypto::PublicKey decoyKey = VaultCoreTestAccess::commitmentRingMembers(t.chain, amount).front().commitKey;
    const std::vector<Crypto::PublicKey> keys = {decoyKey, poolKey};
    const std::vector<const Crypto::PublicKey*> keyPointers = {&keys[0], &keys[1]};
    tx.signatures.emplace_back(keys.size());
    Crypto::generate_ring_signature(prefixHash, pool.keyImage, keyPointers, poolScalar, 1, tx.signatures[0].data());
    TEST(!VaultCoreTestAccess::inputsValidAt(t.chain, tx, BLOCK_MAJOR_VERSION_11));
    amount += parameters::COIN;
  }
}

// The node hands out only members a ring may hold: never a pool reserve, a
// slashed or immature output, or a pre-v11 burn; with a note term, every output of its asset; with
// a CD term, only that term.
void testNodeDecoysAreRingValid() {
  TestChain t("node_decoys", true);
  TEST(t.ok);
  const uint64_t amount = 11 * parameters::COIN;
  const uint32_t firstHeatwaveHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  const Crypto::PublicKey anyKey = generateKeyPair().publicKey;
  auto add = [&](uint32_t term, uint32_t height) {
    VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, term, height, anyKey);
  };
  add(parameters::HEAT_TERM, firstHeatwaveHeight);                  // 0 HEAT
  add(parameters::HEAT_TERM, firstHeatwaveHeight + 2);              // 1 HEAT
  add(parameters::HEAT_TERM, firstHeatwaveHeight - 1);              // 2 pre-v11 burn
  add(parameters::DEPOSIT_TERM_POOL_XFG, firstHeatwaveHeight);      // 3 pool reserve
  add(parameters::DEPOSIT_TERM_POOL_HEAT, firstHeatwaveHeight);     // 4 pool reserve
  add(parameters::HEAT_TERM, firstHeatwaveHeight + 3);              // 5 slashed
  VaultCoreTestAccess::markLastRingMemberSlashed(t.chain, amount);
  add(10, firstHeatwaveHeight);                                      // 6 immature CD
  add(1, 0);                                                         // 7 matured term-1 commitment
  add(parameters::DEPOSIT_TERM_LP, firstHeatwaveHeight);            // 8 LP shares
  add(parameters::DIGM_TERM, firstHeatwaveHeight);                  // 9 disabled DIGM

  TEST((VaultCoreTestAccess::nodeDecoyIndexes(t.chain, amount, parameters::HEAT_TERM) == std::vector<uint32_t>{0, 1, 7}));
  TEST((VaultCoreTestAccess::nodeDecoyIndexes(t.chain, amount, 1) == std::vector<uint32_t>{7}));
  TEST((VaultCoreTestAccess::nodeDecoyIndexes(t.chain, amount, parameters::DEPOSIT_TERM_LP) == std::vector<uint32_t>{8}));
  TEST((VaultCoreTestAccess::nodeDecoyIndexes(t.chain, amount, 0) == std::vector<uint32_t>{0, 1, 7, 8}));
}

// LP remove pays what the remover declares, capped by what the shares
// withdraw now. HEAT balances exactly, so a payout fixed at inclusion matched a
// prebuilt transaction only if no block had moved the reserves.
void testLpRemovePaysTheDeclaredAmounts() {
  TestChain t("lp_remove", true);
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  const uint64_t shares = pool.totalLpShares / 1000;
  uint64_t formulaXfg = 0, formulaHeat = 0;
  ammGetWithdrawalAmounts(shares, pool.totalLpShares, pool.reserveXfg, pool.reserveHeat, formulaXfg, formulaHeat);
  TEST(formulaXfg > 2 && formulaHeat > 2);
  VaultCoreTestAccess::addCommitmentRingMember(t.chain, shares, parameters::DEPOSIT_TERM_LP,
                                               t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1,
                                               generateKeyPair().publicKey);
  auto remove = [&](uint64_t declaredXfg, uint64_t declaredHeat, std::string& err) {
    std::vector<uint8_t> extra;
    addLpRemoveAuthToExtra(extra, shares, declaredXfg, declaredHeat);
    std::vector<uint64_t> xfgNotes, heatNotes;
    const uint64_t unpaidXfg = splitIntoNotes(AssetType::XFG, declaredXfg, xfgNotes);
    splitIntoNotes(AssetType::HEAT, declaredHeat, heatNotes);
    std::vector<TransactionOutput> outputs;
    for (uint64_t note : xfgNotes) outputs.push_back(keyOut(note));
    for (uint64_t note : heatNotes) outputs.push_back(commitmentOut(note, parameters::HEAT_TERM));
    Transaction tx = settlementTx({C}, outputs, extra);
    TransactionInputCommitmentSpend lpIn{};
    lpIn.amount = shares;
    lpIn.outputIndexes = {0};
    tx.inputs.push_back(lpIn);
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    return t.chain.validateSettlement(tx, 100, scratch, flows, fee, err) && fee == C + unpaidXfg;
  };
  // From v11 the payout is notes and the declared amounts are what the wallet
  // pays: the formula rounded down to notes, the remainder staying in the pool.
  const uint64_t payableXfg = roundDownToSmallestNote(AssetType::XFG, formulaXfg);
  const uint64_t payableHeat = roundDownToSmallestNote(AssetType::HEAT, formulaHeat);
  const uint64_t xfgStep = smallestNote(AssetType::XFG);
  const uint64_t heatStep = smallestNote(AssetType::HEAT);
  TEST(payableXfg > xfgStep && payableHeat > heatStep);
  std::string err;
  TEST(remove(payableXfg, payableHeat, err));
  TEST(remove(payableXfg - xfgStep, payableHeat - heatStep, err));
  TEST(!remove(payableXfg, payableHeat + heatStep, err) && err.find("exceeds") != std::string::npos);
  TEST(!remove(payableXfg + xfgStep, payableHeat, err) && err.find("exceeds") != std::string::npos);
}

// The stateless output check judges CD terms by the network's range: testnet
// CDs are a few blocks long, which the mainnet range refused before consensus
// ever saw them.
// The market-sell tag was written as fixed 8-byte values while consensus reads
// varints, so any writer or re-serialization (the F8 janus seal re-serializes a
// transaction's extra) produced a tag that parsed to other amounts.
void testMarketSellAuthRoundTrips() {
  const uint64_t xfgToSell = 123456789012ULL;
  const uint64_t minHeatReceive = 987654321ULL;
  std::vector<uint8_t> extra;
  TEST(addMarketSellAuthToExtra(extra, xfgToSell, minHeatReceive));
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields));
  TEST(fields.size() == 1 && fields[0].type() == typeid(TransactionExtraMarketSellAuth));
  const auto& auth = boost::get<TransactionExtraMarketSellAuth>(fields[0]);
  TEST(auth.xfgToSell == xfgToSell && auth.minHeatReceive == minHeatReceive);
  std::vector<uint8_t> rewritten;
  TEST(writeTransactionExtra(rewritten, fields));
  TEST(rewritten == extra);
}

void testOutputCheckUsesTheNetworkTermRange() {
  Logging::LoggerGroup nullLog;
  Currency testnet = CurrencyBuilder(nullLog).testnet(true).currency();
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  TransactionOutputNote cd{};
  cd.key = generateKeyPair().publicKey;
  cd.term = testnet.depositMinTerm();
  TransactionOutput out;
  out.amount = parameters::COIN;
  out.target = cd;
  tx.outputs.push_back(out);
  std::string err;
  TEST(check_outs_valid(tx, &err, testnet.depositMinTerm(), testnet.depositMaxTerm()));
  TEST(!check_outs_valid(tx, &err) && err.find("invalid term") != std::string::npos);
}

// A restart must keep the commitment-output index: every HEAT ring resolves
// its members through it.
void testCommitmentOutputsSurviveRestart() {
  const uint64_t amount = 13 * parameters::COIN;
  const Crypto::PublicKey memberKey = generateKeyPair().publicKey;
  std::filesystem::path dir;
  {
    TestChain before("commitment_restart", true);
    TEST(before.ok);
    before.keepDirectory = true;
    dir = before.dir;
    VaultCoreTestAccess::addCommitmentRingMember(before.chain, amount, parameters::HEAT_TERM, 40, memberKey);
    TEST(before.chain.deinit());
  }
  {
    struct ReopenedNode {
      Logging::LoggerGroup log;
      Currency currency;
      RealTimeProvider timeProvider;
      tx_memory_pool pool;
      Blockchain chain;
      ReopenedNode()
          : currency(CurrencyBuilder(log).testnet(true).currency()),
            pool(currency, chain, timeProvider, log),
            chain(currency, pool, log, false, false) {}
    } restarted;
    TEST(restarted.chain.init(dir.string(), true));
    const auto members = VaultCoreTestAccess::commitmentRingMembers(restarted.chain, amount);
    TEST(members.size() == 1 && members.front().commitKey == memberKey && members.front().term == parameters::HEAT_TERM);
    restarted.chain.deinit();
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// A commitment spend records its key image once. The connect path used to
// look the key image up after recording it, so every HEAT, CD and LP spend
// failed to connect and any block holding one was rejected.
void testCommitmentSpendConnectsOnce() {
  TestChain t("commitment_connect", true);
  TEST(t.ok);
  const uint32_t height = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  auto spending = [&](uint8_t keyImageTag, uint64_t amount) {
    Transaction tx = settlementTx({}, {}, {});
    TransactionInputCommitmentSpend heatIn{};
    heatIn.amount = amount;
    heatIn.outputIndexes = {0};
    heatIn.keyImage.data[0] = keyImageTag;
    tx.inputs.push_back(heatIn);
    return tx;
  };
  auto first = VaultCoreTestAccess::blockWith(spending(1, parameters::COIN), height, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, first));
  auto replay = VaultCoreTestAccess::blockWith(spending(1, 2 * parameters::COIN), height, BLOCK_MAJOR_VERSION_11);
  TEST(!VaultCoreTestAccess::pushTx(t.chain, replay));
}

// Replay from genesis must not see deposits from heights it has not reached
// yet: a deposit left in memory would rest in, and fill at, earlier auctions.
void testRebuildCacheForgetsUnreplayedDeposits() {
  TestChain t("limit_rebuild");
  TEST(t.ok);
  const Crypto::Hash orderId = hearthOrderId(140);
  const uint32_t height = enterHearthAuctionPhase(t);
  VaultCoreTestAccess::addLimitDeposit(t.chain, orderId, 1, 20 * parameters::COIN,
                                       parameters::ORDER_PRICE_TICK, height);
  TEST(VaultCoreTestAccess::isResting(t.chain, orderId));
  VaultCoreTestAccess::resetToStartup(t.chain);
  TEST(!VaultCoreTestAccess::hasLimitDeposit(t.chain, orderId));
  TEST(!VaultCoreTestAccess::isResting(t.chain, orderId));
  TEST(VaultCoreTestAccess::limitOrderIndexMatchesDeposits(t.chain));
}

// Audit 2026-11-11 H5: every order from one wallet carried the same
// addressHash, and a withdraw published the wallet's spend and view keys.
// Orders now use one-time keys derived from the wallet spend secret.
void testLimitOrderKeysUnlinkable() {
  TestChain t("limit_keys");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  Crypto::PublicKey walletSpendPublic, otherSpendPublic;
  Crypto::SecretKey walletSpendSecret, otherSpendSecret;
  Crypto::generate_keys(walletSpendPublic, walletSpendSecret);
  Crypto::generate_keys(otherSpendPublic, otherSpendSecret);

  const Crypto::Hash orderA = hearthOrderId(80), orderB = hearthOrderId(81);
  const LimitOrderKeys keysA = deriveLimitOrderKeys(walletSpendSecret, orderA);
  const LimitOrderKeys keysB = deriveLimitOrderKeys(walletSpendSecret, orderB);
  TEST(memcmp(keysA.addressHash.data, keysB.addressHash.data, sizeof(keysA.addressHash.data)) != 0);
  TEST(memcmp(keysA.spendPublicKey.data, walletSpendPublic.data, sizeof(walletSpendPublic.data)) != 0);
  TEST(isOwnLimitOrder(walletSpendSecret, orderA, keysA.addressHash));
  TEST(!isOwnLimitOrder(otherSpendSecret, orderA, keysA.addressHash));
  TEST(!isOwnLimitOrder(walletSpendSecret, orderB, keysA.addressHash));
  const LimitOrderKeys again = deriveLimitOrderKeys(walletSpendSecret, orderA);
  TEST(memcmp(again.addressHash.data, keysA.addressHash.data, sizeof(again.addressHash.data)) == 0);

  VaultCoreTestAccess::addLimitDeposit(t.chain, orderA, 1, 5 * C, parameters::ORDER_PRICE_TICK, 1, &keysA.addressHash);
  auto withdrawSignedBy = [&](const Crypto::PublicKey& spendPublic, const Crypto::SecretKey& spendSecret,
                              const Crypto::PublicKey& viewPublic) {
    const std::vector<TransactionOutput> outputs{keyOut(5 * C)};
    const Crypto::Hash outputsHash = getLimitWithdrawOutputHash(outputs);
    Crypto::Signature proof;
    Crypto::generate_signature(getLimitWithdrawAuthHash(orderA, keysA.addressHash, outputsHash),
                               spendPublic, spendSecret, proof);
    std::vector<uint8_t> extra;
    addLimitWithdrawToExtra(extra, orderA, spendPublic, viewPublic, outputsHash, proof);
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    std::string err;
    return t.chain.validateSettlement(settlementTx({C}, outputs, extra), 100, scratch, flows, fee, err);
  };
  TEST(withdrawSignedBy(keysA.spendPublicKey, keysA.spendSecretKey, keysA.viewPublicKey));
  TEST(!withdrawSignedBy(walletSpendPublic, walletSpendSecret, keysA.viewPublicKey));
}

// Audit 2026-11-11 M3: the epoch added the whole CD fee accumulator to the
// HEAT supply, though most of it was HEAT taken from escrow or reserves. Only
// the part valued from XFG fees is new HEAT.
void testHeatSupplyCountsOnlyXfgValuedFees() {
  TestChain t("heat_supply");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, height - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(90), 0, 400 * parameters::COIN,
                                       parameters::COIN, height - 1);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  const uint64_t accumulator = t.chain.getAmmPool().cdHearthFeeAccumulator;
  const uint64_t fromXfg = VaultCoreTestAccess::cdFeeHeatFromXfg(t.chain);
  TEST(fromXfg > 0 && accumulator > fromXfg);

  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t boundary = (height / epoch + 1) * epoch;
  const uint64_t supplyBefore = t.chain.getHeatSupply();
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, boundary));
  TEST(t.chain.getHeatSupply() - supplyBefore == fromXfg);
  TEST(t.chain.getAmmPool().cdHearthFeeAccumulator == 0);
  TEST(VaultCoreTestAccess::cdFeeHeatFromXfg(t.chain) == 0);
}

// Audit 2026-11-11 M2: auction settlement skipped a fill whose escrow or
// reserve could not cover it while its counterparty's fill still applied —
// value moved one way. The auction now settles whole or not at all.
void testAuctionSettlesWholeOrNotAtAll() {
  TestChain t("auction_whole");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const Crypto::Hash ask = hearthOrderId(100);
  VaultCoreTestAccess::addLimitDeposit(t.chain, ask, 1, 10 * C, parameters::ORDER_PRICE_TICK, 1);
  VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(102), 1, 10 * C, parameters::ORDER_PRICE_TICK, 1);
  auto result = [&](const Crypto::Hash& userId, uint64_t userXfg, uint64_t poolHeat) {
    AuctionResult r;
    r.crossed = true;
    r.matchedVolume = userXfg;
    r.hasTaker = true;
    r.takerIsBid = false;
    Crypto::Hash poolId{};
    poolId.data[0] = POOL_ORDER_ID_PREFIX;
    r.fills.push_back({userId, 1, userXfg, poolHeat, 0, 0});
    r.fills.push_back({poolId, 0, userXfg, poolHeat, 0, 0});
    return r;
  };
  const uint64_t poolHeat = t.chain.getAmmPool().reserveHeat;
  TEST(VaultCoreTestAccess::auctionFillsSettle(t.chain, result(ask, 10 * C, 1 * C)));
  TEST(!VaultCoreTestAccess::auctionFillsSettle(t.chain, result(ask, 10 * C + 1, 1 * C)));
  TEST(!VaultCoreTestAccess::auctionFillsSettle(t.chain, result(hearthOrderId(101), 1 * C, 1 * C)));
  TEST(!VaultCoreTestAccess::auctionFillsSettle(t.chain, result(ask, 10 * C, poolHeat + 1)));
}

// Audit 2026-11-11 M4: a withdraw must match the order's balances exactly, so a
// fill between signing and inclusion invalidated it and an order trading every
// block could not be cancelled. A signed cancel now stops the order first.
void testLimitOrderCancelTag() {
  TestChain t("limit_cancel");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  Crypto::PublicKey walletSpendPublic;
  Crypto::SecretKey walletSpendSecret;
  Crypto::generate_keys(walletSpendPublic, walletSpendSecret);
  const Crypto::Hash orderId = hearthOrderId(110);
  const LimitOrderKeys keys = deriveLimitOrderKeys(walletSpendSecret, orderId);
  VaultCoreTestAccess::addLimitDeposit(t.chain, orderId, 1, 5 * C, parameters::ORDER_PRICE_TICK, 1, &keys.addressHash);

  auto cancelSignedBy = [&](const Crypto::PublicKey& spendPublic, const Crypto::SecretKey& spendSecret,
                            Blockchain::SettlementScratch& scratch, std::string& err) {
    Crypto::Signature proof;
    Crypto::generate_signature(getLimitCancelAuthHash(orderId, keys.addressHash), spendPublic, spendSecret, proof);
    std::vector<uint8_t> extra;
    addOrderCancelToExtra(extra, orderId, spendPublic, keys.viewPublicKey, proof);
    AssetFlows flows;
    uint64_t fee = 0;
    return t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(1 * C)}, extra), 100, scratch, flows, fee, err) &&
           fee == 1 * C;
  };
  std::string err;
  Blockchain::SettlementScratch scratch;
  TEST(cancelSignedBy(keys.spendPublicKey, keys.spendSecretKey, scratch, err));
  TEST(!cancelSignedBy(keys.spendPublicKey, keys.spendSecretKey, scratch, err) && err.find("this block") != std::string::npos);
  Blockchain::SettlementScratch other;
  TEST(!cancelSignedBy(walletSpendPublic, walletSpendSecret, other, err) && err.find("ownership") != std::string::npos);

  std::vector<uint8_t> extra;
  TEST(addOrderCancelToExtra(extra, orderId, keys.spendPublicKey, keys.viewPublicKey, Crypto::Signature{}));
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields) && fields.size() == 1 &&
       fields[0].type() == typeid(TransactionExtraOrderCancel));

  VaultCoreTestAccess::markExpired(t.chain, orderId);
  Blockchain::SettlementScratch afterStop;
  TEST(!cancelSignedBy(keys.spendPublicKey, keys.spendSecretKey, afterStop, err) && err.find("stopped") != std::string::npos);
}

// Owner decision 2026-11-12: the CD creation fee is consensus-enforced, scales
// with the term (0.25% at 6 epochs to 1% at 72) on the HEAT's value at the
// mint price, is paid in XFG and is withheld from the miner for AuntPoL.
void testCdCreationFeeWithheldForAuntPolHearth() {
  TestChain t("cd_fee");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  const uint64_t price = ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat);
  VaultCoreTestAccess::recordSpots(t.chain, 0, 16, price);
  VaultCoreTestAccess::addHeatRingMember(t.chain, 100 * C);
  const uint64_t epochBlocks = VaultCoreTestAccess::epochDuration(t.chain);

  auto createCd = [&](uint64_t xfgIn, uint32_t epochs, uint64_t declaredFee, uint64_t& fee, std::string& err) {
    std::vector<uint8_t> extra;
    if (declaredFee > 0) addCdCreationFeeToExtra(extra, declaredFee);
    Transaction tx = settlementTx({xfgIn}, {commitmentOut(100 * C, static_cast<uint32_t>(epochs * epochBlocks))}, extra);
    TransactionInputCommitmentSpend heatIn{};
    heatIn.amount = 100 * C;
    heatIn.outputIndexes = {0};
    tx.inputs.push_back(heatIn);
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    return t.chain.validateSettlement(tx, 100, scratch, flows, fee, err);
  };
  uint64_t fee = 0;
  std::string err;
  // 100 HEAT at 0.125 HEAT/XFG is 800 XFG of value: 0.25% → 2 XFG, 1% → 8 XFG.
  // The declared fee goes whole to AuntPoL; only the surplus beyond it is the
  // miner's network fee.
  TEST(createCd(3 * C, 6, 2 * C, fee, err) && fee == 1 * C);
  TEST(createCd(4 * C, 6, 3 * C, fee, err) && fee == 1 * C);
  TEST(!createCd(3 * C, 6, 2 * C - 1, fee, err) && err.find("below the required") != std::string::npos);
  TEST(!createCd(3 * C, 6, 0, fee, err));
  TEST(!createCd(2 * C, 6, 3 * C, fee, err) && err.find("does not cover") != std::string::npos);
  TEST(createCd(9 * C, 72, 8 * C, fee, err) && fee == 1 * C);
  TEST(!createCd(9 * C, 72, 8 * C - 1, fee, err));

  std::vector<uint8_t> strayFee;
  addCdCreationFeeToExtra(strayFee, 1 * C);
  Blockchain::SettlementScratch scratch;
  AssetFlows flows;
  TEST(!t.chain.validateSettlement(settlementTx({3 * C}, {keyOut(1 * C)}, strayFee), 100, scratch, flows, fee, err) &&
       err.find("without a CD output") != std::string::npos);
}

// Audit 2026-11-11 M6: the Hearth price fields in a block were outside the
// block hash, so any relaying peer could rewrite them. From v11 the block
// hashing blob carries a 32-byte hash of the Hearth state the parent block
// left, so the block id and the merge-mining aux hash (proof of work) commit
// to it.
void testHearthStateCommittedByProofOfWork() {
  TestChain t("hearth_commit");
  TEST(t.ok);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, 0, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  const HearthState state = t.chain.currentHearthState();
  TEST(state.reserveXfg == pool.reserveXfg && state.reserveHeat == pool.reserveHeat);
  TEST(state.mintPrice == t.chain.getRollingTwap());
  TEST(state.hearthstoneCents == parameters::FCI_HEARTHSTONE_INITIAL_CENTS);

  Block block = boost::value_initialized<Block>();
  block.majorVersion = BLOCK_MAJOR_VERSION_11;
  block.parentBlock.majorVersion = BLOCK_MAJOR_VERSION_1;
  block.parentBlock.transactionCount = 1;
  TransactionExtraMergeMiningTag mmTag = boost::value_initialized<TransactionExtraMergeMiningTag>();
  TEST(appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, mmTag));
  block.hearthState = state;
  block.hearthState.mintPrice = parameters::COIN / 8;
  Crypto::Hash id{};
  TEST(get_block_hash(block, id));
  Crypto::Hash aux{};
  TEST(get_aux_block_header_hash(block, aux));
  Block tampered = block;
  tampered.hearthState.mintPrice += 1;
  Crypto::Hash tamperedAux{};
  TEST(get_aux_block_header_hash(tampered, tamperedAux));
  Crypto::Hash tamperedId{};
  TEST(get_block_hash(tampered, tamperedId) && tamperedId != id);
  TEST(tamperedAux != aux);

  Block v10 = block;
  v10.majorVersion = BLOCK_MAJOR_VERSION_10;
  Block v10Tampered = v10;
  v10Tampered.hearthState.mintPrice += 1;
  TEST(get_block_hash(v10) == get_block_hash(v10Tampered));

  BinaryArray blob;
  TEST(toBinaryArray(block, blob));
  Block decoded;
  TEST(fromBinaryArray(decoded, blob));
  TEST(decoded.hearthState == block.hearthState && get_block_hash(decoded) == id);
}

Crypto::Hash aliasOwnerKeyHash(const AccountBase& owner) {
  const AccountPublicAddress& address = owner.getAccountKeys().address;
  uint8_t preimage[64];
  memcpy(preimage, &address.spendPublicKey, 32);
  memcpy(preimage + 32, &address.viewPublicKey, 32);
  return Crypto::cn_fast_hash(preimage, sizeof(preimage));
}

// A registration owned by a real account, one per owner name, so its owner
// hash is the hash of its owner address as consensus requires from v11.
TransactionExtraAliasRegistration registrationOwnedBy(const std::string& alias, const std::string& ownerName,
                                                      uint8_t aliasType) {
  static std::map<std::string, AccountBase> owners;
  static Logging::LoggerGroup quiet;
  static const Currency mainnet = CurrencyBuilder(quiet).currency();
  auto owner = owners.find(ownerName);
  if (owner == owners.end()) {
    owner = owners.emplace(ownerName, AccountBase()).first;
    owner->second.generate();
  }
  TransactionExtraAliasRegistration registration;
  registration.alias = alias;
  registration.aliasHash = Crypto::cn_fast_hash(alias.data(), alias.size());
  registration.ownerAddress = mainnet.accountAddressAsString(owner->second.getAccountKeys().address);
  registration.addressHash = aliasOwnerKeyHash(owner->second);
  registration.aliasType = aliasType;
  return registration;
}

// The first bootstrapBlocks() v11 blocks (testnet 72, mainnet 144) clear at the
// pool ratio and the call auction starts at the next block, whatever chain ran
// before in the process. The first v11 block is upgradeHeight + 1. The live
// count used the mainnet length on testnet and carried over between chains.
void testOrderbookBootstrapEndsAtTheNetworksHeight() {
  for (const bool testnet : {true, false}) {
    TestChain t(testnet ? "bootstrap_testnet" : "bootstrap_mainnet", testnet);
    TEST(t.ok);
    TEST(t.chain.isOrderbookInBootstrap());
    TEST(t.currency.bootstrapBlocks() == (testnet ? TESTNET_BOOTSTRAP_BLOCKS : BOOTSTRAP_BLOCKS));
    const uint32_t firstV11Block = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
    TEST(t.currency.blockMajorVersionAtHeight(firstV11Block) == BLOCK_MAJOR_VERSION_11);
    TEST(t.currency.blockMajorVersionAtHeight(firstV11Block - 1) < BLOCK_MAJOR_VERSION_11);
    uint32_t bootstrapBlocksSeen = 0;
    uint32_t height = firstV11Block;
    while (VaultCoreTestAccess::orderbookInBootstrapAfter(t.chain, height)) {
      ++bootstrapBlocksSeen;
      TEST(t.chain.orderbookBootstrapBlocksRemaining() == t.currency.bootstrapBlocks() - bootstrapBlocksSeen);
      ++height;
    }
    TEST(t.chain.orderbookBootstrapBlocksRemaining() == 0);
    TEST(bootstrapBlocksSeen == t.currency.bootstrapBlocks());
    TEST(height == firstV11Block + t.currency.bootstrapBlocks());
  }
  TestChain fresh("bootstrap_fresh", true);
  TEST(fresh.ok);
  TEST(fresh.chain.isOrderbookInBootstrap());
}

uint32_t firstAliasHeight(const TestChain& t) {
  return t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_12) + 1;
}

// Owner decision 2026-11-12: the re-mint burn (TX_EXTRA_REMINT_BURN) is its
// own burn type with its own counter, apart from HEAT, the PWR and the Eternal
// Flame. Any transaction may burn; an alias registration pays its fee with one,
// so no alias transaction carries an output to the dev wallet and the counter
// does not count aliases. Reserved aliases pay none.
void testAliasRegistrationFeeBurned() {
  TestChain t("remint_burn");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  auto settle = [&](bool withAlias, uint8_t aliasType, uint64_t burn, uint64_t xfgIn, uint64_t& fee, std::string& err) {
    std::vector<uint8_t> extra;
    if (withAlias) {
      addAliasToExtra(extra, registrationOwnedBy("abcdefgh", "owner-address", aliasType));
    }
    if (burn > 0) addRemintBurnToExtra(extra, burn);
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    return t.chain.validateSettlement(settlementTx({xfgIn}, {keyOut(3 * C / 10), keyOut(C / 10), keyOut(C / 10)}, extra), firstAliasHeight(t), scratch, flows, fee, err);
  };
  uint64_t fee = 0;
  std::string err;
  // An alias registration pays its fee with a re-mint burn; only the surplus
  // beyond the burn is the miner's fee.
  TEST(settle(true, 1, C, 2 * C, fee, err) && fee == C / 2);
  TEST(!settle(true, 1, 0, 2 * C, fee, err) && err.find("registration fee") != std::string::npos);
  TEST(!settle(true, 1, C / 2, 2 * C, fee, err) && err.find("registration fee") != std::string::npos);
  TEST(!settle(true, 1, C, C + C / 4, fee, err) && err.find("does not cover") != std::string::npos);
  // A type-0 (reserved) registration never registers, so it may not settle.
  TEST(!settle(true, 0, 0, 2 * C, fee, err) && err.find("not a regular alias") != std::string::npos);
  // The burn is a type of its own: a transaction with no alias may burn too,
  // so the counter does not count aliases.
  TEST(settle(false, 0, C, 2 * C, fee, err) && fee == C / 2);
  std::vector<uint8_t> twice;
  addRemintBurnToExtra(twice, C);
  addRemintBurnToExtra(twice, C);
  Blockchain::SettlementScratch scratch;
  AssetFlows flows;
  TEST(!t.chain.validateSettlement(settlementTx({3 * C}, {keyOut(C / 10)}, twice), 100, scratch, flows, fee, err) &&
       err.find("twice") != std::string::npos);

  // The alias tag parses, and parsing resumes after it: a public key placed
  // after the registration is still found. The parser used to rescan the
  // whole extra and never consume the payload, so any alias transaction failed
  // to parse and its registration (and its tx key) were never seen.
  TransactionExtraAliasRegistration reg;
  reg.alias = "abcdefgh";
  reg.ownerAddress = "owner-address";
  reg.aliasType = 1;
  std::vector<uint8_t> extra;
  TEST(addAliasToExtra(extra, reg));
  KeyPair txKey = generateKeyPair();
  TEST(addTransactionPublicKeyToExtra(extra, txKey.publicKey));
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields) && fields.size() == 2);
  TEST(fields.size() == 2 && fields[0].type() == typeid(TransactionExtraAliasRegistration) &&
       boost::get<TransactionExtraAliasRegistration>(fields[0]).alias == "abcdefgh");
  TEST(getTransactionPublicKeyFromExtra(extra) == txKey.publicKey);

  std::vector<uint8_t> oversized{TX_EXTRA_ALIAS, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
  TEST(!parseTransactionExtra(oversized, fields));
}

namespace {

KeyInput freshKeyInput(uint64_t amount) {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  KeyInput in{};
  in.amount = amount;
  in.outputIndexes = {0};
  Crypto::generate_key_image(pub, sec, in.keyImage);
  return in;
}

Transaction auntPolTx(uint64_t xfgIn, const std::vector<TransactionOutput>& outputs, const std::vector<uint8_t>& extra) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  tx.inputs.push_back(freshKeyInput(xfgIn));
  tx.outputs = outputs;
  tx.extra = extra;
  tx.signatures.assign(1, std::vector<Crypto::Signature>(1));
  return tx;
}

} // namespace

// The AuntPoL ledgers are credited in pushTransaction and debited in
// popTransaction; validateSettlement only bounds them. These drive the
// production push and pop, so a reorg over any of these transactions must put
// the legs back exactly.
void testAuntPolHearthCdCreationFeePushPop() {
  TestChain t("auntpol_cd_pushpop");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t epochBlocks = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  std::vector<uint8_t> extra;
  addCdCreationFeeToExtra(extra, 3 * C);
  auto block = VaultCoreTestAccess::blockWith(
      auntPolTx(4 * C, {commitmentOut(100 * C, 6 * epochBlocks)}, extra), 100, BLOCK_MAJOR_VERSION_12);
  const uint64_t xfgLegBefore = t.chain.getAuntPolHearthPendingXfg();
  TEST(VaultCoreTestAccess::pushTx(t.chain, block));
  TEST(t.chain.getAuntPolHearthPendingXfg() == xfgLegBefore + 3 * C);
  VaultCoreTestAccess::popTx(t.chain, block);
  TEST(t.chain.getAuntPolHearthPendingXfg() == xfgLegBefore);
}

// v11: the mint premium funds both legs (withheld XFG + the HEAT it buys) and
// the burn tally excludes the withheld XFG. v12: only the HEAT leg; the whole
// declared burn is counted. Pop restores both legs.
void testAuntPolHearthMintPremiumPushPop() {
  const uint64_t C = parameters::COIN;
  for (uint8_t version : {BLOCK_MAJOR_VERSION_11, BLOCK_MAJOR_VERSION_12}) {
    TestChain t(version == BLOCK_MAJOR_VERSION_11 ? "auntpol_mint_v11" : "auntpol_mint_v12");
    TEST(t.ok);
    const auto& pool = t.chain.getAmmPool();
    const uint64_t price = ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat);
    VaultCoreTestAccess::recordSpots(t.chain, 0, 16, price);
    std::vector<uint8_t> extra;
    addHeatMintAuthToExtra(extra, 100 * C, 12 * C);
    auto block = VaultCoreTestAccess::blockWith(
        auntPolTx(101 * C, {commitmentOut(12 * C, parameters::HEAT_TERM)}, extra), 100, version);

    const uint64_t xfgLegBefore = t.chain.getAuntPolHearthPendingXfg();
    const uint64_t heatLegBefore = t.chain.getAuntPolHearthHeatReserve();
    const uint64_t burnedBefore = t.chain.getTotalBurnedXfg();
    const uint64_t premiumHeat = static_cast<uint64_t>(((uint128_t)(1 * C) * price) / C);
    TEST(VaultCoreTestAccess::pushTx(t.chain, block));
    VaultCoreTestAccess::bankBlock(t.chain, block);
    TEST(t.chain.getAuntPolHearthHeatReserve() == heatLegBefore + premiumHeat);
    if (version == BLOCK_MAJOR_VERSION_11) {
      TEST(t.chain.getAuntPolHearthPendingXfg() == xfgLegBefore + 1 * C);
      TEST(t.chain.getTotalBurnedXfg() == burnedBefore + 99 * C);
    } else {
      TEST(t.chain.getAuntPolHearthPendingXfg() == xfgLegBefore);
      TEST(t.chain.getTotalBurnedXfg() == burnedBefore + 100 * C);
    }
    VaultCoreTestAccess::popTx(t.chain, block);
    TEST(t.chain.getAuntPolHearthPendingXfg() == xfgLegBefore);
    TEST(t.chain.getAuntPolHearthHeatReserve() == heatLegBefore);
  }
}


namespace {

std::vector<uint8_t> auntPolFeeExtra(uint64_t amount, uint8_t bindingByte) {
  Crypto::Hash binding{};
  memset(binding.data, bindingByte, sizeof(binding.data));
  std::vector<uint8_t> extra;
  addAuntPolFeeToExtra(extra, amount, binding);
  return extra;
}

} // namespace

// TX_EXTRA_AUNTPOL_FEE (0x1D): wire form, v11 rules, one per transaction, a
// positive amount, and the amount withheld from the miner's fee.
void testAuntPolFeeTagRules() {
  TestChain t("auntpol_fee_rules");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;

  Crypto::Hash binding{};
  memset(binding.data, 0x5A, sizeof(binding.data));
  std::vector<uint8_t> wire;
  TEST(addAuntPolFeeToExtra(wire, 0x0102030405060708ULL, binding));
  TEST(wire.size() == 1 + 8 + 32 && wire[0] == TX_EXTRA_AUNTPOL_FEE && wire[0] == 0x1D);
  TEST(wire[1] == 0x08 && wire[8] == 0x01);
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(wire, fields) && fields.size() == 1);
  TEST(fields.size() == 1 && fields[0].type() == typeid(TransactionExtraAuntPolFee));
  if (fields.size() == 1 && fields[0].type() == typeid(TransactionExtraAuntPolFee)) {
    const auto& parsed = boost::get<TransactionExtraAuntPolFee>(fields[0]);
    TEST(parsed.amount == 0x0102030405060708ULL && parsed.binding == binding);
  }
  std::vector<uint8_t> rewritten;
  TEST(writeTransactionExtra(rewritten, fields) && rewritten == wire);

  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto settle = [&](uint64_t xfgIn, uint64_t xfgOut, const std::vector<uint8_t>& extra) {
    Blockchain::SettlementScratch scratch;
    return t.chain.validateSettlement(settlementTx({xfgIn}, {keyOut(xfgOut)}, extra), 1, scratch, flows, fee, err);
  };

  // Accepted at v11; the amount is not the miner's fee.
  TEST(settle(10 * C, 7 * C, auntPolFeeExtra(2 * C, 1)) && fee == 1 * C);
  // Exactly covered: nothing is left for the miner, and that is allowed here.
  TEST(settle(10 * C, 8 * C, auntPolFeeExtra(2 * C, 1)) && fee == 0);
  // outputs + fee + amount above inputs.
  TEST(!settle(10 * C, 9 * C, auntPolFeeExtra(2 * C, 1)) && err.find("does not cover") != std::string::npos);
  // One atom short of the amount.
  TEST(!settle(10 * C, 8 * C + 1, auntPolFeeExtra(2 * C, 1)) && err.find("does not cover") != std::string::npos);
  // Zero amount.
  TEST(!settle(10 * C, 7 * C, auntPolFeeExtra(0, 1)) && err.find("zero") != std::string::npos);
  // Two tags in one transaction.
  std::vector<uint8_t> twice = auntPolFeeExtra(1 * C, 1);
  const std::vector<uint8_t> second = auntPolFeeExtra(1 * C, 2);
  twice.insert(twice.end(), second.begin(), second.end());
  TEST(!settle(10 * C, 7 * C, twice) && err.find("twice") != std::string::npos);
  // Overflow of the 64-bit amount against the input total is refused, not wrapped.
  TEST(!settle(10 * C, 7 * C, auntPolFeeExtra(UINT64_MAX, 1)));
  // An XFG fund beside the fee tag is still refused: XFG reaches the protocol through the fee tag alone.
  std::vector<uint8_t> withFund;
  addAuntPolFundToExtra(withFund, 0, 3 * C);
  const std::vector<uint8_t> tag = auntPolFeeExtra(2 * C, 3);
  withFund.insert(withFund.end(), tag.begin(), tag.end());
  TEST(!settle(10 * C, 4 * C, withFund) && err.find("HEAT only") != std::string::npos);

  // Before v11 the pool relays no AuntPoL fee, like any other settlement tag.
  uint64_t legacyFee = 0;
  const Transaction tagged = settlementTx({10 * C}, {keyOut(7 * C)}, auntPolFeeExtra(2 * C, 1));
  TEST(!t.chain.checkTransactionSettlement(tagged, legacyFee));
  TEST(carriesHeatwaveTag(tagged));
  TEST(t.chain.checkTransactionSettlement(settlementTx({10 * C}, {keyOut(7 * C)}, {}), legacyFee) && legacyFee == 3 * C);

  // The coinbase carries none.
  Block coinbase{};
  coinbase.majorVersion = BLOCK_MAJOR_VERSION_11;
  coinbase.minorVersion = BLOCK_MINOR_VERSION_1;
  coinbase.timestamp = 1;
  coinbase.baseTransaction.inputs.push_back(BaseInput{1});
  coinbase.baseTransaction.unlockTime = 1 + VaultCoreTestAccess::coinbaseUnlockWindow(t.chain);
  coinbase.baseTransaction.outputs.push_back(keyOut(50 * C));
  TEST(VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbase, 1));
  coinbase.baseTransaction.extra = auntPolFeeExtra(1 * C, 4);
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbase, 1));
}

// The miner's fee excludes the AuntPoL amount: a coinbase that claims it is
// refused, one that claims only the surplus is accepted.
void testAuntPolFeeIsNotMinerFee() {
  TestChain t("auntpol_fee_miner");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  Blockchain::SettlementScratch scratch;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  TEST(t.chain.validateSettlement(settlementTx({10 * C}, {keyOut(7 * C)}, auntPolFeeExtra(2 * C, 1)),
                                  1, scratch, flows, fee, err));
  TEST(fee == 1 * C);

  AccountPublicAddress miner;
  KeyPair minerSpend = generateKeyPair(), minerView = generateKeyPair();
  miner.spendPublicKey = minerSpend.publicKey;
  miner.viewPublicKey = minerView.publicKey;
  const uint64_t generated = t.chain.getCoinsInCirculation();
  // Past every checkpoint, where the reward is checked against the fee.
  const uint32_t height = 5000000;
  const uint8_t version = t.currency.blockMajorVersionAtHeight(height);
  auto coinbasePaying = [&](uint64_t fees) {
    Block b = boost::value_initialized<Block>();
    b.majorVersion = version;
    TEST(t.currency.constructMinerTx(version, height, 0, generated, 0, fees, miner, b.baseTransaction));
    return b;
  };
  TEST(VaultCoreTestAccess::coinbaseValid(t.chain, coinbasePaying(fee), height, generated, fee));
  TEST(!VaultCoreTestAccess::coinbaseValid(t.chain, coinbasePaying(fee + 2 * C), height, generated, fee));
}

namespace {

struct FeeBuyLedgers {
  uint64_t reserveXfg;
  uint64_t reserveHeat;
  uint64_t cdYieldHeat;
  uint64_t bonusVaultHeat;
  uint64_t carry;
  uint64_t heatSupply;
  uint64_t eternalFlame;
  uint64_t totalBurned;
  uint64_t pwr;
};

FeeBuyLedgers feeBuyLedgers(const Blockchain& chain) {
  return {chain.getAmmPool().reserveXfg,
          chain.getAmmPool().reserveHeat,
          chain.getVault().partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT),
          chain.getVault().partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT),
          chain.getAuntPolFeeCarryXfg(),
          chain.getHeatSupply(),
          chain.getBurnedXfgAmount(),
          chain.getTotalBurnedXfg(),
          chain.getPwrBurnedXfgPendingHeat()};
}

// The first epoch boundary after the call auction starts.
uint32_t afterBootstrapEpochHeight(const Blockchain& chain) {
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(chain));
  const uint32_t auctionStart = VaultCoreTestAccess::callAuctionStart(chain);
  return (auctionStart / epoch + 1) * epoch;
}

} // namespace

// Connect adds the block's AuntPoL fees to the epoch counter, pop takes them
// away, and the counter survives the saved cache. At the epoch close the
// existing v11 split routes them 80/20 into CD_APY_POOL and BONUS_VAULT.
void testAuntPolFeeEpochCounter() {
  TestChain t("auntpol_fee_counter", true);
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t closeHeight = afterBootstrapEpochHeight(t.chain);

  auto blockPaying = [&](uint32_t height, const std::vector<uint64_t>& amounts, uint8_t version) {
    auto block = VaultCoreTestAccess::emptyBlock();
    block.bl.majorVersion = version;
    block.height = height;
    block.transactions.resize(1 + amounts.size());
    for (size_t i = 0; i < amounts.size(); ++i) {
      block.transactions[1 + i].tx = auntPolTx(10 * C + amounts[i], {keyOut(9 * C)}, auntPolFeeExtra(amounts[i], static_cast<uint8_t>(i)));
    }
    return block;
  };

  auto v11Block = blockPaying(5, {2 * C, 3 * C}, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::auntPolFeesInBlock(t.chain, v11Block) == 5 * C);
  auto v10Block = blockPaying(5, {2 * C, 3 * C}, BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::auntPolFeesInBlock(t.chain, v10Block) == 0);

  // Connect: the counter is exactly what the block's transactions declare.
  TEST(t.chain.getCurrentEpochAuntPolFees() == 0);
  Block header{};
  header.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, header, 5, VaultCoreTestAccess::auntPolFeesInBlock(t.chain, v11Block)));
  TEST(t.chain.getCurrentEpochAuntPolFees() == 5 * C);
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, header, 6, 1 * C));
  TEST(t.chain.getCurrentEpochAuntPolFees() == 6 * C);

  // Replay produces the same value: a second chain fed the same blocks agrees.
  TestChain replayed("auntpol_fee_counter_replay");
  TEST(replayed.ok);
  TEST(VaultCoreTestAccess::runEpochWork(replayed.chain, header, 5, VaultCoreTestAccess::auntPolFeesInBlock(replayed.chain, v11Block)));
  TEST(VaultCoreTestAccess::runEpochWork(replayed.chain, header, 6, 1 * C));
  TEST(replayed.chain.getCurrentEpochAuntPolFees() == t.chain.getCurrentEpochAuntPolFees());

  // Epoch close at the boundary: AuntPoL buys HEAT on the curve with the fees,
  // 80% to CD yield and 20% to the Bonus Vault, counter reset, the boundary
  // block's own fees counted into the next epoch.
  const auto& pool = t.chain.getAmmPool();
  const uint64_t price = ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat);
  VaultCoreTestAccess::recordSpots(t.chain, 0, 16, price);
  const FeeBuyLedgers before = feeBuyLedgers(t.chain);
  const uint64_t collectedBefore = VaultCoreTestAccess::totalAuntPolFeesCollected(t.chain);
  const uint64_t closing = t.chain.getCurrentEpochAuntPolFees();
  const uint64_t locked = 1000 * C;
  VaultCoreTestAccess::setHeatOnDeposit(t.chain, locked);
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, header, closeHeight, 2 * C));
  const uint64_t bought = ammGetOutputAmount(closing, before.reserveXfg, before.reserveHeat, 0);
  const FeeBuyLedgers after = feeBuyLedgers(t.chain);
  TEST(after.reserveXfg == before.reserveXfg + closing);
  TEST(after.reserveHeat == before.reserveHeat - bought);
  TEST((uint128_t)after.reserveXfg * after.reserveHeat >= (uint128_t)before.reserveXfg * before.reserveHeat);
  TEST(after.cdYieldHeat - before.cdYieldHeat == bought * 80 / 100);
  TEST(after.bonusVaultHeat - before.bonusVaultHeat == bought - bought * 80 / 100);
  TEST(after.carry == 0);
  const uint64_t epochNumber = closeHeight / VaultCoreTestAccess::epochDuration(t.chain);
  const auto rate = t.chain.getCommitmentIndex().getEpochFeeRateEntry(epochNumber - 1);
  TEST(rate.feesCollected == bought * 80 / 100 && rate.totalLocked == locked);
  TEST(rate.feeRate == static_cast<uint64_t>(((uint128_t)(bought * 80 / 100) * parameters::FEE_POOL_RATE_PRECISION) / locked));
  TEST(after.heatSupply == before.heatSupply);
  TEST(after.eternalFlame == before.eternalFlame);
  TEST(after.totalBurned == before.totalBurned);
  TEST(after.pwr == before.pwr);
  TEST(VaultCoreTestAccess::totalAuntPolFeesCollected(t.chain) - collectedBefore == closing);
  TEST(t.chain.getCurrentEpochAuntPolFees() == 2 * C);
}

namespace {

uint64_t oracleFloor(uint64_t oracle) {
  return oracle - static_cast<uint64_t>(((uint128_t)oracle * parameters::HEARTH_AUNTPOL_MAX_SPOT_DEVIATION_BPS) / 10000);
}

uint64_t spotAfterBuying(const AmmPoolState& pool, uint64_t xfgIn) {
  const uint64_t heatOut = ammGetOutputAmount(xfgIn, pool.reserveXfg, pool.reserveHeat, 0);
  return ammGetSpotPrice(pool.reserveXfg + xfgIn, pool.reserveHeat - heatOut);
}

Block v11Header() {
  Block header{};
  header.majorVersion = BLOCK_MAJOR_VERSION_11;
  return header;
}

bool closeEpochWithFees(Blockchain& chain, uint32_t height, uint64_t fees) {
  VaultCoreTestAccess::setEpochAuntPolFees(chain, fees);
  return VaultCoreTestAccess::runEpochWork(chain, v11Header(), height, 0);
}

bool boughtNothing(const FeeBuyLedgers& before, const FeeBuyLedgers& after) {
  return after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat &&
         after.cdYieldHeat == before.cdYieldHeat && after.bonusVaultHeat == before.bonusVaultHeat &&
         after.heatSupply == before.heatSupply && after.totalBurned == before.totalBurned;
}

} // namespace

// XFG the oracle band does not allow AuntPoL to spend carries to the next
// epoch. The largest in-band input is spent exactly (one atom more would leave
// the band), the rest carries, and a later epoch spends the carry once the
// oracle has followed the pool.
void testAuntPolFeeBuyBoundedByOracleBand() {
  const uint64_t C = parameters::COIN;
  TestChain t("auntpol_fee_band", true);
  TEST(t.ok);
  const uint32_t close = afterBootstrapEpochHeight(t.chain);
  const AmmPoolState start = t.chain.getAmmPool();
  const uint64_t oracle = ammGetSpotPrice(start.reserveXfg, start.reserveHeat);
  VaultCoreTestAccess::recordSpots(t.chain, 0, 16, oracle);

  const uint64_t fees = 1000 * C;
  TEST(closeEpochWithFees(t.chain, close, fees));
  const FeeBuyLedgers first = feeBuyLedgers(t.chain);
  const uint64_t spent = first.reserveXfg - start.reserveXfg;
  TEST(spent > 0 && spent < fees);
  TEST(first.carry == fees - spent);
  TEST(spotAfterBuying(start, spent) >= oracleFloor(oracle));
  TEST(spotAfterBuying(start, spent + 1) < oracleFloor(oracle));
  TEST(first.reserveHeat == start.reserveHeat - ammGetOutputAmount(spent, start.reserveXfg, start.reserveHeat, 0));
  TEST((uint128_t)first.reserveXfg * first.reserveHeat >= (uint128_t)start.reserveXfg * start.reserveHeat);

  const uint64_t followed = ammGetSpotPrice(first.reserveXfg, first.reserveHeat);
  VaultCoreTestAccess::recordSpots(t.chain, 16, 16, followed);
  TEST(closeEpochWithFees(t.chain, close + 10, 0));
  const FeeBuyLedgers second = feeBuyLedgers(t.chain);
  const uint64_t spentAgain = second.reserveXfg - first.reserveXfg;
  TEST(spentAgain > 0);
  TEST(second.carry == first.carry - spentAgain);
  TEST(second.heatSupply == first.heatSupply);
  TEST(second.totalBurned == first.totalBurned);
}

// Carry also holds while the call auction has not started, with an empty pool,
// with no oracle price yet, and while the pool sits outside the band.
void testAuntPolFeeBuyCarries() {
  const uint64_t C = parameters::COIN;
  {
    TestChain t("auntpol_fee_carry_bootstrap", true);
    TEST(t.ok);
    const uint64_t oracle = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
    VaultCoreTestAccess::recordSpots(t.chain, 0, 16, oracle);
    const uint32_t boundary = (VaultCoreTestAccess::callAuctionStart(t.chain) - 1) / 10 * 10;
    TEST(boundary > 0 && boundary < VaultCoreTestAccess::callAuctionStart(t.chain));
    const FeeBuyLedgers before = feeBuyLedgers(t.chain);
    TEST(closeEpochWithFees(t.chain, boundary, 3 * C));
    const FeeBuyLedgers after = feeBuyLedgers(t.chain);
    TEST(boughtNothing(before, after));
    TEST(after.carry == 3 * C);
    TEST(closeEpochWithFees(t.chain, afterBootstrapEpochHeight(t.chain), 2 * C));
    const FeeBuyLedgers spent = feeBuyLedgers(t.chain);
    TEST(spent.carry == 0);
    TEST(spent.reserveXfg == after.reserveXfg + 5 * C);
  }
  {
    TestChain t("auntpol_fee_carry_empty_pool", true);
    TEST(t.ok);
    const uint64_t oracle = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
    VaultCoreTestAccess::recordSpots(t.chain, 0, 16, oracle);
    VaultCoreTestAccess::emptyAmmPool(t.chain);
    const FeeBuyLedgers before = feeBuyLedgers(t.chain);
    TEST(closeEpochWithFees(t.chain, afterBootstrapEpochHeight(t.chain), 4 * C));
    const FeeBuyLedgers after = feeBuyLedgers(t.chain);
    TEST(boughtNothing(before, after));
    TEST(after.carry == 4 * C);
  }
  {
    TestChain t("auntpol_fee_carry_no_oracle", true);
    TEST(t.ok);
    const FeeBuyLedgers before = feeBuyLedgers(t.chain);
    TEST(closeEpochWithFees(t.chain, afterBootstrapEpochHeight(t.chain), 4 * C));
    const FeeBuyLedgers after = feeBuyLedgers(t.chain);
    TEST(boughtNothing(before, after));
    TEST(after.carry == 4 * C);
  }
  {
    TestChain t("auntpol_fee_carry_off_band", true);
    TEST(t.ok);
    const uint64_t spot = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
    VaultCoreTestAccess::recordSpots(t.chain, 0, 16, spot + spot / 20);
    const FeeBuyLedgers before = feeBuyLedgers(t.chain);
    TEST(closeEpochWithFees(t.chain, afterBootstrapEpochHeight(t.chain), 4 * C));
    const FeeBuyLedgers after = feeBuyLedgers(t.chain);
    TEST(boughtNothing(before, after));
    TEST(after.carry == 4 * C);
  }
  {
    TestChain t("auntpol_fee_pre_v11_replay", true);
    TEST(t.ok);
    const uint64_t spot = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
    VaultCoreTestAccess::recordSpots(t.chain, 0, 16, spot);
    Block v10{};
    v10.majorVersion = BLOCK_MAJOR_VERSION_10;
    VaultCoreTestAccess::setEpochAuntPolFees(t.chain, 4 * C);
    const FeeBuyLedgers before = feeBuyLedgers(t.chain);
    TEST(VaultCoreTestAccess::runEpochWork(t.chain, v10, afterBootstrapEpochHeight(t.chain), 0));
    const FeeBuyLedgers after = feeBuyLedgers(t.chain);
    TEST(after.carry == 0);
    TEST(after.heatSupply > before.heatSupply);
    TEST(after.bonusVaultHeat == before.bonusVaultHeat);
    TEST(after.reserveXfg == 80000800000 && after.reserveHeat == 10000100000);
    TEST(after.cdYieldHeat == 4250000 && after.heatSupply == 4250000 && after.totalBurned == 6400000);
  }
}

namespace {

// Reproduces the key image the retired vault keys used to give every vault
// UTXO: spend key from keccak(genesis hash || "xfgo_treasury_vault_v1"), output
// key the view key derived from it.
Crypto::KeyImage formerVaultKeyImage(const Crypto::Hash& genesisHash) {
  static const char seed[] = "xfgo_treasury_vault_v1";
  std::vector<uint8_t> input(genesisHash.data, genesisHash.data + sizeof(genesisHash.data));
  input.insert(input.end(), seed, seed + sizeof(seed) - 1);
  Crypto::Hash spendSeed;
  keccak(input.data(), static_cast<int>(input.size()), spendSeed.data, 32);
  Crypto::SecretKey spendKey;
  Crypto::hash_to_scalar(spendSeed.data, sizeof(spendSeed.data), reinterpret_cast<Crypto::EllipticCurveScalar&>(spendKey));
  Crypto::Hash viewSeed;
  keccak(spendKey.data, 32, viewSeed.data, 32);
  Crypto::SecretKey viewKey;
  Crypto::hash_to_scalar(viewSeed.data, sizeof(viewSeed.data), reinterpret_cast<Crypto::EllipticCurveScalar&>(viewKey));
  Crypto::PublicKey viewPub;
  Crypto::secret_key_to_public_key(viewKey, viewPub);
  Crypto::KeyImage keyImage;
  Crypto::generate_key_image(viewPub, spendKey, keyImage);
  return keyImage;
}

} // namespace

// The vault is a consensus ledger with no keys: a transaction naming what used
// to be the vault key image is an ordinary spend, accepted once and refused
// the second time like any other double spend.
void testFormerVaultKeyImageIsOrdinary() {
  TestChain t("auntpol_former_vault_key");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const Crypto::KeyImage keyImage = formerVaultKeyImage(t.currency.genesisBlockHash());
  Transaction tx = auntPolTx(10 * C, {keyOut(9 * C)}, {});
  boost::get<KeyInput>(tx.inputs[0]).keyImage = keyImage;
  auto block = VaultCoreTestAccess::blockWith(tx, 100, BLOCK_MAJOR_VERSION_11);
  TEST(!VaultCoreTestAccess::spentKeyImage(t.chain, keyImage));
  TEST(VaultCoreTestAccess::pushTx(t.chain, block));
  TEST(VaultCoreTestAccess::spentKeyImage(t.chain, keyImage));
  auto again = VaultCoreTestAccess::blockWith(tx, 101, BLOCK_MAJOR_VERSION_11);
  TEST(!VaultCoreTestAccess::pushTx(t.chain, again));
  VaultCoreTestAccess::popTx(t.chain, block);
  TEST(!VaultCoreTestAccess::spentKeyImage(t.chain, keyImage));
}

namespace {

struct FundLedgers {
  uint64_t pwr;
  uint64_t eternalFlame;
  uint64_t totalBurned;
  uint64_t heatReserve;
};

FundLedgers fundLedgers(const Blockchain& chain) {
  return {chain.getPwrBurnedXfgPendingHeat(), chain.getBurnedXfgAmount(), chain.getTotalBurnedXfg(),
          chain.getAuntPolHearthHeatReserve()};
}

std::vector<uint8_t> fundExtra(uint8_t asset, uint64_t amount) {
  std::vector<uint8_t> extra;
  addAuntPolFundToExtra(extra, asset, amount);
  return extra;
}

} // namespace

// From v11 the 0xFF fund carries HEAT only. A HEAT fund credits the AuntPoLHearth
// HEAT reserve and nothing else; popping it restores the reserve exactly. A v10
// block credits no tag at all.
void testFundHeatCreditsReserveOnlyAndPopsExactly() {
  const uint64_t C = parameters::COIN;
  TestChain t("fund_heat_only");
  TEST(t.ok);

  const FundLedgers before = fundLedgers(t.chain);
  Transaction tx = auntPolTx(100 * C, {keyOut(1 * C)}, fundExtra(1, 5 * C + 1));
  auto block = VaultCoreTestAccess::blockWith(tx, 100, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, block));
  const FundLedgers after = fundLedgers(t.chain);
  TEST(after.heatReserve - before.heatReserve == 5 * C + 1);
  TEST(after.pwr == before.pwr);
  TEST(after.eternalFlame == before.eternalFlame);
  TEST(after.totalBurned == before.totalBurned);
  VaultCoreTestAccess::popTx(t.chain, block);
  const FundLedgers unwound = fundLedgers(t.chain);
  TEST(unwound.heatReserve == before.heatReserve);
  TEST(unwound.pwr == before.pwr);
  TEST(unwound.eternalFlame == before.eternalFlame);
  TEST(unwound.totalBurned == before.totalBurned);

  Transaction legacy = auntPolTx(100 * C, {keyOut(1 * C)}, fundExtra(1, 5 * C));
  auto v10Block = VaultCoreTestAccess::blockWith(legacy, 100, BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::pushTx(t.chain, v10Block));
  TEST(t.chain.getAuntPolHearthHeatReserve() == before.heatReserve);
  VaultCoreTestAccess::popTx(t.chain, v10Block);
  TEST(t.chain.getAuntPolHearthHeatReserve() == before.heatReserve);
}

void testFundHeatBlockPopAndRebuild() {
  const uint64_t C = parameters::COIN;
  TestChain t("fund_heat_block");
  TEST(t.ok);
  const FundLedgers genesis = fundLedgers(t.chain);
  const uint64_t amount = 7 * C + 1;

  auto block = VaultCoreTestAccess::emptyBlock();
  block.bl.majorVersion = BLOCK_MAJOR_VERSION_11;
  block.bl.timestamp = 7;
  block.height = t.chain.getCurrentBlockchainHeight();
  block.transactions.resize(2);
  block.transactions[1].tx = auntPolTx(100 * C, {keyOut(1 * C)}, fundExtra(1, amount));
  block.bl.transactionHashes = {getObjectHash(block.transactions[1].tx)};
  block.bl.baseTransaction.inputs.push_back(BaseInput{block.height});
  block.bl.parentBlock.transactionCount = 1;
  appendMergeMiningTagToExtra(block.bl.parentBlock.baseTransaction.extra, TransactionExtraMergeMiningTag{0, Crypto::Hash{}});

  TEST(VaultCoreTestAccess::connectBlock(t.chain, block));
  const FundLedgers connected = fundLedgers(t.chain);
  TEST(connected.heatReserve - genesis.heatReserve == amount);
  TEST(connected.eternalFlame == genesis.eternalFlame);
  TEST(connected.pwr == genesis.pwr);
  TEST(connected.totalBurned == genesis.totalBurned);

  VaultCoreTestAccess::resetToStartup(t.chain);
  const FundLedgers rebuilt = fundLedgers(t.chain);
  TEST(rebuilt.heatReserve == connected.heatReserve);
  TEST(rebuilt.eternalFlame == connected.eternalFlame);
  TEST(rebuilt.pwr == connected.pwr);
  TEST(rebuilt.totalBurned == connected.totalBurned);

  VaultCoreTestAccess::disconnectBlock(t.chain);
  const FundLedgers popped = fundLedgers(t.chain);
  TEST(popped.heatReserve == genesis.heatReserve);
  TEST(popped.eternalFlame == genesis.eternalFlame);
  TEST(popped.pwr == genesis.pwr);
  TEST(popped.totalBurned == genesis.totalBurned);
}

namespace {

struct EpochBlocks {
  auto make(uint32_t height, uint64_t fee) const {
    const uint64_t C = parameters::COIN;
    auto block = VaultCoreTestAccess::emptyBlock();
    block.bl.majorVersion = BLOCK_MAJOR_VERSION_11;
    block.bl.timestamp = 7 + height;
    block.height = height;
    block.transactions.resize(fee ? 2 : 1);
    if (fee) {
      block.transactions[1].tx = auntPolTx(10 * C + fee, {keyOut(9 * C)}, auntPolFeeExtra(fee, static_cast<uint8_t>(height)));
      block.bl.transactionHashes = {getObjectHash(block.transactions[1].tx)};
    }
    block.bl.baseTransaction.inputs.push_back(BaseInput{height});
    block.bl.parentBlock.transactionCount = 1;
    appendMergeMiningTagToExtra(block.bl.parentBlock.baseTransaction.extra, TransactionExtraMergeMiningTag{0, Crypto::Hash{}});
    return block;
  }
};

} // namespace

// Popping the block that closed an epoch restores the closed epoch's AuntPoL
// fees from the epoch snapshot, so it also works when the per-block contribution
// history is gone (a restart loads the cache, which holds snapshots only).
void testAuntPolFeeBoundaryPopAfterRestart() {
  const uint64_t C = parameters::COIN;
  TestChain t("auntpol_fee_boundary_pop", true);
  TEST(t.ok);
  const EpochBlocks blocks;
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  bool connected = true;
  for (uint32_t h = t.chain.getCurrentBlockchainHeight(); h < epoch; ++h) {
    auto block = blocks.make(h, h == 3 ? 4 * C : 0);
    connected = connected && VaultCoreTestAccess::connectWithMiner(t.chain, block);
  }
  TEST(connected);
  const uint64_t preClose = t.chain.getCurrentEpochAuntPolFees();
  const uint64_t collectedBefore = VaultCoreTestAccess::totalAuntPolFeesCollected(t.chain);
  const uint64_t cdBefore = t.chain.getVault().partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
  const uint64_t bonusBefore = t.chain.getVault().partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT);
  TEST(preClose == 4 * C);

  auto boundary = blocks.make(epoch, 2 * C);
  TEST(VaultCoreTestAccess::connectWithMiner(t.chain, boundary));
  TEST(t.chain.getCurrentEpochAuntPolFees() == 2 * C);

  const auto roundTripped = VaultCoreTestAccess::epochSnapshotFeesAfterRoundTrip(t.chain);
  TEST(roundTripped.first == preClose);
  TEST(roundTripped.second == collectedBefore);

  VaultCoreTestAccess::disconnectBlock(t.chain);
  TEST(t.chain.getCurrentEpochAuntPolFees() == preClose);
  TEST(VaultCoreTestAccess::totalAuntPolFeesCollected(t.chain) == collectedBefore);
  TEST(t.chain.getVault().partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == cdBefore);
  TEST(t.chain.getVault().partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT) == bonusBefore);

  auto again = blocks.make(epoch, 2 * C);
  TEST(VaultCoreTestAccess::connectWithMiner(t.chain, again));
  VaultCoreTestAccess::clearFeeContributions(t.chain);
  VaultCoreTestAccess::disconnectBlock(t.chain);
  TEST(t.chain.getCurrentEpochAuntPolFees() == preClose);
  TEST(VaultCoreTestAccess::totalAuntPolFeesCollected(t.chain) == collectedBefore);
  TEST(t.chain.getVault().partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == cdBefore);
  TEST(t.chain.getVault().partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT) == bonusBefore);
}

namespace {

struct FeeBuyChainState {
  FeeBuyLedgers ledgers;
  uint64_t epochFees;
  uint64_t protocolLpShares;
};

FeeBuyChainState feeBuyChainState(const Blockchain& chain) {
  return {feeBuyLedgers(chain), chain.getCurrentEpochAuntPolFees(), chain.getProtocolLpShares()};
}

bool sameFeeBuyState(const FeeBuyChainState& a, const FeeBuyChainState& b) {
  return a.ledgers.reserveXfg == b.ledgers.reserveXfg && a.ledgers.reserveHeat == b.ledgers.reserveHeat &&
         a.ledgers.cdYieldHeat == b.ledgers.cdYieldHeat && a.ledgers.bonusVaultHeat == b.ledgers.bonusVaultHeat &&
         a.ledgers.carry == b.ledgers.carry && a.ledgers.heatSupply == b.ledgers.heatSupply &&
         a.ledgers.totalBurned == b.ledgers.totalBurned && a.epochFees == b.epochFees &&
         a.protocolLpShares == b.protocolLpShares;
}

std::function<void(CurrencyBuilder&)> shortBootstrapTestnet() {
  return [](CurrencyBuilder& builder) { builder.testnet(true).bootstrapBlocks(2); };
}

} // namespace

// Popping the block that closed an epoch gives back the reserves, the CD and
// Bonus Vault HEAT and the carry, with or without the per-block history a restart
// drops, and a cache rebuild reaches the connected state again.
void testAuntPolFeeBuyBoundaryPopAndRebuild() {
  const uint64_t C = parameters::COIN;
  for (const uint64_t fee : {4 * C, 2000 * C}) {
    TestChain t("auntpol_fee_buy_pop", shortBootstrapTestnet());
    TEST(t.ok);
    const EpochBlocks blocks;
    const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
    const uint32_t boundary = 4 * epoch;
    const AmmPoolState seeded = t.chain.getAmmPool();
    VaultCoreTestAccess::recordSpots(t.chain, 0, 2 * boundary, ammGetSpotPrice(seeded.reserveXfg, seeded.reserveHeat));
    bool connected = true;
    for (uint32_t h = t.chain.getCurrentBlockchainHeight(); h < boundary; ++h) {
      auto block = blocks.make(h, (h == 5 || h == boundary - 5) ? fee : 0);
      connected = connected && VaultCoreTestAccess::connectWithMiner(t.chain, block);
    }
    TEST(connected);
    TEST(VaultCoreTestAccess::callAuctionStart(t.chain) > 3 * epoch && VaultCoreTestAccess::callAuctionStart(t.chain) < boundary);
    const FeeBuyChainState preClose = feeBuyChainState(t.chain);
    TEST(preClose.epochFees == fee);
    TEST(preClose.ledgers.carry == fee);

    auto closing = blocks.make(boundary, 0);
    TEST(VaultCoreTestAccess::connectWithMiner(t.chain, closing));
    const FeeBuyChainState closed = feeBuyChainState(t.chain);
    TEST(closed.ledgers.reserveXfg > preClose.ledgers.reserveXfg);
    TEST(closed.ledgers.reserveXfg - preClose.ledgers.reserveXfg + closed.ledgers.carry == 2 * fee);
    TEST(closed.ledgers.cdYieldHeat > preClose.ledgers.cdYieldHeat);
    TEST(closed.ledgers.heatSupply == preClose.ledgers.heatSupply);
    TEST(closed.ledgers.totalBurned == preClose.ledgers.totalBurned);
    TEST((fee > 100 * C) == (closed.ledgers.carry > 0));
    TEST(closed.ledgers.carry != preClose.ledgers.carry);

    const auto roundTripped = VaultCoreTestAccess::epochSnapshotCarryAfterRoundTrip(t.chain);
    TEST(roundTripped == preClose.ledgers.carry);

    VaultCoreTestAccess::resetToStartup(t.chain);
    TEST(sameFeeBuyState(feeBuyChainState(t.chain), closed));

    VaultCoreTestAccess::disconnectBlock(t.chain);
    TEST(sameFeeBuyState(feeBuyChainState(t.chain), preClose));

    auto again = blocks.make(boundary, 0);
    TEST(VaultCoreTestAccess::connectWithMiner(t.chain, again));
    TEST(sameFeeBuyState(feeBuyChainState(t.chain), closed));
    VaultCoreTestAccess::clearFeeContributions(t.chain);
    VaultCoreTestAccess::disconnectBlock(t.chain);
    TEST(sameFeeBuyState(feeBuyChainState(t.chain), preClose));
  }
}

// Tag 0x1D was an unknown tag before this feature: a block before v11 reads an
// extra containing it exactly as it was read then (parsing fails there), and
// only v11 and later blocks read the tag.
void testTag0x1DIsUnknownBeforeV11() {
  const uint64_t C = parameters::COIN;
  std::vector<uint8_t> extra;
  TransactionExtraHeatCommitment commitment{};
  commitment.amount = 5000;
  TEST(addHeatCommitmentToExtra(extra, commitment));
  const size_t beforeTag = extra.size();
  TEST(addAuntPolFeeToExtra(extra, 1 * C, Crypto::Hash{}));
  TEST(extra.size() > beforeTag);

  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtraAt(extra, fields, BLOCK_MAJOR_VERSION_10) == false);
  TEST(fields.size() == 1 && fields[0].type() == typeid(TransactionExtraHeatCommitment));
  TEST(parseTransactionExtraAt(extra, fields, BLOCK_MAJOR_VERSION_11));
  TEST(fields.size() == 2 && fields[1].type() == typeid(TransactionExtraAuntPolFee));

  Transaction tx;
  tx.extra = extra;
  TEST(!carriesHeatwaveTagAt(tx, BLOCK_MAJOR_VERSION_10));
  TEST(carriesHeatwaveTagAt(tx, BLOCK_MAJOR_VERSION_11));

  // The banking fee on the commitment is skipped before v11, as when the tag did not parse.
  const std::vector<Transaction> txs{tx};
  TEST(Blockchain::computeBankingFeesFromTransactions(txs, BLOCK_MAJOR_VERSION_10) == 0);
  TEST(Blockchain::computeBankingFeesFromTransactions(txs, BLOCK_MAJOR_VERSION_11) == 5);
}

namespace {

struct ReopenedChain {
  Logging::LoggerGroup log;
  Currency currency;
  RealTimeProvider timeProvider;
  tx_memory_pool pool;
  Blockchain chain;
  bool ok = false;

  explicit ReopenedChain(const std::filesystem::path& dir)
      : currency(TestChain::configuredCurrency(log, [](CurrencyBuilder& builder) { builder.testnet(false); })),
        pool(currency, chain, timeProvider, log),
        chain(currency, pool, log, false, false) {
    ok = chain.init(dir.string(), true);
  }
};

} // namespace

// popBlock removes exactly the fees its block connected, through the
// production connect and pop; the saved cache and a cache rebuild both give
// the counter back.
void testAuntPolFeePopAndCache() {
  const uint64_t C = parameters::COIN;
  {
    TestChain t("auntpol_fee_pop");
    TEST(t.ok);
    auto block = VaultCoreTestAccess::emptyBlock();
    block.bl.majorVersion = BLOCK_MAJOR_VERSION_11;
    block.bl.timestamp = 7;
    block.height = t.chain.getCurrentBlockchainHeight();
    block.transactions.resize(3);
    block.transactions[1].tx = auntPolTx(10 * C, {keyOut(8 * C)}, auntPolFeeExtra(2 * C, 9));
    block.transactions[2].tx = auntPolTx(10 * C, {keyOut(6 * C)}, auntPolFeeExtra(3 * C, 8));
    block.bl.transactionHashes = {getObjectHash(block.transactions[1].tx), getObjectHash(block.transactions[2].tx)};
    block.bl.baseTransaction.inputs.push_back(BaseInput{block.height});
    block.bl.parentBlock.transactionCount = 1;
    appendMergeMiningTagToExtra(block.bl.parentBlock.baseTransaction.extra, TransactionExtraMergeMiningTag{0, Crypto::Hash{}});

    TEST(VaultCoreTestAccess::connectBlock(t.chain, block));
    TEST(t.chain.getCurrentEpochAuntPolFees() == 5 * C);

    VaultCoreTestAccess::resetToStartup(t.chain);
    TEST(t.chain.getCurrentEpochAuntPolFees() == 5 * C);

    VaultCoreTestAccess::disconnectBlock(t.chain);
    TEST(t.chain.getCurrentEpochAuntPolFees() == 0);
  }

  std::filesystem::path dir;
  {
    TestChain t("auntpol_fee_cache");
    TEST(t.ok);
    t.keepDirectory = true;
    dir = t.dir;
    VaultCoreTestAccess::setEpochAuntPolFees(t.chain, 7 * C);
    VaultCoreTestAccess::setAuntPolFeeCarry(t.chain, 3 * C);
    TEST(t.chain.storeCache());
  }
  {
    ReopenedChain reopened(dir);
    TEST(reopened.ok);
    TEST(reopened.chain.getCurrentEpochAuntPolFees() == 7 * C);
    TEST(reopened.chain.getAuntPolFeeCarryXfg() == 3 * C);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

void testAliasBurnTotalPushPop() {
  TestChain t("remint_burn_pushpop");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  TransactionExtraAliasRegistration reg;
  reg.alias = "pushpop1";
  reg.ownerAddress = "owner-address";
  reg.aliasType = 1;
  std::vector<uint8_t> aliasExtra;
  TEST(addAliasToExtra(aliasExtra, reg));
  TEST(addRemintBurnToExtra(aliasExtra, parameters::ALIAS_REGISTRATION_FEE));
  std::vector<uint8_t> burnExtra;
  TEST(addRemintBurnToExtra(burnExtra, 3 * C));
  auto aliasBlock = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {keyOut(C / 10)}, aliasExtra), 100, BLOCK_MAJOR_VERSION_12);
  auto burnBlock = VaultCoreTestAccess::blockWith(auntPolTx(4 * C, {keyOut(C / 10)}, burnExtra), 101, BLOCK_MAJOR_VERSION_11);
  TEST(t.chain.getRemintBurnedXfg() == 0);
  TEST(VaultCoreTestAccess::pushTx(t.chain, aliasBlock));
  TEST(VaultCoreTestAccess::pushTx(t.chain, burnBlock));
  TEST(t.chain.getRemintBurnedXfg() == parameters::ALIAS_REGISTRATION_FEE + 3 * C);
  VaultCoreTestAccess::popTx(t.chain, burnBlock);
  VaultCoreTestAccess::popTx(t.chain, aliasBlock);
  TEST(t.chain.getRemintBurnedXfg() == 0);
}

// Owner decision 2026-11-26: a registration's re-mint burn is kept only when the
// alias registers. From v12 a registration that would fail (alias taken or
// reserved, owner already holding an alias, another network, or a second claim
// on the same alias or owner in the block) makes its transaction invalid.
TransactionExtraAliasRegistration aliasRegistration(const std::string& alias, const std::string& owner) {
  return registrationOwnedBy(alias, owner, 1);
}

TransactionExtraAliasRegistration aliasRegistration(const std::string& alias, const std::string& owner,
                                                    const AccountBase& ownerAccount) {
  TransactionExtraAliasRegistration registration = aliasRegistration(alias, "unused");
  registration.ownerAddress = owner;
  registration.addressHash = aliasOwnerKeyHash(ownerAccount);
  return registration;
}

TransactionExtraAliasRegistration ownedAlias(const std::string& alias, const std::string& owner, const AccountBase& ownerAccount) {
  return aliasRegistration(alias, owner, ownerAccount);
}

TransactionExtraAliasRelease signedAliasRelease(const std::string& alias, const AccountBase& owner,
                                                const std::string& ownerAddress) {
  TransactionExtraAliasRelease release;
  release.alias = alias;
  release.aliasHash = Crypto::cn_fast_hash(alias.data(), alias.size());
  release.ownerAddress = ownerAddress;
  const Crypto::Hash ownerHash = aliasOwnerKeyHash(owner);
  uint8_t preimage[8 + 32 + 1];
  memcpy(preimage, alias.data(), 8);
  memcpy(preimage + 8, &ownerHash, 32);
  preimage[40] = 0x00;
  const Crypto::Hash challenge = Crypto::cn_fast_hash(preimage, sizeof(preimage));
  Crypto::generate_signature(challenge, owner.getAccountKeys().address.spendPublicKey,
                             owner.getAccountKeys().spendSecretKey, release.proof);
  return release;
}

TransactionExtraAliasTransfer signedAliasTransfer(const std::string& alias, const AccountBase& oldOwner,
                                                  const std::string& oldOwnerAddress, const AccountBase& newOwner,
                                                  const std::string& newOwnerAddress) {
  TransactionExtraAliasTransfer transfer;
  transfer.alias = alias;
  transfer.aliasHash = Crypto::cn_fast_hash(alias.data(), alias.size());
  transfer.oldOwnerAddress = oldOwnerAddress;
  transfer.newOwnerAddress = newOwnerAddress;
  transfer.newAddressHash = aliasOwnerKeyHash(newOwner);
  const Crypto::Hash oldOwnerHash = aliasOwnerKeyHash(oldOwner);
  uint8_t preimage[8 + 32 + 32 + 1];
  memcpy(preimage, alias.data(), 8);
  memcpy(preimage + 8, &oldOwnerHash, 32);
  memcpy(preimage + 40, &transfer.newAddressHash, 32);
  preimage[72] = 0x01;
  const Crypto::Hash challenge = Crypto::cn_fast_hash(preimage, sizeof(preimage));
  Crypto::generate_signature(challenge, oldOwner.getAccountKeys().address.spendPublicKey,
                             oldOwner.getAccountKeys().spendSecretKey, transfer.proof);
  return transfer;
}

std::vector<uint8_t> aliasRegistrationExtra(const TransactionExtraAliasRegistration& registration) {
  std::vector<uint8_t> extra;
  addAliasToExtra(extra, registration);
  addRemintBurnToExtra(extra, parameters::ALIAS_REGISTRATION_FEE);
  return extra;
}

// Owner decision 2026-11-27: v11 settlement refuses every alias tag, so no
// registration, release or transfer reaches a v11 block or the pool.
void testAliasTagsRefusedInV11Settlement() {
  TestChain t("alias_v11_refused");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t v11Height = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  TEST(t.currency.blockMajorVersionAtHeight(v11Height) == BLOCK_MAJOR_VERSION_11);
  AccountBase owner;
  owner.generate();
  const std::string ownerAddress = t.currency.accountAddressAsString(owner.getAccountKeys().address);
  std::vector<uint8_t> releaseExtra;
  TEST(addAliasReleaseToExtra(releaseExtra, signedAliasRelease("v11refus", owner, ownerAddress)));
  AccountBase newOwner;
  newOwner.generate();
  std::vector<uint8_t> transferExtra;
  TEST(addAliasTransferToExtra(transferExtra, signedAliasTransfer("v11refus", owner, ownerAddress, newOwner,
                                                                  t.currency.accountAddressAsString(newOwner.getAccountKeys().address))));
  const std::vector<uint8_t> registrationExtra = aliasRegistrationExtra(aliasRegistration("v11refus", "owner-one"));
  const std::vector<std::vector<uint8_t>> extras{registrationExtra, releaseExtra, transferExtra};
  for (const std::vector<uint8_t>& extra : extras) {
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    std::string err;
    TEST(!t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(C / 10)}, extra), v11Height, scratch, flows, fee, err));
    TEST(err.find("not accepted before v12") != std::string::npos);
  }
  Blockchain::SettlementScratch scratch;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  TEST(t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(C / 10)}, {}), v11Height, scratch, flows, fee, err));
}

// A checkpointed v11 block skips validation, so the apply path
// (pushToBankingIndex, which indexes a block's alias tags) must itself refuse to register, release or transfer an alias. The same tags at v12 apply.
void testAliasTagsNotAppliedByV11Block() {
  TestChain t("alias_v11_apply");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  uint32_t height = 100;
  auto push = [&](const std::vector<uint8_t>& extra, uint8_t version) {
    auto block = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {keyOut(C / 10)}, extra), height++, version);
    VaultCoreTestAccess::bankBlock(t.chain, block);
    return true;
  };

  const std::vector<uint8_t> registrationExtra = aliasRegistrationExtra(aliasRegistration("applyreg", "owner-one"));
  TEST(push(registrationExtra, BLOCK_MAJOR_VERSION_11));
  TEST(!t.chain.getAliasByName("applyreg").has_value());
  TEST(push(registrationExtra, BLOCK_MAJOR_VERSION_12));
  TEST(t.chain.getAliasByName("applyreg").has_value());

  AccountBase releaser;
  releaser.generate();
  const std::string releaserAddress = t.currency.accountAddressAsString(releaser.getAccountKeys().address);
  TEST(VaultCoreTestAccess::indexAlias(t.chain, ownedAlias("applyrel", releaserAddress, releaser)));
  std::vector<uint8_t> releaseExtra;
  TEST(addAliasReleaseToExtra(releaseExtra, signedAliasRelease("applyrel", releaser, releaserAddress)));
  TEST(push(releaseExtra, BLOCK_MAJOR_VERSION_11));
  TEST(t.chain.getAliasByName("applyrel").has_value());
  TEST(push(releaseExtra, BLOCK_MAJOR_VERSION_12));
  TEST(!t.chain.getAliasByName("applyrel").has_value());

  AccountBase oldOwner;
  AccountBase newOwner;
  oldOwner.generate();
  newOwner.generate();
  const std::string oldOwnerAddress = t.currency.accountAddressAsString(oldOwner.getAccountKeys().address);
  const std::string newOwnerAddress = t.currency.accountAddressAsString(newOwner.getAccountKeys().address);
  TEST(VaultCoreTestAccess::indexAlias(t.chain, ownedAlias("applyxfr", oldOwnerAddress, oldOwner)));
  std::vector<uint8_t> transferExtra;
  TEST(addAliasTransferToExtra(transferExtra, signedAliasTransfer("applyxfr", oldOwner, oldOwnerAddress, newOwner, newOwnerAddress)));
  TEST(push(transferExtra, BLOCK_MAJOR_VERSION_11));
  TEST(t.chain.getAliasByName("applyxfr")->addressHash == aliasOwnerKeyHash(oldOwner));
  TEST(push(transferExtra, BLOCK_MAJOR_VERSION_12));
  TEST(t.chain.getAliasByName("applyxfr")->addressHash == aliasOwnerKeyHash(newOwner));
}

void testAliasBurnOnlyWhenRegistrationSucceeds() {
  TestChain t("alias_burn_on_success");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  auto settles = [&](Blockchain::SettlementScratch& scratch, const std::vector<uint8_t>& extra, std::string& err) {
    AssetFlows flows;
    uint64_t fee = 0;
    return t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(3 * C / 10), keyOut(C / 10), keyOut(C / 10)}, extra), firstAliasHeight(t), scratch, flows, fee, err);
  };
  std::string err;
  TEST(VaultCoreTestAccess::indexAlias(t.chain, aliasRegistration("firenode", "owner-one")));

  Blockchain::SettlementScratch scratch;
  TEST(!settles(scratch, aliasRegistrationExtra(aliasRegistration("firenode", "owner-two")), err) && err.find("taken") != std::string::npos);
  TEST(!settles(scratch, aliasRegistrationExtra(aliasRegistration("FIRENODE", "owner-two")), err) && err.find("taken") != std::string::npos);
  TEST(!settles(scratch, aliasRegistrationExtra(aliasRegistration("newalias", "owner-one")), err) && err.find("already has an alias") != std::string::npos);
  TEST(!settles(scratch, aliasRegistrationExtra(aliasRegistration("fuegodev", "owner-two")), err) && err.find("reserved") != std::string::npos);
  auto foreign = aliasRegistration("newalias", "owner-two");
  foreign.networkId = t.currency.getFuegoNetworkId() + 1;
  TEST(!settles(scratch, aliasRegistrationExtra(foreign), err) && err.find("another network") != std::string::npos);
  auto squatting = aliasRegistration("squatter", "owner-five");
  squatting.addressHash = aliasRegistration("squatter", "owner-six").addressHash;
  TEST(!settles(scratch, aliasRegistrationExtra(squatting), err) && err.find("owner hash") != std::string::npos);
  auto unparseable = aliasRegistration("squatter", "owner-five");
  unparseable.ownerAddress = "not-an-address";
  TEST(!settles(scratch, aliasRegistrationExtra(unparseable), err) && err.find("owner hash") != std::string::npos);

  TEST(settles(scratch, aliasRegistrationExtra(aliasRegistration("newalias", "owner-two")), err));
  TEST(!settles(scratch, aliasRegistrationExtra(aliasRegistration("newalias", "owner-three")), err) && err.find("claimed twice") != std::string::npos);
  TEST(!settles(scratch, aliasRegistrationExtra(aliasRegistration("another1", "owner-two")), err) && err.find("claimed twice") != std::string::npos);

  // A transfer applies only with the owner's proof; one that cannot apply is
  // invalid and claims nothing.
  AccountBase oldOwner;
  AccountBase newOwner;
  oldOwner.generate();
  newOwner.generate();
  const std::string oldOwnerAddress = t.currency.accountAddressAsString(oldOwner.getAccountKeys().address);
  const std::string newOwnerAddress = t.currency.accountAddressAsString(newOwner.getAccountKeys().address);
  TEST(VaultCoreTestAccess::indexAlias(t.chain, ownedAlias("transfr1", oldOwnerAddress, oldOwner)));
  TransactionExtraAliasTransfer transfer = signedAliasTransfer("transfr1", oldOwner, oldOwnerAddress, newOwner, newOwnerAddress);
  TransactionExtraAliasTransfer unsigned_ = transfer;
  unsigned_.proof = Crypto::Signature();
  std::vector<uint8_t> transferExtra;
  std::vector<uint8_t> unsignedExtra;
  TEST(addAliasTransferToExtra(transferExtra, transfer));
  TEST(addAliasTransferToExtra(unsignedExtra, unsigned_));

  Blockchain::SettlementScratch transferBlock;
  TEST(!settles(transferBlock, unsignedExtra, err) && err.find("invalid ownership proof") != std::string::npos);
  TEST(settles(transferBlock, aliasRegistrationExtra(aliasRegistration("another1", newOwnerAddress, newOwner)), err));
  Blockchain::SettlementScratch secondBlock;
  TEST(settles(secondBlock, transferExtra, err));
  TEST(!settles(secondBlock, transferExtra, err) && err.find("claimed twice") != std::string::npos);
  TEST(!settles(secondBlock, aliasRegistrationExtra(aliasRegistration("another1", newOwnerAddress, newOwner)), err) &&
       err.find("claimed twice") != std::string::npos);

  const TransactionExtraAliasRelease release = signedAliasRelease("transfr1", oldOwner, oldOwnerAddress);
  TransactionExtraAliasRelease forgedRelease = release;
  forgedRelease.proof = Crypto::Signature();
  std::vector<uint8_t> releaseExtra;
  std::vector<uint8_t> forgedReleaseExtra;
  TEST(addAliasReleaseToExtra(releaseExtra, release));
  TEST(addAliasReleaseToExtra(forgedReleaseExtra, forgedRelease));
  Blockchain::SettlementScratch releaseBlock;
  TEST(!settles(releaseBlock, forgedReleaseExtra, err) && err.find("invalid ownership proof") != std::string::npos);
  TEST(settles(releaseBlock, releaseExtra, err));
  TEST(!settles(releaseBlock, transferExtra, err) && err.find("claimed twice") != std::string::npos);

  // Before v11 (and on a chain still loading at node start) the pool never drops
  // a transaction for its alias tags: pending v11 registrations survive a restart.
  Transaction taken = settlementTx({2 * C}, {keyOut(C / 10)}, aliasRegistrationExtra(aliasRegistration("firenode", "owner-two")));
  TEST(!t.chain.aliasTagsCannotApply(taken));

  TEST(VaultCoreTestAccess::unindexAlias(t.chain, "firenode"));
  Blockchain::SettlementScratch afterPop;
  TEST(settles(afterPop, aliasRegistrationExtra(aliasRegistration("firenode", "owner-two")), err));
  TEST(settles(afterPop, aliasRegistrationExtra(aliasRegistration("another1", "owner-one")), err));
}

// Owner decision 2026-11-12: re-mint burns are re-minted to the dev fund once a
// quarter (every FCI_EPOCHS_PER_QUARTER epochs, from v11), in one coinbase
// output, so no alias transaction pays the dev wallet. The re-mint is outside
// the block reward and is reversed on pop.
void testAliasBurnsRemintedQuarterly() {
  TestChain t("alias_remint");
  TEST(t.ok);
  const uint64_t fee = parameters::ALIAS_REGISTRATION_FEE;
  const uint32_t quarter = static_cast<uint32_t>(parameters::FCI_EPOCHS_PER_QUARTER *
                                                 VaultCoreTestAccess::epochDuration(t.chain));
  auto registerAlias = [&](const std::string& name, uint32_t height) {
    TransactionExtraAliasRegistration reg;
    reg.alias = name;
    reg.ownerAddress = "owner-address";
    reg.aliasType = 1;
    std::vector<uint8_t> extra;
    addAliasToExtra(extra, reg);
    addRemintBurnToExtra(extra, parameters::ALIAS_REGISTRATION_FEE);
    auto block = VaultCoreTestAccess::blockWith(auntPolTx(2 * parameters::COIN, {keyOut(parameters::COIN / 2)}, extra),
                                                height, BLOCK_MAJOR_VERSION_12);
    return getObjectHash(block.transactions[1].tx) != NULL_HASH && VaultCoreTestAccess::pushTx(t.chain, block);
  };
  TEST(registerAlias("remint01", 100));
  TEST(t.chain.remintDue(quarter, BLOCK_MAJOR_VERSION_11) == fee);
  TEST(t.chain.remintDue(quarter + 1, BLOCK_MAJOR_VERSION_11) == 0);
  TEST(t.chain.remintDue(quarter, BLOCK_MAJOR_VERSION_10) == 0);

  VaultCoreTestAccess::recordRemint(t.chain, quarter, fee);
  TEST(t.chain.getRemintedXfg() == fee);
  TEST(t.chain.remintDue(2 * quarter, BLOCK_MAJOR_VERSION_11) == 0);
  TEST(registerAlias("remint02", quarter + 5));
  TEST(t.chain.remintDue(2 * quarter, BLOCK_MAJOR_VERSION_11) == fee);
  VaultCoreTestAccess::unrecordRemint(t.chain, quarter);
  TEST(t.chain.getRemintedXfg() == 0);
  TEST(t.chain.remintDue(2 * quarter, BLOCK_MAJOR_VERSION_11) == 2 * fee);

  // The template's coinbase ends with the re-mint, provably to the dev fund.
  AccountPublicAddress miner;
  KeyPair minerSpend = generateKeyPair(), minerView = generateKeyPair();
  miner.spendPublicKey = minerSpend.publicKey;
  miner.viewPublicKey = minerView.publicKey;
  const uint64_t generated = t.chain.getCoinsInCirculation();
  Block b = boost::value_initialized<Block>();
  b.majorVersion = BLOCK_MAJOR_VERSION_1;
  TEST(t.currency.constructMinerTx(BLOCK_MAJOR_VERSION_1, 1, 0, generated, 0, 0, miner, b.baseTransaction,
                                   BinaryArray(), 1, UINT64_MAX, 0, 2 * fee));
  TEST(t.chain.coinbasePaysRemint(b.baseTransaction, 2 * fee, BLOCK_MAJOR_VERSION_1));
  TEST(!t.chain.coinbasePaysRemint(b.baseTransaction, fee, BLOCK_MAJOR_VERSION_1));
  TEST(VaultCoreTestAccess::validateCoinbase(t.chain, b, 1, generated, 2 * fee));

  Block withoutRemint = boost::value_initialized<Block>();
  withoutRemint.majorVersion = BLOCK_MAJOR_VERSION_1;
  TEST(t.currency.constructMinerTx(BLOCK_MAJOR_VERSION_1, 1, 0, generated, 0, 0, miner, withoutRemint.baseTransaction));
  TEST(!t.chain.coinbasePaysRemint(withoutRemint.baseTransaction, 2 * fee, BLOCK_MAJOR_VERSION_1));
  TEST(!VaultCoreTestAccess::validateCoinbase(t.chain, withoutRemint, 1, generated, 2 * fee));

  // A re-mint to the miner's own address in the dev fund's place is refused.
  Block toMiner = withoutRemint;
  toMiner.baseTransaction.outputs.back().amount = 2 * fee;
  TEST(!t.chain.coinbasePaysRemint(toMiner.baseTransaction, 2 * fee, BLOCK_MAJOR_VERSION_1));
}

// Plan 2026-12-08 Phase 0: from v11 every coinbase output is an XFG note. The
// reward rounds down to the smallest note and the unpaid part stays on the
// emission curve. A quarter's re-mint pays at most REMINT_PAYOUT_MAX_NOTES notes;
// the rest stays due for the next quarter.
void testV11CoinbasePaysOnlyNotes() {
  TestChain t("v11_coinbase_notes", true);
  TEST(t.ok);
  const uint64_t generated = t.chain.getCoinsInCirculation();
  const uint32_t quarter = static_cast<uint32_t>(parameters::FCI_EPOCHS_PER_QUARTER *
                                                 VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t remintHeight = (parameters::TESTNET_UPGRADE_HEIGHT_V11 / quarter + 1) * quarter;
  const uint32_t plainHeight = remintHeight + 1;

  const uint64_t feeWithDust = 1234567;
  uint64_t v11Reward = 0, v12Reward = 0;
  int64_t v11Emission = 0, v12Emission = 0;
  TEST(t.currency.getBlockReward(BLOCK_MAJOR_VERSION_10, 0, 0, generated, feeWithDust, plainHeight, v11Reward, v11Emission));
  TEST(t.currency.getBlockReward(BLOCK_MAJOR_VERSION_11, 0, 0, generated, feeWithDust, plainHeight, v12Reward, v12Emission));
  TEST(v11Reward % smallestNote(AssetType::XFG) != 0);
  TEST(v12Reward == roundDownToSmallestNote(AssetType::XFG, v11Reward));
  TEST(v11Emission - v12Emission == static_cast<int64_t>(v11Reward - v12Reward));

  AccountPublicAddress miner;
  KeyPair minerSpend = generateKeyPair(), minerView = generateKeyPair();
  miner.spendPublicKey = minerSpend.publicKey;
  miner.viewPublicKey = minerView.publicKey;

  Block plain = boost::value_initialized<Block>();
  plain.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(t.currency.constructMinerTx(BLOCK_MAJOR_VERSION_11, plainHeight, 0, generated, 0, 0, miner, plain.baseTransaction));
  TEST(plain.baseTransaction.outputs.size() >= 2);
  TEST(t.chain.coinbasePaysMinerNoteSplit(plain.baseTransaction, 0));
  TEST(VaultCoreTestAccess::validateCoinbase(t.chain, plain, plainHeight, generated, 0));

  // Same total, two amounts moved off the note table: refused for that alone.
  Block offTable = plain;
  offTable.baseTransaction.outputs[0].amount += smallestNote(AssetType::XFG);
  offTable.baseTransaction.outputs[1].amount -= smallestNote(AssetType::XFG);
  TEST(!t.chain.coinbasePaysMinerNoteSplit(offTable.baseTransaction, 0));
  TEST(!VaultCoreTestAccess::validateCoinbase(t.chain, offTable, plainHeight, generated, 0));

  // Same total in canonical notes, but not the greedy split: the top note paid
  // as smaller ones would let a miner flood the small notes for free.
  Block flood = plain;
  const uint64_t top = flood.baseTransaction.outputs[0].amount;
  const std::vector<uint64_t> parts = top % 3 == 0 ? std::vector<uint64_t>(3, top / 3)
                                                   : std::vector<uint64_t>{3 * top / 10, 3 * top / 10, 3 * top / 10, top / 10};
  for (uint64_t part : parts) TEST(isCanonicalNote(AssetType::XFG, part));
  TransactionOutput partOut = flood.baseTransaction.outputs[0];
  flood.baseTransaction.outputs.erase(flood.baseTransaction.outputs.begin());
  for (uint64_t part : parts) {
    partOut.amount = part;
    flood.baseTransaction.outputs.push_back(partOut);
  }
  std::stable_sort(flood.baseTransaction.outputs.begin(), flood.baseTransaction.outputs.end(),
                   [](const TransactionOutput& a, const TransactionOutput& b) { return a.amount > b.amount; });
  TEST(!t.chain.coinbasePaysMinerNoteSplit(flood.baseTransaction, 0));
  TEST(!VaultCoreTestAccess::validateCoinbase(t.chain, flood, plainHeight, generated, 0));
  Block ascending = plain;
  std::reverse(ascending.baseTransaction.outputs.begin(), ascending.baseTransaction.outputs.end());
  TEST(!t.chain.coinbasePaysMinerNoteSplit(ascending.baseTransaction, 0));

  // 523.4567 XFG splits into 16 notes; the quarter pays the first 12 (523.453).
  const uint64_t burned = 5234567000;
  const uint64_t firstTwelveNotes = 5234530000;
  VaultCoreTestAccess::setRemintBurned(t.chain, burned);
  TEST(t.chain.remintDue(remintHeight, BLOCK_MAJOR_VERSION_10) == 0);
  const uint64_t remint = t.chain.remintDue(remintHeight, BLOCK_MAJOR_VERSION_11);
  TEST(remint == firstTwelveNotes);

  Block withRemint = boost::value_initialized<Block>();
  withRemint.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(t.currency.constructMinerTx(BLOCK_MAJOR_VERSION_11, remintHeight, 0, generated, 0, 0, miner,
                                   withRemint.baseTransaction, BinaryArray(), 1, UINT64_MAX, 0, remint));
  TEST(t.chain.coinbasePaysMinerNoteSplit(withRemint.baseTransaction, remint));
  TEST(t.chain.coinbasePaysRemint(withRemint.baseTransaction, remint, BLOCK_MAJOR_VERSION_11));
  TEST(!t.chain.coinbasePaysRemint(withRemint.baseTransaction, remint, BLOCK_MAJOR_VERSION_1));
  TEST(!t.chain.coinbasePaysRemint(withRemint.baseTransaction, burned, BLOCK_MAJOR_VERSION_11));
  TEST(VaultCoreTestAccess::validateCoinbase(t.chain, withRemint, remintHeight, generated, remint));
  TEST(!VaultCoreTestAccess::validateCoinbase(t.chain, plain, remintHeight, generated, remint));

  VaultCoreTestAccess::recordRemint(t.chain, remintHeight, remint);
  TEST(t.chain.remintDue(remintHeight + quarter, BLOCK_MAJOR_VERSION_11) == burned - firstTwelveNotes);
  VaultCoreTestAccess::unrecordRemint(t.chain, remintHeight);
  TEST(t.chain.remintDue(remintHeight, BLOCK_MAJOR_VERSION_11) == firstTwelveNotes);
}

// Plan 2026-12-08 Phase 0: from v11 HEAT below the smallest note that a
// transaction cannot pay as a note (here a legacy HEAT input) leaves through a
// declared dust sink to the treasury HEAT reserve.
void testHeatDustSinksToAuntPolHearthFromV11() {
  TestChain t("heat_dust", true);
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint64_t legacyHeat = 7 * C + 1234567;  // 7.1234567 HEAT
  const uint64_t paidHeat = roundDownToSmallestNote(AssetType::HEAT, legacyHeat);
  const uint64_t dust = legacyHeat - paidHeat;
  TEST(dust == 34567);
  VaultCoreTestAccess::addHeatRingMember(t.chain, legacyHeat);
  const uint32_t v11Height = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 1;
  const uint32_t v10Height = parameters::TESTNET_UPGRADE_HEIGHT_V11;

  auto heatNotes = [](uint64_t amount) {
    std::vector<uint64_t> notes;
    splitIntoNotes(AssetType::HEAT, amount, notes);
    std::vector<TransactionOutput> outputs;
    for (uint64_t note : notes) outputs.push_back(commitmentOut(note, parameters::HEAT_TERM));
    return outputs;
  };
  auto spendLegacyHeat = [&](uint64_t paid, const std::vector<uint8_t>& extra) {
    Transaction tx = settlementTx({C}, heatNotes(paid), extra);
    TransactionInputCommitmentSpend heatIn{};
    heatIn.amount = legacyHeat;
    heatIn.outputIndexes = {0};
    tx.inputs.push_back(heatIn);
    return tx;
  };
  auto dustExtra = [](std::initializer_list<uint64_t> amounts) {
    std::vector<uint8_t> extra;
    for (uint64_t amount : amounts) addHeatDustToExtra(extra, amount);
    return extra;
  };
  std::string err;
  auto settles = [&](const Transaction& tx, uint32_t height) {
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    err.clear();
    return t.chain.validateSettlement(tx, height, scratch, flows, fee, err) && fee == C;
  };

  TEST(settles(spendLegacyHeat(paidHeat, dustExtra({dust})), v11Height));
  TEST(!settles(spendLegacyHeat(paidHeat, {}), v11Height) && err.find("per-asset balance") != std::string::npos);
  TEST(!settles(spendLegacyHeat(paidHeat, dustExtra({dust - 1})), v11Height));
  TEST(!settles(spendLegacyHeat(paidHeat, dustExtra({dust})), v10Height) && err.find("before v11") != std::string::npos);
  TEST(!settles(spendLegacyHeat(paidHeat, dustExtra({dust, 0})), v11Height) && err.find("twice") != std::string::npos);
  TEST(!settles(spendLegacyHeat(legacyHeat, dustExtra({0})), v11Height) && err.find("below the smallest") != std::string::npos);

  // A whole note is not dust, even when it balances.
  const uint64_t oneNote = smallestNote(AssetType::HEAT);
  TEST(!settles(spendLegacyHeat(paidHeat - oneNote, dustExtra({oneNote + dust})), v11Height) &&
       err.find("below the smallest") != std::string::npos);

  std::vector<uint8_t> mintWithDust;
  addHeatMintAuthToExtra(mintWithDust, 10 * C, 1 * C);
  addHeatDustToExtra(mintWithDust, dust);
  TEST(!settles(spendLegacyHeat(paidHeat, mintWithDust), v11Height) && err.find("on a mint") != std::string::npos);

  // The coinbase may not carry it.
  Block coinbaseBlock{};
  coinbaseBlock.majorVersion = BLOCK_MAJOR_VERSION_11;
  coinbaseBlock.minorVersion = BLOCK_MINOR_VERSION_1;
  coinbaseBlock.timestamp = 1;
  coinbaseBlock.baseTransaction.version = TRANSACTION_VERSION_2;
  coinbaseBlock.baseTransaction.inputs.push_back(BaseInput{v11Height});
  coinbaseBlock.baseTransaction.unlockTime = v11Height + VaultCoreTestAccess::coinbaseUnlockWindow(t.chain);
  coinbaseBlock.baseTransaction.outputs.push_back(keyOut(C));
  TEST(VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseBlock, v11Height));
  coinbaseBlock.baseTransaction.extra = dustExtra({dust});
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseBlock, v11Height));

  // Push credits the reserve from v11 only; pop takes it back.
  const uint64_t reserveBefore = t.chain.getAuntPolHearthHeatReserve();
  auto v12Block = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {keyOut(C)}, dustExtra({dust})), v11Height,
                                                 BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, v12Block));
  TEST(t.chain.getAuntPolHearthHeatReserve() == reserveBefore + dust);
  VaultCoreTestAccess::popTx(t.chain, v12Block);
  TEST(t.chain.getAuntPolHearthHeatReserve() == reserveBefore);
  auto v11Block = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {keyOut(C)}, dustExtra({dust})), v10Height,
                                                 BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::pushTx(t.chain, v11Block));
  TEST(t.chain.getAuntPolHearthHeatReserve() == reserveBefore);
  VaultCoreTestAccess::popTx(t.chain, v11Block);
}

// Plan 2026-12-08 Phase 0: from v11 every output later spent in a ring of its
// amount is a note of its asset: key outputs and swap-receive commitments are
// XFG notes, HEAT_TERM commitments are HEAT notes. Positions keep exact amounts.
void testV11NoteOutputsAreOnTheTable() {
  TestChain t("v11_note_outputs", true);
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t v11Height = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 1;
  const uint32_t v10Height = parameters::TESTNET_UPGRADE_HEIGHT_V11;
  const uint64_t heatIn = 2 * C;
  VaultCoreTestAccess::addHeatRingMember(t.chain, heatIn);
  std::string err;
  auto settles = [&](const std::vector<TransactionOutput>& outputs, uint32_t height, bool spendHeat = false) {
    Transaction tx = settlementTx({10 * C}, outputs, {});
    if (spendHeat) {
      TransactionInputCommitmentSpend in{};
      in.amount = heatIn;
      in.outputIndexes = {0};
      tx.inputs.push_back(in);
    }
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    err.clear();
    return t.chain.validateSettlement(tx, height, scratch, flows, fee, err);
  };
  auto offTable = [&]() { return err.find("is not a note of its asset") != std::string::npos; };

  TEST(settles({keyOut(3 * C), keyOut(C / 10), keyOut(1000)}, v11Height));
  TEST(!settles({keyOut(2 * C)}, v11Height) && offTable());
  TEST(!settles({keyOut(3 * C), keyOut(999)}, v11Height) && offTable());
  TEST(settles({keyOut(2 * C)}, v10Height));

  const uint32_t swapReceive = parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG;
  TEST(settles({commitmentOut(3 * C, swapReceive)}, v11Height));
  TEST(!settles({commitmentOut(3 * C + 1, swapReceive)}, v11Height) && offTable());

  TEST(settles({commitmentOut(C, parameters::HEAT_TERM), commitmentOut(C, parameters::HEAT_TERM)}, v11Height, true));
  TEST(!settles({commitmentOut(heatIn, parameters::HEAT_TERM)}, v11Height, true) && offTable());
  TEST(settles({commitmentOut(heatIn, parameters::HEAT_TERM)}, v10Height, true));

  // An escrow and a multisignature output are positions: exact amounts stand.
  TransactionOutput escrow;
  escrow.amount = 2 * C + 1;
  escrow.target = TransactionOutputSwapEscrow{};
  TEST(settles({escrow}, v11Height));
  TransactionOutput multisig;
  multisig.amount = 2 * C + 1;
  multisig.target = MultisignatureOutput{};
  TEST(settles({multisig}, v11Height));

  // Only listed targets escape the rule: a plain commitment (term 0, HEAT) is a
  // HEAT note, and a target with no listed meaning is refused at any amount.
  TEST(!settles({commitmentOut(heatIn, parameters::TERM_REGULAR)}, v11Height, true) && offTable());
  TransactionOutput unified;
  unified.amount = 3 * C;
  unified.target = TransactionOutputUnified{};
  TEST(!settles({unified}, v11Height) && offTable());
  TransactionOutput order;
  order.amount = 3 * C;
  order.target = TransactionOutputOrder{};
  TEST(!settles({order}, v11Height) && offTable());
  TEST(settles({commitmentOut(3 * C, parameters::DEPOSIT_TERM_POOL_XFG)}, v11Height) || !offTable());
  TEST(settles({commitmentOut(heatIn, t.currency.depositMinTerm())}, v11Height, true) || !offTable());
}

// Plan 2026-12-08 Phase 0: from v11 the minimum fee is max(0.0008 XFG, 0.0001
// XFG per output), enforced by blocks as well as the pool. A fusion paying its
// input total as notes pays none.
void testV11FeeFloorPerOutput() {
  TestChain t("v11_fee_floor", true);
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint64_t flat = parameters::MINIMUM_FEE_8KH;
  const uint64_t perOutput = parameters::MINIMUM_FEE_PER_OUTPUT;
  TEST(t.currency.minimumFee(BLOCK_MAJOR_VERSION_11, 3) == flat);
  TEST(t.currency.minimumFee(BLOCK_MAJOR_VERSION_11, 8) == flat);
  TEST(t.currency.minimumFee(BLOCK_MAJOR_VERSION_11, 20) == 20 * perOutput);
  TEST(t.currency.minimumFee(BLOCK_MAJOR_VERSION_10, 20) == flat);

  const Transaction wide = settlementTx({21 * C}, std::vector<TransactionOutput>(20, keyOut(C)), {});
  const size_t wideSize = getObjectBinarySize(wide);
  TEST(t.chain.paysMinimumFee(wide, wideSize, 20 * perOutput, BLOCK_MAJOR_VERSION_11));
  TEST(!t.chain.paysMinimumFee(wide, wideSize, 20 * perOutput - 1, BLOCK_MAJOR_VERSION_11));
  TEST(!t.chain.paysMinimumFee(wide, wideSize, 0, BLOCK_MAJOR_VERSION_11));
  TEST(t.chain.paysMinimumFee(wide, wideSize, 0, BLOCK_MAJOR_VERSION_10));

  // 14 inputs of 1 XFG: the digit split is {10, 4}, the note split {10, 3, 1}.
  const std::vector<uint64_t> fourteenOnes(parameters::FUSION_TX_MIN_INPUT_COUNT + 2, C);
  const Transaction noteFusion = settlementTx(fourteenOnes, {keyOut(C), keyOut(3 * C), keyOut(10 * C)}, {});
  TEST(t.currency.isFusionTransaction(noteFusion, BLOCK_MAJOR_VERSION_11));
  TEST(t.chain.paysMinimumFee(noteFusion, getObjectBinarySize(noteFusion), 0, BLOCK_MAJOR_VERSION_11));
  // Before v11 a fusion is the digit split; old nodes judge it so.
  TEST(!t.currency.isFusionTransaction(noteFusion, BLOCK_MAJOR_VERSION_10));
  const Transaction digitFusion = settlementTx(fourteenOnes, {keyOut(4 * C), keyOut(10 * C)}, {});
  TEST(t.currency.isFusionTransaction(digitFusion, BLOCK_MAJOR_VERSION_10));
  TEST(!t.currency.isFusionTransaction(digitFusion, BLOCK_MAJOR_VERSION_11));
  const Transaction offByOne = settlementTx(fourteenOnes, {keyOut(C), keyOut(3 * C), keyOut(10 * C - 1000)}, {});
  TEST(!t.currency.isFusionTransaction(offByOne, BLOCK_MAJOR_VERSION_11));
  TEST(!t.chain.paysMinimumFee(offByOne, getObjectBinarySize(offByOne), 0, BLOCK_MAJOR_VERSION_11));
  // Inputs whose total is no whole number of notes cannot fuse without a fee.
  const std::vector<uint64_t> withRemainder(parameters::FUSION_TX_MIN_INPUT_COUNT + 2, C + 1);
  const Transaction remainderFusion = settlementTx(withRemainder, {keyOut(C), keyOut(3 * C), keyOut(10 * C)}, {});
  TEST(!t.currency.isFusionTransaction(remainderFusion, BLOCK_MAJOR_VERSION_11));
  // Inputs claiming a total near 2^64 must not make the check build its split,
  // and a sum that wraps is no fusion.
  const std::vector<uint64_t> huge(parameters::FUSION_TX_MIN_INPUT_COUNT, UINT64_MAX / 16);
  TEST(!t.currency.isFusionTransaction(huge, {10000000000ULL}, 0, BLOCK_MAJOR_VERSION_11));
  // Eleven inputs of 1000 and one of 2^64 - 8000 wrap to a total of 3000, which
  // the output {3000} would split exactly.
  std::vector<uint64_t> wrapping(parameters::FUSION_TX_MIN_INPUT_COUNT - 1, 1000);
  wrapping.push_back(0 - uint64_t(8000));
  TEST(!t.currency.isFusionTransaction(wrapping, {3000}, 0, BLOCK_MAJOR_VERSION_11));
  TEST(!t.currency.isFusionTransaction(wrapping, {3000}, 0, BLOCK_MAJOR_VERSION_10));
}

// The epoch oracle reads 900 end-of-block spots. The history kept only
// MAX_ROLLBACK_HISTORY + 8, sized for the old 8-block mean, so a rollback
// deeper than 108 blocks left the epoch median short of a full window and the
// node priced the re-pushed blocks differently from every other node.
void testSpotHistoryCoversDeepestRollback() {
  TestChain t("spot_depth");
  TestChain fresh("spot_depth_fresh");
  TEST(t.ok && fresh.ok);
  const uint32_t rollback = static_cast<uint32_t>(VaultCoreTestAccess::maxRollbackHistory());
  const uint32_t tip = static_cast<uint32_t>(parameters::EPOCH_DURATION_BLOCKS) + rollback;
  const uint32_t resumeHeight = tip - rollback + 1;
  auto risingSpot = [](uint32_t height) { return parameters::COIN / 8 + uint64_t(height) * 100; };
  for (uint32_t h = 1; h <= tip; ++h) VaultCoreTestAccess::recordBlockSpot(t.chain, h, risingSpot(h));
  for (uint32_t h = tip; h >= resumeHeight; --h) VaultCoreTestAccess::dropBlockSpot(t.chain, h);
  for (uint32_t h = 1; h < resumeHeight; ++h) VaultCoreTestAccess::recordBlockSpot(fresh.chain, h, risingSpot(h));
  const uint64_t freshPrice = VaultCoreTestAccess::oraclePriceBefore(fresh.chain, resumeHeight);
  TEST(freshPrice < risingSpot(resumeHeight - 8));
  TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, resumeHeight) == freshPrice);
}

AccountPublicAddress newMinerAddress() {
  AccountPublicAddress address;
  KeyPair spend = generateKeyPair(), view = generateKeyPair();
  address.spendPublicKey = spend.publicKey;
  address.viewPublicKey = view.publicKey;
  return address;
}

// Built the way core::get_block_template builds one, so pushBlock sees what a
// node's own miner would hand it.
Block nextBlockTemplate(TestChain& t, const AccountPublicAddress& miner, bool payRemint,
                        uint64_t fee = 0, const std::vector<Crypto::Hash>& transactionHashes = {}) {
  Blockchain& chain = t.chain;
  const uint32_t height = chain.getCurrentBlockchainHeight();
  Block b = boost::value_initialized<Block>();
  b.majorVersion = chain.getBlockMajorVersionForHeight(height);
  b.minorVersion = BLOCK_MINOR_VERSION_0;
  b.previousBlockHash = chain.getTailId();
  b.timestamp = chain.getBlockTimestamp(height - 1) + t.currency.difficultyTarget();
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_2) {
    b.parentBlock.majorVersion = BLOCK_MAJOR_VERSION_1;
    b.parentBlock.minorVersion = BLOCK_MINOR_VERSION_0;
    b.parentBlock.transactionCount = 1;
  }
  b.transactionHashes = transactionHashes;
  uint64_t remint = 0;
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    b.hearthState = chain.currentHearthState();
    remint = payRemint ? chain.remintDue(height, b.majorVersion) : 0;
  }
  const uint64_t burned = chain.getBurnedXfgAtHeight(height - 1);
  TEST(t.currency.constructMinerTx(b.majorVersion, height, chain.getCurrentCumulativeBlocksizeLimit() / 2,
                                   chain.getCoinsInCirculation(), 0, fee, miner, b.baseTransaction,
                                   BinaryArray(), 1, burned, 0, remint));
  return b;
}

bool solveBlock(TestChain& t, Block& b) {
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_2) {
    TransactionExtraMergeMiningTag tag = boost::value_initialized<TransactionExtraMergeMiningTag>();
    if (!get_aux_block_header_hash(b, tag.merkleRoot)) return false;
    b.parentBlock.baseTransaction.extra.clear();
    if (!appendMergeMiningTagToExtra(b.parentBlock.baseTransaction.extra, tag)) return false;
  }
  const difficulty_type difficulty = t.chain.getDifficultyForNextBlock();
  Crypto::cn_context context;
  Crypto::Hash proofOfWork;
  bool solved = false;
  for (uint32_t nonce = 0; nonce < 1000000 && !solved; ++nonce) {
    b.nonce = nonce;
    solved = t.currency.checkProofOfWork(context, b, difficulty, proofOfWork);
  }
  return solved;
}

bool mineAndConnect(TestChain& t, Block b) {
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  return solveBlock(t, b) && t.chain.addNewBlock(b, bvc) && bvc.m_added_to_main_chain && !bvc.m_verification_failed;
}

bool mineUpTo(TestChain& t, const AccountPublicAddress& miner, uint32_t nextHeight) {
  while (t.chain.getCurrentBlockchainHeight() < nextHeight) {
    if (!mineAndConnect(t, nextBlockTemplate(t, miner, true))) return false;
  }
  return true;
}

// A testnet chain mined by real block templates through v11: every v11
// coinbase is all notes and every block connects.
void testChainMinesThroughV11() {
  TestChain t("mine_through_v11", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t firstV11 = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  // The pool asks the chain for the next block's floor; before v11 there is
  // none beyond the pool's flat 0.0008 XFG. Its signatures are empty bytes, so the
  // pool refuses each transaction; only the fee flag tells which rule did.
  const uint64_t twentyNotesFloor = 20 * parameters::MINIMUM_FEE_PER_OUTPUT;
  auto poolRefusesForFee = [&](uint64_t fee) {
    Transaction tx = settlementTx({20 * parameters::COIN + fee},
                                  std::vector<TransactionOutput>(20, keyOut(parameters::COIN)), {});
    for (const TransactionInput& input : tx.inputs)
      tx.signatures.emplace_back(boost::get<KeyInput>(input).outputIndexes.size());
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    t.pool.add_tx(tx, getObjectHash(tx), toBinaryArray(tx).size(), tvc, false, t.chain.getCurrentBlockchainHeight());
    return tvc.m_tx_fee_too_small;
  };
  TEST(!poolRefusesForFee(twentyNotesFloor - 1));
  TEST(poolRefusesForFee(parameters::MINIMUM_FEE_8KH - 1));
  TEST(mineUpTo(t, miner, firstV11 + 3));
  TEST(poolRefusesForFee(twentyNotesFloor - 1));
  TEST(!poolRefusesForFee(twentyNotesFloor));
  for (uint32_t height = firstV11; height < firstV11 + 3; ++height) {
    TEST(t.chain.getBlockMajorVersionForHeight(height) == BLOCK_MAJOR_VERSION_11);
  }
  Block next = nextBlockTemplate(t, miner, true);
  TEST(next.majorVersion == BLOCK_MAJOR_VERSION_11);
  TEST(t.chain.coinbasePaysMinerNoteSplit(next.baseTransaction, 0));
  next.baseTransaction.outputs[0].amount += 1;
  TEST(!mineAndConnect(t, next));
}

// pushBlock enforces the v11 floor itself. A block carrying a real spend that
// pays the flat fee for more outputs than it covers is refused; the same input
// paying the floor connects. The pool takes the cheap spend only as part of a
// received block, the way a peer's block would bring it.
void testV11BlockRefusesSpendBelowTheFloor() {
  TestChain t("v11_block_floor", true);
  TEST(t.ok);
  AccountBase miner;
  miner.generate();
  const AccountPublicAddress minerAddress = miner.getAccountKeys().address;
  const uint32_t firstV11 = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  TEST(mineUpTo(t, minerAddress, firstV11 + 3));

  Block funding;
  TEST(t.chain.getBlockByHash(t.chain.getBlockIdByHeight(firstV11), funding));
  const Transaction& coinbase = funding.baseTransaction;
  std::vector<uint32_t> globalIndexes;
  TEST(t.chain.getTransactionOutputGlobalIndexes(getObjectHash(coinbase), globalIndexes));
  TransactionSourceEntry source;
  source.amount = coinbase.outputs[0].amount;
  source.realTransactionPublicKey = getTransactionPublicKeyFromExtra(coinbase.extra);
  source.realOutputIndexInTransaction = 0;
  source.outputs.push_back({globalIndexes[0], boost::get<KeyOutput>(coinbase.outputs[0].target).key});
  source.realOutput = 0;

  const AccountPublicAddress recipient = newMinerAddress();
  auto spendTo = [&](const std::vector<uint64_t>& amounts) {
    std::vector<TransactionDestinationEntry> destinations;
    for (uint64_t amount : amounts) destinations.emplace_back(amount, recipient);
    Transaction tx;
    Crypto::SecretKey txKey;
    const uint32_t height = t.chain.getCurrentBlockchainHeight();
    TEST(constructTransaction(miner.getAccountKeys(), {source}, destinations, {}, 0, {}, tx, 0, t.log, txKey,
                              t.currency.janusBaseRequiredAtHeight(height)));
    return tx;
  };
  auto addToPool = [&](const Transaction& tx, bool keptByBlock) {
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    t.pool.add_tx(tx, getObjectHash(tx), toBinaryArray(tx).size(), tvc, keptByBlock, t.chain.getCurrentBlockchainHeight());
    return tvc;
  };

  const uint64_t flatFee = parameters::MINIMUM_FEE_8KH;
  std::vector<uint64_t> cheapNotes;
  TEST(splitIntoNotes(AssetType::XFG, source.amount - flatFee, cheapNotes) == 0);
  TEST(t.currency.minimumFee(BLOCK_MAJOR_VERSION_11, cheapNotes.size()) > flatFee);
  const Transaction cheap = spendTo(cheapNotes);
  TEST(addToPool(cheap, false).m_tx_fee_too_small);
  TEST(addToPool(cheap, true).m_added_to_pool);
  Block refused = nextBlockTemplate(t, minerAddress, true, flatFee);
  refused.transactionHashes.push_back(getObjectHash(cheap));
  TEST(!mineAndConnect(t, refused));

  Transaction removed;
  size_t removedSize = 0;
  uint64_t removedFee = 0;
  t.pool.take_tx(getObjectHash(cheap), removed, removedSize, removedFee);
  XfgChange paying;
  TEST(settleXfgChange(t.currency, source.amount, 0, 0, BLOCK_MAJOR_VERSION_11, paying));
  const Transaction floorPaying = spendTo(paying.amounts);
  TEST(addToPool(floorPaying, false).m_added_to_pool);
  Block connected = nextBlockTemplate(t, minerAddress, true, paying.fee);
  connected.transactionHashes.push_back(getObjectHash(floorPaying));
  TEST(mineAndConnect(t, connected));
}

// Builds a chain holding two outputs each of two amounts no other output has,
// made before v11 while the note rule still lets a wallet pay any amount.
class LegacyCapChain {
public:
  static constexpr uint64_t kFirstAmount = 1234567;
  static constexpr uint64_t kSecondAmount = 2345678;

  TestChain t;
  AccountBase miner;
  AccountPublicAddress address;
  Transaction creation;
  size_t nextFunding = 2;

  explicit LegacyCapChain(const std::string& tag) : t(tag, true) {
    miner.generate();
    address = miner.getAccountKeys().address;
  }

  bool createUniqueOutputs() {
    if (!t.ok || !mineUpTo(t, address, 1 + t.currency.minedMoneyUnlockWindow() + 3)) return false;
    std::vector<TransactionSourceEntry> sources = coinbaseSources(1);
    const uint64_t uniqueTotal = 2 * kFirstAmount + 2 * kSecondAmount;
    XfgChange change;
    if (!settleXfgChange(t.currency, sumOf(sources) - uniqueTotal, 4, 0, BLOCK_MAJOR_VERSION_11, change)) return false;
    std::vector<uint64_t> amounts = {kFirstAmount, kFirstAmount, kSecondAmount, kSecondAmount};
    amounts.insert(amounts.end(), change.amounts.begin(), change.amounts.end());
    creation = build(sources, amounts, address);
    return connect(creation, change.fee);
  }

  // Spends the `nth` output of `amount` in the creation transaction (a wallet
  // shuffles outputs), with a coinbase's outputs beside it.
  Transaction spendUnique(uint64_t amount, size_t nth) {
    std::vector<TransactionSourceEntry> sources = coinbaseSources(nextFunding++);
    size_t outputIndex = 0;
    for (size_t i = 0, seen = 0; i < creation.outputs.size(); ++i) {
      if (creation.outputs[i].amount == amount && seen++ == nth) outputIndex = i;
    }
    sources.push_back(sourceOf(creation, outputIndex));
    XfgChange change;
    spendFee = 0;
    if (!settleXfgChange(t.currency, sumOf(sources), 0, 0, BLOCK_MAJOR_VERSION_11, change)) return Transaction{};
    spendFee = change.fee;
    return build(sources, change.amounts, newMinerAddress());
  }

  tx_verification_context addToPool(const Transaction& tx, bool keptByBlock) {
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    t.pool.add_tx(tx, getObjectHash(tx), toBinaryArray(tx).size(), tvc, keptByBlock, t.chain.getCurrentBlockchainHeight());
    return tvc;
  }

  bool connectBlockWith(const Transaction& tx, uint64_t fee) {
    Block b = nextBlockTemplate(t, address, true, fee);
    b.transactionHashes.push_back(getObjectHash(tx));
    return mineAndConnect(t, b);
  }

  bool connect(const Transaction& tx, uint64_t fee) {
    return addToPool(tx, false).m_added_to_pool && connectBlockWith(tx, fee);
  }

  uint64_t spendFee = 0;

  std::vector<TransactionSourceEntry> coinbaseSources(size_t height) {
    Block block;
    std::vector<TransactionSourceEntry> sources;
    if (!t.chain.getBlockByHash(t.chain.getBlockIdByHeight(static_cast<uint32_t>(height)), block)) return sources;
    for (size_t i = 0; i < block.baseTransaction.outputs.size(); ++i) {
      sources.push_back(sourceOf(block.baseTransaction, i));
    }
    return sources;
  }

  TransactionSourceEntry sourceOf(const Transaction& tx, size_t outputIndex) {
    std::vector<uint32_t> globalIndexes;
    t.chain.getTransactionOutputGlobalIndexes(getObjectHash(tx), globalIndexes);
    TransactionSourceEntry source;
    source.amount = tx.outputs[outputIndex].amount;
    source.realTransactionPublicKey = getTransactionPublicKeyFromExtra(tx.extra);
    source.realOutputIndexInTransaction = outputIndex;
    source.outputs.push_back({globalIndexes[outputIndex], boost::get<KeyOutput>(tx.outputs[outputIndex].target).key});
    source.realOutput = 0;
    return source;
  }

  static uint64_t sumOf(const std::vector<TransactionSourceEntry>& sources) {
    uint64_t total = 0;
    for (const auto& source : sources) total += source.amount;
    return total;
  }

  Transaction build(const std::vector<TransactionSourceEntry>& sources, const std::vector<uint64_t>& amounts,
                    const AccountPublicAddress& recipient) {
    std::vector<TransactionDestinationEntry> destinations;
    for (uint64_t amount : amounts) destinations.emplace_back(amount, recipient);
    Transaction tx;
    Crypto::SecretKey txKey;
    const uint32_t height = t.chain.getCurrentBlockchainHeight();
    constructTransaction(miner.getAccountKeys(), sources, destinations, {}, 0, {}, tx, 0, t.log, txKey,
                         t.currency.janusBaseRequiredAtHeight(height));
    return tx;
  }
};

// The cap, end to end: a second spend of an index whose outputs are all spoken
// for is refused at v11, accepted before it, and accepted again once the extra
// spend is gone. A forged key image cannot be signed, so the extra spend is
// recorded through the test access class; every other step is production code.
void testLegacySpendCapRefusesExcessSpendAtV11() {
  LegacyCapChain c("legacy_cap_v11");
  TEST(c.createUniqueOutputs());
  const SpendIndex first{SpendIndexKind::Key, AssetType::XFG, LegacyCapChain::kFirstAmount};
  const SpendIndex second{SpendIndexKind::Key, AssetType::XFG, LegacyCapChain::kSecondAmount};
  const uint32_t firstV11 = c.t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  TEST(mineUpTo(c.t, c.address, firstV11 + 3));
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain).spentCount(first) == 0);

  const Transaction firstSpend = c.spendUnique(LegacyCapChain::kFirstAmount, 0);
  const uint64_t firstFee = c.spendFee;
  const Transaction secondSpend = c.spendUnique(LegacyCapChain::kFirstAmount, 1);
  const uint64_t secondFee = c.spendFee;
  TEST(!firstSpend.inputs.empty() && !secondSpend.inputs.empty());

  const LegacySpendCap beforeFirstSpend = VaultCoreTestAccess::legacyCap(c.t.chain);
  const uint32_t heightBeforeFirstSpend = c.t.chain.getCurrentBlockchainHeight();
  TEST(c.connect(firstSpend, firstFee));
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain).spentCount(first) == 1);

  // Two outputs, one spent and one counted against it by someone else: the
  // last output's spend is a third key image in a two-output index.
  VaultCoreTestAccess::addLegacySpend(c.t.chain, first);
  TEST(c.addToPool(secondSpend, false).m_verification_failed);
  TEST(c.addToPool(secondSpend, true).m_added_to_pool);
  TEST(!c.connectBlockWith(secondSpend, secondFee));
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain).spentCount(first) == 2);

  VaultCoreTestAccess::removeLegacySpend(c.t.chain, first);
  TEST(c.connectBlockWith(secondSpend, secondFee));
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain).spentCount(first) == 2);

  // A reorg takes the counts back exactly, and a replay from genesis rebuilds them.
  const LegacySpendCap afterBothSpends = VaultCoreTestAccess::legacyCap(c.t.chain);
  TEST(!(afterBothSpends == beforeFirstSpend));
  c.t.chain.rebuildCache();
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain) == afterBothSpends);
  TEST(c.t.chain.rollbackBlockchainTo(heightBeforeFirstSpend - 1));
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain) == beforeFirstSpend);
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain).spentCount(second) == 0);
}

// The template never holds two transactions that cannot both connect: each
// fits beside the chain, together they do not.
void testBlockTemplateKeepsLegacySpendCap() {
  LegacyCapChain c("legacy_cap_template");
  TEST(c.createUniqueOutputs());
  const SpendIndex second{SpendIndexKind::Key, AssetType::XFG, LegacyCapChain::kSecondAmount};
  const uint32_t firstV11 = c.t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  TEST(mineUpTo(c.t, c.address, firstV11 + 3));
  const Transaction one = c.spendUnique(LegacyCapChain::kSecondAmount, 0);
  const Transaction other = c.spendUnique(LegacyCapChain::kSecondAmount, 1);
  VaultCoreTestAccess::addLegacySpend(c.t.chain, second);
  TEST(c.addToPool(one, false).m_added_to_pool);
  TEST(c.addToPool(other, false).m_added_to_pool);

  Block candidate = nextBlockTemplate(c.t, c.address, true);
  size_t totalSize = 0;
  uint64_t fee = 0;
  uint32_t height = c.t.chain.getCurrentBlockchainHeight();
  const size_t limit = c.t.chain.getCurrentCumulativeBlocksizeLimit();
  TEST(c.t.pool.fill_block_template(candidate, limit / 2, limit, c.t.chain.getCoinsInCirculation(), totalSize, fee, height));
  TEST(candidate.transactionHashes.size() == 1);

  Block mined = nextBlockTemplate(c.t, c.address, true, fee);
  mined.transactionHashes = candidate.transactionHashes;
  TEST(mineAndConnect(c.t, mined));
  VaultCoreTestAccess::removeLegacySpend(c.t.chain, second);
}

// Before v11 the same excess connects: the cap starts with the fork.
void testLegacySpendCapOffBeforeV11() {
  LegacyCapChain c("legacy_cap_pre_v11");
  TEST(c.createUniqueOutputs());
  const SpendIndex first{SpendIndexKind::Key, AssetType::XFG, LegacyCapChain::kFirstAmount};
  TEST(c.t.chain.getBlockMajorVersionForHeight(c.t.chain.getCurrentBlockchainHeight()) < BLOCK_MAJOR_VERSION_11);
  const Transaction firstSpend = c.spendUnique(LegacyCapChain::kFirstAmount, 0);
  const uint64_t firstFee = c.spendFee;
  const Transaction secondSpend = c.spendUnique(LegacyCapChain::kFirstAmount, 1);
  const uint64_t secondFee = c.spendFee;
  TEST(c.connect(firstSpend, firstFee));
  VaultCoreTestAccess::addLegacySpend(c.t.chain, first);
  TEST(c.connect(secondSpend, secondFee));
  TEST(VaultCoreTestAccess::legacyCap(c.t.chain).spentCount(first) == 3);
}

// Commitment indexes keep their ring-spendable output counts as outputs are
// pushed and popped. Pool markers never count; a coinbase-minted commitment or
// a DIGM output counts only when a block before v11 made it.
void testLegacySpendCapCountsOnlyRingSpendableCommitments() {
  TestChain t("legacy_cap_commitments", true);
  TEST(t.ok);
  const uint64_t amount = 11 * parameters::COIN;
  const uint32_t cdTerm = t.currency.depositMinTerm();
  auto commitmentOut = [&](uint32_t term) {
    TransactionOutputNote target{};
    target.term = term;
    target.key = generateKeyPair().publicKey;
    TransactionOutput out;
    out.amount = amount;
    out.target = target;
    return out;
  };
  auto eligible = [&](AssetType asset) {
    return VaultCoreTestAccess::legacyCap(t.chain).eligibleCommitments(asset, amount);
  };
  const LegacySpendCap empty = VaultCoreTestAccess::legacyCap(t.chain);

  Transaction minted = settlementTx({}, {commitmentOut(parameters::HEAT_TERM), commitmentOut(cdTerm),
                                          commitmentOut(parameters::DEPOSIT_TERM_LP),
                                          commitmentOut(parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG),
                                          commitmentOut(parameters::DEPOSIT_TERM_POOL_XFG),
                                          commitmentOut(parameters::DEPOSIT_TERM_POOL_HEAT)}, {});
  minted.inputs.clear();
  auto userBlock = VaultCoreTestAccess::blockWith(minted, 2000, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, userBlock));
  TEST(eligible(AssetType::HEAT) == 2);
  TEST(eligible(AssetType::LP) == 1);
  TEST(eligible(AssetType::XFG) == 1);

  Transaction coinbaseMint = settlementTx({}, {commitmentOut(parameters::HEAT_TERM), commitmentOut(parameters::DIGM_TERM)}, {});
  coinbaseMint.inputs.clear();
  auto v12Coinbase = VaultCoreTestAccess::coinbaseBlockWith(coinbaseMint, 2001, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushCoinbaseTx(t.chain, v12Coinbase));
  TEST(eligible(AssetType::HEAT) == 2);

  Transaction digmFromUser = settlementTx({}, {commitmentOut(parameters::DIGM_TERM)}, {});
  digmFromUser.inputs.clear();
  auto v12Digm = VaultCoreTestAccess::blockWith(digmFromUser, 2002, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, v12Digm));
  TEST(eligible(AssetType::HEAT) == 2);

  // A coinbase before v11 mints outputs that no ring can spend from v11: they are retired, not eligible.
  Transaction oldCoinbaseMint = settlementTx({}, {commitmentOut(parameters::HEAT_TERM), commitmentOut(parameters::DIGM_TERM)}, {});
  oldCoinbaseMint.outputs[0].amount = amount;
  oldCoinbaseMint.inputs.clear();
  oldCoinbaseMint.extra = {0x01};
  auto v10Coinbase = VaultCoreTestAccess::coinbaseBlockWith(oldCoinbaseMint, 2003, BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::pushCoinbaseTx(t.chain, v10Coinbase));
  TEST(eligible(AssetType::HEAT) == 2);

  // The index a ring would use holds only a pool marker: nothing there can be spent.
  const uint64_t markerAmount = 13 * parameters::COIN;
  Transaction markerOnly = settlementTx({}, {commitmentOut(parameters::DEPOSIT_TERM_POOL_XFG)}, {});
  markerOnly.outputs[0].amount = markerAmount;
  markerOnly.inputs.clear();
  auto markerBlock = VaultCoreTestAccess::blockWith(markerOnly, 2004, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, markerBlock));
  TransactionInputCommitmentSpend markerSpend{};
  markerSpend.amount = markerAmount;
  markerSpend.outputIndexes = {0};
  markerSpend.keyImage.data[0] = 0x71;
  Transaction spendsMarker = settlementTx({}, {}, {});
  spendsMarker.inputs.clear();
  spendsMarker.inputs.push_back(markerSpend);
  TEST(!VaultCoreTestAccess::legacyCapAdmits(t.chain, spendsMarker, BLOCK_MAJOR_VERSION_11));
  TEST(VaultCoreTestAccess::legacyCapAdmits(t.chain, spendsMarker, BLOCK_MAJOR_VERSION_10));

  // Spends fill the HEAT index of `amount` (2 spendable outputs) and no more.
  auto heatSpend = [&](uint8_t tag) {
    TransactionInputCommitmentSpend in{};
    in.amount = amount;
    in.outputIndexes = {0};
    in.keyImage.data[0] = tag;
    Transaction tx = settlementTx({}, {}, {});
    tx.inputs.clear();
    tx.inputs.push_back(in);
    tx.version = TRANSACTION_VERSION_2;
    tx.signatures.assign(1, std::vector<Crypto::Signature>(1));
    return tx;
  };
  const SpendIndex heatIndex{SpendIndexKind::Commitment, AssetType::HEAT, amount};
  std::vector<decltype(VaultCoreTestAccess::blockWith(Transaction{}, 0, 0))> spendBlocks;
  for (uint8_t tag = 1; tag <= 2; ++tag) {
    TEST(VaultCoreTestAccess::legacyCapAdmits(t.chain, heatSpend(tag), BLOCK_MAJOR_VERSION_11));
    spendBlocks.push_back(VaultCoreTestAccess::blockWith(heatSpend(tag), 2010 + tag, BLOCK_MAJOR_VERSION_11));
    TEST(VaultCoreTestAccess::pushTx(t.chain, spendBlocks.back()));
  }
  TEST(VaultCoreTestAccess::legacyCap(t.chain).spentCount(heatIndex) == 2);
  TEST(!VaultCoreTestAccess::legacyCapAdmits(t.chain, heatSpend(3), BLOCK_MAJOR_VERSION_11));
  TEST(VaultCoreTestAccess::legacyCapAdmits(t.chain, heatSpend(3), BLOCK_MAJOR_VERSION_10));

  // Popping everything restores the empty state.
  for (size_t i = spendBlocks.size(); i-- > 0;) VaultCoreTestAccess::popTx(t.chain, spendBlocks[i]);
  VaultCoreTestAccess::popTx(t.chain, markerBlock);
  VaultCoreTestAccess::popCoinbaseTx(t.chain, v10Coinbase);
  VaultCoreTestAccess::popTx(t.chain, v12Digm);
  VaultCoreTestAccess::popCoinbaseTx(t.chain, v12Coinbase);
  VaultCoreTestAccess::popTx(t.chain, userBlock);
  TEST(VaultCoreTestAccess::legacyCap(t.chain) == empty);
}

// Burns made before v11 are refused by every ring from v11 on, so they leave
// the spend cap's denominator, except as many as key images spent before v11
// may already have consumed. Popping every block restores the counters exactly.
void testLegacySpendCapRetiresPreHeatwaveBurns() {
  TestChain t("legacy_cap_retired_burns", true);
  TEST(t.ok);
  const uint64_t amount = 11 * parameters::COIN;
  const LegacySpendCap empty = VaultCoreTestAccess::legacyCap(t.chain);
  auto eligible = [&] {
    return VaultCoreTestAccess::legacyCap(t.chain).eligibleCommitments(AssetType::HEAT, amount);
  };

  Transaction oldBurns = settlementTx({}, {commitmentOut(amount, parameters::HEAT_TERM),
                                            commitmentOut(amount, parameters::HEAT_TERM)}, {});
  oldBurns.inputs.clear();
  auto oldBurnBlock = VaultCoreTestAccess::blockWith(oldBurns, 3100, BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::pushTx(t.chain, oldBurnBlock));
  TEST(eligible() == 0);

  Transaction newBurn = settlementTx({}, {commitmentOut(amount, parameters::HEAT_TERM)}, {});
  newBurn.inputs.clear();
  auto newBurnBlock = VaultCoreTestAccess::blockWith(newBurn, 3101, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, newBurnBlock));
  TEST(eligible() == 1);
  const LegacySpendCap beforeAnySpend = VaultCoreTestAccess::legacyCap(t.chain);

  Transaction oldSpend = settlementTx({}, {}, {});
  oldSpend.inputs.clear();
  TransactionInputCommitmentSpend in{};
  in.amount = amount;
  in.outputIndexes = {0};
  in.keyImage.data[0] = 0x31;
  oldSpend.inputs.push_back(in);
  oldSpend.version = TRANSACTION_VERSION_2;
  oldSpend.signatures.assign(1, std::vector<Crypto::Signature>(1));
  auto oldSpendBlock = VaultCoreTestAccess::blockWith(oldSpend, 3102, BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::pushTx(t.chain, oldSpendBlock));
  TEST(eligible() == 2);

  VaultCoreTestAccess::popTx(t.chain, oldSpendBlock);
  TEST(VaultCoreTestAccess::legacyCap(t.chain) == beforeAnySpend);
  TEST(eligible() == 1);
  VaultCoreTestAccess::popTx(t.chain, newBurnBlock);
  VaultCoreTestAccess::popTx(t.chain, oldBurnBlock);
  TEST(VaultCoreTestAccess::legacyCap(t.chain) == empty);
}

// A commitment transfer input pays the full amount of its ring index exactly as
// a commitment spend does, so it counts in the same index: it fills it, is
// refused at v11 once the index is full, counts before v11 without being
// refused, and pops back to the state before it.
void testLegacySpendCapCountsCommitmentTransfers() {
  TestChain t("legacy_cap_transfers", true);
  TEST(t.ok);
  const uint64_t amount = 11 * parameters::COIN;
  Transaction created = settlementTx({}, {commitmentOut(amount, parameters::HEAT_TERM),
                                           commitmentOut(amount, parameters::HEAT_TERM)}, {});
  created.inputs.clear();
  auto creation = VaultCoreTestAccess::blockWith(created, 3000, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, creation));
  const SpendIndex heatIndex{SpendIndexKind::Commitment, AssetType::HEAT, amount};
  const LegacySpendCap afterCreation = VaultCoreTestAccess::legacyCap(t.chain);
  TEST(afterCreation.eligibleCommitments(AssetType::HEAT, amount) == 2);

  auto spendTx = [&](uint8_t tag, bool asTransfer) {
    Transaction tx = settlementTx({}, {}, {});
    tx.inputs.clear();
    if (asTransfer) {
      TransactionInputCommitmentTransfer in{};
      in.amount = amount;
      in.outputIndexes = {0};
      in.keyImage.data[0] = tag;
      in.newTerm = 1;
      tx.inputs.push_back(in);
    } else {
      TransactionInputCommitmentSpend in{};
      in.amount = amount;
      in.outputIndexes = {0};
      in.keyImage.data[0] = tag;
      tx.inputs.push_back(in);
    }
    tx.version = TRANSACTION_VERSION_2;
    tx.signatures.assign(1, std::vector<Crypto::Signature>(1));
    return tx;
  };
  auto admitsAtV11 = [&](const Transaction& tx) {
    return VaultCoreTestAccess::legacyCapAdmits(t.chain, tx, BLOCK_MAJOR_VERSION_11);
  };
  auto spent = [&] { return VaultCoreTestAccess::legacyCap(t.chain).spentCount(heatIndex); };

  // One spend and one transfer fill the two-output index.
  auto spendBlock = VaultCoreTestAccess::blockWith(spendTx(1, false), 3001, BLOCK_MAJOR_VERSION_11);
  auto transferBlock = VaultCoreTestAccess::blockWith(spendTx(2, true), 3002, BLOCK_MAJOR_VERSION_11);
  TEST(admitsAtV11(spendTx(2, true)));
  TEST(VaultCoreTestAccess::pushTx(t.chain, spendBlock));
  TEST(admitsAtV11(spendTx(2, true)));
  TEST(VaultCoreTestAccess::pushTx(t.chain, transferBlock));
  TEST(spent() == 2);
  TEST(!admitsAtV11(spendTx(3, true)));
  TEST(!admitsAtV11(spendTx(3, false)));
  TEST(VaultCoreTestAccess::legacyCapAdmits(t.chain, spendTx(3, true), BLOCK_MAJOR_VERSION_10));
  VaultCoreTestAccess::popTx(t.chain, transferBlock);
  TEST(spent() == 1);
  TEST(admitsAtV11(spendTx(3, true)));
  VaultCoreTestAccess::popTx(t.chain, spendBlock);
  TEST(VaultCoreTestAccess::legacyCap(t.chain) == afterCreation);

  // Transfers alone fill it as well, and a transfer from a v10 block counts.
  auto first = VaultCoreTestAccess::blockWith(spendTx(4, true), 3003, BLOCK_MAJOR_VERSION_11);
  auto second = VaultCoreTestAccess::blockWith(spendTx(5, true), 3004, BLOCK_MAJOR_VERSION_11);
  auto beforeV11 = VaultCoreTestAccess::blockWith(spendTx(6, true), 3005, BLOCK_MAJOR_VERSION_10);
  TEST(VaultCoreTestAccess::pushTx(t.chain, first));
  TEST(VaultCoreTestAccess::pushTx(t.chain, second));
  TEST(!admitsAtV11(spendTx(7, true)));
  TEST(VaultCoreTestAccess::pushTx(t.chain, beforeV11));
  TEST(spent() == 3);
  VaultCoreTestAccess::popTx(t.chain, beforeV11);
  VaultCoreTestAccess::popTx(t.chain, second);
  VaultCoreTestAccess::popTx(t.chain, first);
  TEST(VaultCoreTestAccess::legacyCap(t.chain) == afterCreation);
  VaultCoreTestAccess::popTx(t.chain, creation);
}

// A transaction that fails after its commitment outputs are pushed must leave
// the eligible counts as they were: a node that replays the chain never sees
// the failed transaction, so a raised count would let this node admit a spend
// the rest of the network refuses.
void testFailedPushLeavesLegacySpendCapUnchanged() {
  TestChain t("legacy_cap_failed_push", true);
  TEST(t.ok);
  const uint64_t amount = 11 * parameters::COIN;
  const LegacySpendCap before = VaultCoreTestAccess::legacyCap(t.chain);

  std::vector<uint8_t> depositExtra;
  addLimitDepositToExtra(depositExtra, 1, 5 * parameters::COIN, parameters::ORDER_PRICE_TICK, 100000,
                         hearthOrderId(140), hearthOrderId(141));
  Transaction failing = settlementTx({}, {commitmentOut(amount, parameters::HEAT_TERM),
                                           commitmentOut(amount, parameters::DEPOSIT_TERM_POOL_XFG)}, depositExtra);
  failing.inputs.clear();
  auto block = VaultCoreTestAccess::blockWith(failing, 3100, BLOCK_MAJOR_VERSION_11);

  const uint64_t pendingBefore = VaultCoreTestAccess::pendingXfg(t.chain);
  VaultCoreTestAccess::setPendingXfg(t.chain, UINT64_MAX);
  TEST(!VaultCoreTestAccess::pushTx(t.chain, block));
  VaultCoreTestAccess::setPendingXfg(t.chain, pendingBefore);
  TEST(VaultCoreTestAccess::legacyCap(t.chain) == before);
  TEST(VaultCoreTestAccess::legacyCap(t.chain).eligibleCommitments(AssetType::HEAT, amount) == 0);
}

// The v25 block cache carries the cap. Spend counts injected through the test
// access class cannot be rebuilt from the blocks, so they survive a reload only
// if the cache wrote and read them; the eligible counts come from pushed
// commitment outputs.
void testLegacySpendCapSurvivesBlockCacheRoundTrip() {
  Logging::LoggerGroup log;
  Currency currency = TestChain::configuredCurrency(log, [](CurrencyBuilder& builder) { builder.testnet(true); });
  RealTimeProvider timeProvider;
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("fuego_core_tests_legacy_cap_cache_" + std::to_string(currentProcessId()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const uint64_t amount = 11 * parameters::COIN;
  const SpendIndex keyIndex{SpendIndexKind::Key, AssetType::XFG, 7777};
  const SpendIndex heatIndex{SpendIndexKind::Commitment, AssetType::HEAT, amount};
  struct Node {
    tx_memory_pool pool;
    Blockchain chain;
    Node(const Currency& currency, ITimeProvider& timeProvider, Logging::ILogger& log)
        : pool(currency, chain, timeProvider, log), chain(currency, pool, log, false, false) {}
  };
  LegacySpendCap saved;
  {
    auto node = std::make_unique<Node>(currency, timeProvider, log);
    Blockchain* chain = &node->chain;
    TEST(chain->init(dir.string(), false));
    Transaction created = settlementTx({}, {commitmentOut(amount, parameters::HEAT_TERM),
                                             commitmentOut(amount, parameters::DEPOSIT_TERM_LP)}, {});
    created.inputs.clear();
    auto creation = VaultCoreTestAccess::blockWith(created, 3200, BLOCK_MAJOR_VERSION_11);
    TEST(VaultCoreTestAccess::pushTx(*chain, creation));
    VaultCoreTestAccess::addLegacySpend(*chain, keyIndex);
    VaultCoreTestAccess::addLegacySpend(*chain, heatIndex);
    saved = VaultCoreTestAccess::legacyCap(*chain);
    TEST(saved.eligibleCommitments(AssetType::HEAT, amount) == 1);
    TEST(saved.eligibleCommitments(AssetType::LP, amount) == 1);
    TEST(chain->storeCache());
  }

  Node reloaded(currency, timeProvider, log);
  TEST(reloaded.chain.init(dir.string(), true));
  TEST(VaultCoreTestAccess::legacyCap(reloaded.chain) == saved);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// From v11 a coinbase pays only key outputs: a commitment output would be HEAT,
// CD principal or LP shares with nothing burned behind it.
void testCoinbaseMintsOnlyKeyOutputsFromV11() {
  TestChain t("coinbase_outputs");
  TEST(t.ok);
  auto coinbaseWithOutput = [&](uint8_t majorVersion, const TransactionOutput& out) {
    const uint32_t h = 1;
    Block b{};
    b.majorVersion = majorVersion;
    b.minorVersion = BLOCK_MINOR_VERSION_1;
    b.timestamp = 1;
    b.baseTransaction.version = TRANSACTION_VERSION_2;
    b.baseTransaction.inputs.push_back(BaseInput{h});
    b.baseTransaction.unlockTime = h + VaultCoreTestAccess::coinbaseUnlockWindow(t.chain);
    b.baseTransaction.outputs.push_back(out);
    return b;
  };
  auto keyedCommitmentOut = [](uint32_t term) {
    TransactionOutput out = commitmentOut(50 * parameters::COIN, term);
    Crypto::SecretKey unused;
    Crypto::generate_keys(boost::get<TransactionOutputNote>(out.target).key, unused);
    return out;
  };

  TEST(VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_11, keyOut(50 * parameters::COIN)), 1));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_11, keyedCommitmentOut(parameters::HEAT_TERM)), 1));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_11, keyedCommitmentOut(parameters::DEPOSIT_MIN_TERM)), 1));
  TEST(!VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_11, keyedCommitmentOut(parameters::DEPOSIT_TERM_LP)), 1));
  const std::vector<TransactionOutput> nonKeyOutputs = {
      TransactionOutput{50 * parameters::COIN, MultisignatureOutput{}},
      TransactionOutput{50 * parameters::COIN, TransactionOutputOrder{}},
      TransactionOutput{50 * parameters::COIN, TransactionOutputUnified{}},
      TransactionOutput{50 * parameters::COIN, TransactionOutputSwapEscrow{}},
      keyedCommitmentOut(parameters::DIGM_TERM)};
  for (const TransactionOutput& out : nonKeyOutputs) {
    TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_11, out), 1));
    TEST(!VaultCoreTestAccess::prevalidateCoinbase(t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_12, out), 1));
  }
  TEST(VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_12, keyOut(50 * parameters::COIN)), 1));
  // Pre-v11 replay keeps its original rule.
  TEST(VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_10, legacyCommitmentOut(50 * parameters::COIN, parameters::HEAT_TERM)), 1));
}

// From v11 every note a transaction creates has its own one-time key: two
// outputs to one key share one key image, so only one of them could be spent.
void testV11RefusesTwoOutputsToOneKey() {
  TestChain t("one_key_outputs");
  TEST(t.ok);
  Transaction sameKey = settlementTx({}, {keyOut(3 * parameters::COIN), keyOut(3 * parameters::COIN)}, {});
  boost::get<KeyOutput>(sameKey.outputs[1].target).key = boost::get<KeyOutput>(sameKey.outputs[0].target).key;
  Transaction distinctKeys = sameKey;
  Crypto::SecretKey unused;
  Crypto::generate_keys(boost::get<KeyOutput>(distinctKeys.outputs[1].target).key, unused);
  TEST(boost::get<KeyOutput>(sameKey.outputs[0].target).key == boost::get<KeyOutput>(sameKey.outputs[1].target).key);

  const uint32_t height = VaultCoreTestAccess::m_currency_upgrade_height_v11(t.chain) + 2;
  TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, sameKey, height, BLOCK_MAJOR_VERSION_11));
  TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, sameKey, height, BLOCK_MAJOR_VERSION_12));
  TEST(VaultCoreTestAccess::txOutputsValid(t.chain, distinctKeys, height, BLOCK_MAJOR_VERSION_11));
  TEST(VaultCoreTestAccess::txOutputsValid(t.chain, sameKey, height, BLOCK_MAJOR_VERSION_10));
}

// From v11 a commitment a coinbase created is neither a valid ring member nor a
// decoy the node serves, so one minted before the coinbase rule cannot be spent.
void testCoinbaseCommitmentIsNoRingMemberFromV11() {
  TestChain t("coinbase_ring_member");
  TEST(t.ok);
  CommitmentOutputRef coinbaseMinted{};
  coinbaseMinted.term = parameters::DEPOSIT_TERM_LP;
  coinbaseMinted.transactionIndex = TxIndex{1, 0};
  CommitmentOutputRef regular = coinbaseMinted;
  regular.transactionIndex.transaction = 1;
  TEST(VaultCoreTestAccess::unusableRingMemberFromV11(t.chain, coinbaseMinted));
  TEST(!VaultCoreTestAccess::unusableRingMemberFromV11(t.chain, regular));
}

// From v11 a pending registration whose owner is not a funsa subaddress bound to
// its owner hash (F9) can never confirm, so pool cleanup drops it; the same
// registration owned by a funsa subaddress stays.
// Pool admission settles a transaction against the chain tip through
// checkTransactionSettlement. At a v11 tip a registration owned by a funsa
// subaddress, which meets every owner rule, is still refused for its tag.
void testPoolSettlementRefusesAliasTagAtV11() {
  const uint64_t C = parameters::COIN;
  TestChain t("alias_v11_pool_settlement", true);
  TEST(t.ok);
  TEST(mineUpTo(t, newMinerAddress(), parameters::TESTNET_UPGRADE_HEIGHT_V11 + 2));
  TEST(t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_11);
  AccountBase owner;
  owner.generate();
  const std::string funsaOwner = t.currency.subAddressAsString(owner.getAccountKeys().address);
  uint64_t fee = 0;
  TEST(!t.chain.checkTransactionSettlement(
      settlementTx({2 * C}, {keyOut(C / 10)}, aliasRegistrationExtra(aliasRegistration("poolrefu", funsaOwner, owner))), fee));
  TEST(t.chain.checkTransactionSettlement(settlementTx({2 * C}, {keyOut(C / 10)}, {}), fee));
}

// Block validation and pool admission both settle through validateSettlement
// (checkTransactionSettlement at the tip). The XFG asset and any unknown asset
// are refused there; a HEAT fund of HEAT inputs settles.
void testFundXfgIsRefusedAtV11() {
  const uint64_t C = parameters::COIN;
  TestChain t("fund_xfg_refused", true);
  TEST(t.ok);
  TEST(mineUpTo(t, newMinerAddress(), parameters::TESTNET_UPGRADE_HEIGHT_V11 + 2));
  TEST(t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_11);
  VaultCoreTestAccess::addHeatRingMember(t.chain, 100 * C);

  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  const uint32_t height = t.chain.getCurrentBlockchainHeight();
  auto settleAtTip = [&](const Transaction& tx) {
    Blockchain::SettlementScratch scratch;
    return t.chain.validateSettlement(tx, height, scratch, flows, fee, err);
  };

  for (const uint64_t amount : {uint64_t{1}, 8 * C, 7 * C + 1}) {
    const Transaction xfgFund = settlementTx({100 * C}, {keyOut(1 * C)}, fundExtra(0, amount));
    TEST(!settleAtTip(xfgFund) && err.find("HEAT only") != std::string::npos);
    TEST(!t.chain.checkTransactionSettlement(xfgFund, fee));
  }
  TEST(!settleAtTip(settlementTx({100 * C}, {keyOut(1 * C)}, fundExtra(2, 1 * C))));
  TEST(!settleAtTip(settlementTx({100 * C}, {keyOut(1 * C)}, fundExtra(1, 0))));

  Transaction heatFund = settlementTx({2 * C}, {keyOut(1 * C)}, fundExtra(1, 100 * C));
  TransactionInputCommitmentSpend heatIn{};
  heatIn.amount = 100 * C;
  heatIn.outputIndexes = {0};
  heatFund.inputs.push_back(heatIn);
  TEST(settleAtTip(heatFund) && fee == 1 * C);
  TEST(flows.heatSink == 100 * C && flows.xfgSink == 0);
}

void testPoolDropsRegistrationFailingTheOwnerRule() {
  const uint64_t C = parameters::COIN;
  const uint32_t v12Height = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 5;
  TestChain t("alias_owner_rule_pool", [v12Height](CurrencyBuilder& builder) {
    builder.testnet(true).upgradeHeightV12(v12Height);
  });
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();

  AccountBase owner;
  owner.generate();
  const AccountPublicAddress& ownerKeys = owner.getAccountKeys().address;
  const std::string standardOwner = t.currency.accountAddressAsString(ownerKeys);
  const std::string funsaOwner = t.currency.subAddressAsString(ownerKeys);

  const Transaction standardOwned =
      settlementTx({2 * C}, {keyOut(C / 10)}, aliasRegistrationExtra(aliasRegistration("stdowner", standardOwner, owner)));
  const Transaction funsaOwned =
      settlementTx({2 * C}, {keyOut(C / 10)}, aliasRegistrationExtra(aliasRegistration("funsaown", funsaOwner, owner)));
  std::vector<uint8_t> releaseExtra;
  TEST(addAliasReleaseToExtra(releaseExtra, signedAliasRelease("stdowner", owner, standardOwner)));
  const Transaction releasing = settlementTx({2 * C}, {keyOut(C / 10)}, releaseExtra);
  const Transaction plain = settlementTx({2 * C}, {keyOut(C / 10)}, {});

  TEST(mineUpTo(t, miner, parameters::TESTNET_UPGRADE_HEIGHT_V11 + 2));
  TEST(t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_11);
  TEST(t.chain.aliasTagsCannotApply(standardOwned));
  TEST(t.chain.aliasTagsCannotApply(funsaOwned));
  TEST(t.chain.aliasTagsCannotApply(releasing));
  TEST(!t.chain.aliasTagsCannotApply(plain));

  TEST(mineUpTo(t, miner, v12Height + 2));
  TEST(t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_12);
  TEST(t.chain.aliasTagsCannotApply(standardOwned));
  TEST(!t.chain.aliasTagsCannotApply(funsaOwned));
  TEST(!t.chain.aliasTagsCannotApply(plain));
}

Transaction legacyMultisigTx(const KeyPair& owner, uint64_t amount, uint32_t term) {
  MultisignatureOutput target{};
  target.keys.push_back(owner.publicKey);
  target.requiredSignatureCount = 1;
  target.term = term;
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  tx.outputs.push_back(TransactionOutput{amount, target});
  return tx;
}

TransactionOutput payToNewKey(uint64_t amount) {
  KeyOutput target{};
  target.key = generateKeyPair().publicKey;
  return TransactionOutput{amount, target};
}

TransactionOutput payToNewMultisig(uint64_t amount, uint32_t term) {
  MultisignatureOutput target{};
  target.keys.push_back(generateKeyPair().publicKey);
  target.requiredSignatureCount = 1;
  target.term = term;
  return TransactionOutput{amount, target};
}

Transaction withdrawalOfLegacyMultisig(const KeyPair& owner, uint64_t amount, uint32_t term, uint32_t outputIndex,
                                       const std::vector<TransactionOutput>& payouts) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  tx.inputs.push_back(MultisignatureInput{amount, 1, outputIndex, term});
  tx.outputs = payouts;
  Crypto::Signature signature;
  Crypto::generate_signature(getObjectHash(*static_cast<const TransactionPrefix*>(&tx)),
                             owner.publicKey, owner.secretKey, signature);
  tx.signatures.push_back({signature});
  return tx;
}

struct LegacyMultisigDeposit {
  KeyPair owner = generateKeyPair();
  uint64_t amount = 0;
  uint32_t term = 0;
  uint32_t outputIndex = 0;
};

LegacyMultisigDeposit createLegacyDepositBeforeV11(TestChain& t, uint32_t term, uint32_t atHeight) {
  LegacyMultisigDeposit deposit;
  deposit.amount = t.currency.depositMinAmount();
  deposit.term = term;
  TEST(mineUpTo(t, newMinerAddress(), atHeight));
  TEST(t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight()) < BLOCK_MAJOR_VERSION_11);
  deposit.outputIndex = VaultCoreTestAccess::indexMultisigOutputInTip(
      t.chain, legacyMultisigTx(deposit.owner, deposit.amount, term), deposit.amount);
  TEST(t.chain.fullDepositAmount() == (term > 0 ? deposit.amount : 0));
  return deposit;
}

Transaction withdrawal(const LegacyMultisigDeposit& deposit, const TransactionOutput& payout) {
  return withdrawalOfLegacyMultisig(deposit.owner, deposit.amount, deposit.term, deposit.outputIndex, {payout});
}

// From v11 the payout is the note split of the deposit less the fee the split
// needs at the per-output floor; what is below the smallest note joins the fee,
// which is returned.
Transaction withdrawalPayingNotes(const Currency& currency, const LegacyMultisigDeposit& deposit, uint64_t& fee) {
  std::vector<uint64_t> notes;
  uint64_t feeReserve = currency.minimumFee(BLOCK_MAJOR_VERSION_11, 1);
  for (;;) {
    notes.clear();
    splitIntoNotes(AssetType::XFG, deposit.amount - feeReserve, notes);
    const uint64_t needed = currency.minimumFee(BLOCK_MAJOR_VERSION_11, notes.size());
    if (needed <= feeReserve) break;
    feeReserve = needed;
  }
  std::vector<TransactionOutput> payouts;
  uint64_t paid = 0;
  for (uint64_t note : notes) {
    payouts.push_back(payToNewKey(note));
    paid += note;
  }
  fee = deposit.amount - paid;
  return withdrawalOfLegacyMultisig(deposit.owner, deposit.amount, deposit.term, deposit.outputIndex, payouts);
}

bool poolAccepts(TestChain& t, const Transaction& tx, bool keptByBlock = false) {
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  return t.pool.add_tx(tx, tvc, keptByBlock, t.chain.getCurrentBlockchainHeight()) && !tvc.m_verification_failed;
}

bool mineBlockCarrying(TestChain& t, const Transaction& tx, uint64_t fee) {
  return mineAndConnect(t, nextBlockTemplate(t, newMinerAddress(), true, fee, {getObjectHash(tx)}));
}

void testMultisigOutputPredicateFollowsTheVersion() {
  for (uint8_t v = BLOCK_MAJOR_VERSION_1; v < BLOCK_MAJOR_VERSION_11; ++v) TEST(multisigOutputsAllowed(v));
  TEST(!multisigOutputsAllowed(BLOCK_MAJOR_VERSION_11));
  TEST(!multisigOutputsAllowed(BLOCK_MAJOR_VERSION_12));
}

void testNewMultisigOutputsRefusedFromV11() {
  TestChain t("multisig_gate_outputs", true);
  TEST(t.ok);
  const uint64_t amount = t.currency.depositMinAmount();
  const uint32_t v11Height = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  for (uint32_t term : {0u, t.currency.depositMinTerm(), t.currency.depositMaxTerm(), parameters::HEAT_TERM}) {
    Transaction tx{};
    tx.version = TRANSACTION_VERSION_2;
    tx.outputs.push_back(payToNewMultisig(amount, term));
    TEST(VaultCoreTestAccess::txOutputsValid(t.chain, tx, v11Height, BLOCK_MAJOR_VERSION_10));
    TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, tx, v11Height + 1, BLOCK_MAJOR_VERSION_11));
    TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, tx, v11Height + 100, BLOCK_MAJOR_VERSION_12));
  }
  Transaction plain{};
  plain.version = TRANSACTION_VERSION_2;
  plain.outputs.push_back(payToNewKey(amount));
  TEST(VaultCoreTestAccess::txOutputsValid(t.chain, plain, v11Height + 1, BLOCK_MAJOR_VERSION_11));
}

bool templateCarries(TestChain& t, const Crypto::Hash& txHash) {
  Block block;
  block.majorVersion = t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight());
  size_t totalSize = 0;
  uint64_t fee = 0;
  uint32_t height = t.chain.getCurrentBlockchainHeight();
  if (!t.pool.fill_block_template(block, t.currency.blockGrantedFullRewardZone(), t.currency.maxBlockCumulativeSize(height), 0,
                                  totalSize, fee, height)) {
    return false;
  }
  return std::find(block.transactionHashes.begin(), block.transactionHashes.end(), txHash) != block.transactionHashes.end();
}

void testPoolAndBlocksTakeNoNewMultisigOutputAtV11() {
  const uint32_t v11Height = parameters::TESTNET_UPGRADE_HEIGHT_V11;
  const uint32_t depositHeight = 15;

  TestChain beforeV11("multisig_gate_pool_v10", true);
  TEST(beforeV11.ok);
  const LegacyMultisigDeposit oldDeposit = createLegacyDepositBeforeV11(beforeV11, 0, depositHeight);
  TEST(mineUpTo(beforeV11, newMinerAddress(), v11Height - 3));
  TEST(beforeV11.chain.getBlockMajorVersionForHeight(beforeV11.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_10);
  const uint64_t fee = beforeV11.currency.minimumFee();
  const Transaction rollover = withdrawal(oldDeposit, payToNewMultisig(oldDeposit.amount - fee, 0));
  TEST(poolAccepts(beforeV11, rollover));
  TEST(mineBlockCarrying(beforeV11, rollover, fee));
  TEST(VaultCoreTestAccess::multisigOutputSpent(beforeV11.chain, oldDeposit.amount, oldDeposit.outputIndex));

  TestChain atV11("multisig_gate_pool_v11", true);
  TEST(atV11.ok);
  const LegacyMultisigDeposit deposit = createLegacyDepositBeforeV11(atV11, 0, depositHeight);
  const LegacyMultisigDeposit secondDeposit = createLegacyDepositBeforeV11(atV11, 0, depositHeight + 1);
  TEST(mineUpTo(atV11, newMinerAddress(), v11Height + 2));
  TEST(atV11.chain.getBlockMajorVersionForHeight(atV11.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_11);
  const Transaction sameRollover = withdrawal(deposit, payToNewMultisig(deposit.amount - fee, 0));
  TEST(VaultCoreTestAccess::inputsValidAt(atV11.chain, sameRollover, BLOCK_MAJOR_VERSION_11));
  TEST(!poolAccepts(atV11, sameRollover));
  const Transaction termRollover =
      withdrawal(secondDeposit, payToNewMultisig(secondDeposit.amount - fee, atV11.currency.depositMinTerm()));
  TEST(VaultCoreTestAccess::inputsValidAt(atV11.chain, termRollover, BLOCK_MAJOR_VERSION_11));
  TEST(!poolAccepts(atV11, termRollover));

  const uint32_t heightBefore = atV11.chain.getCurrentBlockchainHeight();
  TEST(poolAccepts(atV11, sameRollover, true));
  TEST(!templateCarries(atV11, getObjectHash(sameRollover)));
  TEST(!mineBlockCarrying(atV11, sameRollover, fee));
  TEST(atV11.chain.getCurrentBlockchainHeight() == heightBefore);
  TEST(!VaultCoreTestAccess::multisigOutputSpent(atV11.chain, deposit.amount, deposit.outputIndex));
}

void testLegacyMultisigWithdrawsAtV11AndV12(bool termDeposit, uint32_t spendHeight, uint8_t spendVersion, const std::string& tag) {
  const uint32_t v12Height = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 5;
  TestChain t(tag, [v12Height](CurrencyBuilder& builder) {
    builder.testnet(true).upgradeHeightV12(v12Height);
  });
  TEST(t.ok);
  const LegacyMultisigDeposit deposit = createLegacyDepositBeforeV11(t, termDeposit ? t.currency.depositMinTerm() : 0, 15);
  uint64_t fee = 0;
  const Transaction toKey = withdrawalPayingNotes(t.currency, deposit, fee);
  TEST(t.currency.minimumFee(BLOCK_MAJOR_VERSION_11, toKey.outputs.size()) <= fee);
  if (termDeposit) {
    TEST(!VaultCoreTestAccess::inputsValidAt(t.chain, toKey, BLOCK_MAJOR_VERSION_10));
  }
  TEST(mineUpTo(t, newMinerAddress(), spendHeight));
  TEST(t.chain.getBlockMajorVersionForHeight(t.chain.getCurrentBlockchainHeight()) == spendVersion);
  TEST(VaultCoreTestAccess::inputsValidAt(t.chain, toKey, spendVersion));
  TEST(poolAccepts(t, toKey));
  TEST(mineBlockCarrying(t, toKey, fee));
  TEST(VaultCoreTestAccess::multisigOutputSpent(t.chain, deposit.amount, deposit.outputIndex));
  TEST(!VaultCoreTestAccess::inputsValidAt(t.chain, toKey, spendVersion));
  TEST(t.chain.fullDepositAmount() == 0);
}

void testLegacyMultisigDepositsStayWithdrawable() {
  const uint32_t v11Spend = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 2;
  const uint32_t v12Spend = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 5 + 2;
  testLegacyMultisigWithdrawsAtV11AndV12(true, v11Spend, BLOCK_MAJOR_VERSION_11, "legacy_term_v11");
  testLegacyMultisigWithdrawsAtV11AndV12(true, v12Spend, BLOCK_MAJOR_VERSION_12, "legacy_term_v12");
  testLegacyMultisigWithdrawsAtV11AndV12(false, v11Spend, BLOCK_MAJOR_VERSION_11, "legacy_term0_v11");
  testLegacyMultisigWithdrawsAtV11AndV12(false, v12Spend, BLOCK_MAJOR_VERSION_12, "legacy_term0_v12");
}

void testSignatureSetsMustMatchInputs() {
  const uint32_t spendHeight = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 2;
  TestChain t("signature_sets_per_input");
  TEST(t.ok);
  const LegacyMultisigDeposit deposit = createLegacyDepositBeforeV11(t, 0, 15);
  uint64_t fee = 0;
  const Transaction matched = withdrawalPayingNotes(t.currency, deposit, fee);
  TEST(mineUpTo(t, newMinerAddress(), spendHeight));

  Transaction oneTooFew = matched;
  oneTooFew.signatures.pop_back();
  Transaction oneTooMany = matched;
  oneTooMany.signatures.push_back(oneTooMany.signatures.back());

  Logging::LoggerGroup logger;
  CryptoNote::core node(t.currency, nullptr, logger, false, false);
  for (bool keptByBlock : {false, true}) {
    TEST(CoreInputCheckTestAccess::mixinAccepted(node, matched, BLOCK_MAJOR_VERSION_11, keptByBlock));
    TEST(!CoreInputCheckTestAccess::mixinAccepted(node, oneTooFew, BLOCK_MAJOR_VERSION_11, keptByBlock));
    TEST(!CoreInputCheckTestAccess::mixinAccepted(node, oneTooMany, BLOCK_MAJOR_VERSION_11, keptByBlock));
  }
  TEST(VaultCoreTestAccess::inputsValidAt(t.chain, matched, BLOCK_MAJOR_VERSION_11));
  TEST(!VaultCoreTestAccess::inputsValidAt(t.chain, oneTooFew, BLOCK_MAJOR_VERSION_11));
  TEST(!VaultCoreTestAccess::inputsValidAt(t.chain, oneTooMany, BLOCK_MAJOR_VERSION_11));
}

// Settlement refuses a user order whose id carries the pool prefix, so wallet
// order ids never do. 20,000 draws would hit the prefix about 78 times if the
// redraw were missing.
void testUserOrderIdsNeverCarryThePoolPrefix() {
  bool sawPrefix = false;
  for (int i = 0; i < 20000; ++i) {
    sawPrefix = sawPrefix || randomUserOrderId().data[0] == POOL_ORDER_ID_PREFIX;
  }
  TEST(!sawPrefix);
}

// A testnet node upgraded across a schedule change without wiping its data holds
// blocks of the wrong version. On start it rolls back to the last block the
// current schedule accepts, instead of building on a chain no peer accepts.
void testStoredChainFromAnotherScheduleRollsBack() {
  const uint32_t oldV12Height = parameters::TESTNET_UPGRADE_HEIGHT_V11 + 5;
  std::filesystem::path dir;
  {
    TestChain old("schedule_change", [oldV12Height](CurrencyBuilder& builder) {
      builder.testnet(true).upgradeHeightV12(oldV12Height);
    });
    TEST(old.ok);
    TEST(mineUpTo(old, newMinerAddress(), oldV12Height + 4));
    TEST(old.chain.getBlockMajorVersionForHeight(oldV12Height + 1) == BLOCK_MAJOR_VERSION_12);
    old.chain.deinit();
    old.keepDirectory = true;
    dir = old.dir;
  }
  {
    struct ReopenedNode {
      Logging::LoggerGroup log;
      Currency currency;
      RealTimeProvider timeProvider;
      tx_memory_pool pool;
      Blockchain chain;
      ReopenedNode()
          : currency(CurrencyBuilder(log).testnet(true).currency()),
            pool(currency, chain, timeProvider, log),
            chain(currency, pool, log, false, false) {}
    } upgraded;
    TEST(upgraded.chain.init(dir.string(), true));
    TEST(upgraded.chain.getCurrentBlockchainHeight() == oldV12Height + 1);
    upgraded.chain.deinit();
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// Popping a block removes that block's outputs from the indexes and nothing
// else. It used to clear every output index, so after any reorg the node had
// no ring members left and refused every ring spend.
void testBlockPopKeepsEarlierOutputs() {
  TestChain t("pop_keeps_outputs", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineUpTo(t, miner, 12));
  const uint64_t amount = 17 * parameters::COIN;
  const Crypto::PublicKey memberKey = generateKeyPair().publicKey;
  VaultCoreTestAccess::addCommitmentRingMember(t.chain, amount, parameters::HEAT_TERM, 5, memberKey);
  const size_t keyOutputsBefore = VaultCoreTestAccess::keyOutputCount(t.chain);
  TEST(t.chain.rollbackBlockchainTo(10));
  const size_t keyOutputsAfter = VaultCoreTestAccess::keyOutputCount(t.chain);
  TEST(keyOutputsAfter > 0 && keyOutputsAfter < keyOutputsBefore);
  const auto members = VaultCoreTestAccess::commitmentRingMembers(t.chain, amount);
  TEST(members.size() == 1 && members.front().commitKey == memberKey);
}

// pushBlock itself must refuse a v11 block whose committed Hearth state is not
// the chain's, and must enforce, record and on pop reverse the quarterly
// re-mint. The helpers were tested alone; these blocks go through the node.
void testBlockConnectEnforcesHearthStateAndRemint() {
  TestChain t("block_connect", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t firstV11 = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  TEST(mineUpTo(t, miner, firstV11));

  Block forgedState = nextBlockTemplate(t, miner, true);
  TEST(forgedState.majorVersion == BLOCK_MAJOR_VERSION_11);
  forgedState.hearthState.reserveXfg += 1;
  TEST(!mineAndConnect(t, forgedState));
  TEST(t.chain.getCurrentBlockchainHeight() == firstV11);
  TEST(mineAndConnect(t, nextBlockTemplate(t, miner, true)));

  const uint32_t quarter = static_cast<uint32_t>(
      parameters::FCI_EPOCHS_PER_QUARTER * parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  TEST(mineUpTo(t, miner, quarter));
  const uint8_t quarterVersion = t.chain.getBlockMajorVersionForHeight(quarter);
  TEST(quarterVersion == BLOCK_MAJOR_VERSION_11);
  const uint64_t burned = 3 * parameters::COIN;
  VaultCoreTestAccess::setRemintBurned(t.chain, burned);
  TEST(t.chain.remintDue(quarter, quarterVersion) == burned);

  TEST(!mineAndConnect(t, nextBlockTemplate(t, miner, false)));
  TEST(t.chain.getCurrentBlockchainHeight() == quarter && t.chain.getRemintedXfg() == 0);
  TEST(mineAndConnect(t, nextBlockTemplate(t, miner, true)));
  TEST(t.chain.getRemintedXfg() == burned);

  TEST(t.chain.rollbackBlockchainTo(quarter - 1));
  TEST(t.chain.getCurrentBlockchainHeight() == quarter);
  TEST(t.chain.getRemintedXfg() == 0);
  TEST(t.chain.remintDue(quarter, quarterVersion) == burned);
  TEST(mineAndConnect(t, nextBlockTemplate(t, miner, true)));
  TEST(t.chain.getRemintedXfg() == burned);
}

// The per-order address hash a wallet publishes must be the one the full key
// derivation gives, since ownership checks compare against it.
void testLimitOrderAddressHashMatchesKeys() {
  const KeyPair wallet = generateKeyPair();
  Crypto::Hash orderId{};
  orderId.data[0] = 7;
  const LimitOrderKeys keys = deriveLimitOrderKeys(wallet.secretKey, orderId);
  TEST(limitOrderAddressHash(wallet.secretKey, orderId) == keys.addressHash);
  TEST(isOwnLimitOrder(wallet.secretKey, orderId, keys.addressHash));
  LimitOrderKeys wiped = keys;
  wipeLimitOrderSecret(wiped);
  TEST(wiped.spendSecretKey == Crypto::SecretKey{});
  TEST(wiped.addressHash == keys.addressHash);
}

// Wallets withdraw their own expired or stopped orders on their own. What is
// due comes only from the wallet's history: its confirmed deposits and stops,
// less any order a withdraw of its own (pending too) has already claimed. A
// failed withdraw claims nothing, so the order comes due again.
void testLimitOrdersDueForWithdraw() {
  auto orderTx = [](std::vector<uint8_t> extra, bool confirmed, bool failed) {
    return WalletOrderTransaction{std::string(extra.begin(), extra.end()), confirmed, failed};
  };
  auto deposit = [](const Crypto::Hash& id, uint32_t expiration) {
    std::vector<uint8_t> extra;
    addLimitDepositToExtra(extra, 1, parameters::COIN, parameters::ORDER_PRICE_TICK, expiration, id, Crypto::Hash{});
    return extra;
  };
  auto withdraw = [](const Crypto::Hash& id) {
    std::vector<uint8_t> extra;
    addLimitWithdrawToExtra(extra, id, Crypto::PublicKey{}, Crypto::PublicKey{}, Crypto::Hash{}, Crypto::Signature{});
    return extra;
  };
  auto stop = [](const Crypto::Hash& id) {
    std::vector<uint8_t> extra;
    addOrderCancelToExtra(extra, id, Crypto::PublicKey{}, Crypto::PublicKey{}, Crypto::Signature{});
    return extra;
  };
  const Crypto::Hash expired = hearthOrderId(140), live = hearthOrderId(141), stopped = hearthOrderId(142),
                     withdrawn = hearthOrderId(143), pendingWithdraw = hearthOrderId(144),
                     failedWithdraw = hearthOrderId(145), unconfirmed = hearthOrderId(146);
  const std::vector<WalletOrderTransaction> history = {
      orderTx(deposit(expired, 100), true, false),
      orderTx(deposit(live, 200), true, false),
      orderTx(deposit(stopped, 200), true, false), orderTx(stop(stopped), true, false),
      orderTx(deposit(withdrawn, 100), true, false), orderTx(withdraw(withdrawn), true, false),
      orderTx(deposit(pendingWithdraw, 100), true, false), orderTx(withdraw(pendingWithdraw), false, false),
      orderTx(deposit(failedWithdraw, 100), true, false), orderTx(withdraw(failedWithdraw), false, true),
      orderTx(deposit(unconfirmed, 100), false, false),
  };
  const std::vector<Crypto::Hash> due = limitOrdersDueForWithdraw(history, 150);
  auto isDue = [&](const Crypto::Hash& id) { return std::find(due.begin(), due.end(), id) != due.end(); };
  TEST(due.size() == 3);
  TEST(isDue(expired) && isDue(stopped) && isDue(failedWithdraw));
  TEST(!isDue(live) && !isDue(withdrawn) && !isDue(pendingWithdraw) && !isDue(unconfirmed));
  TEST(limitOrdersDueForWithdraw(history, 99).size() == 1);
}

namespace {

std::vector<uint64_t> heatwaveLedgerDigest(const Blockchain& chain) {
  const AmmPoolState pool = chain.getAmmPool();
  std::vector<uint64_t> digest{pool.reserveXfg, pool.reserveHeat, pool.totalLpShares, pool.cdHearthFeeAccumulator,
                               pool.pendingXfg, pool.pendingHeat, chain.getPwrBurnedXfgPendingHeat(),
                               chain.getAuntPolHearthHeatReserve(), chain.getAuntPolHearthPendingXfg(),
                               chain.getRemintBurnedXfg(), chain.getHeatSupply()};
  for (const auto& entry : chain.getLimitDeposits()) {
    const auto& deposit = entry.second;
    digest.insert(digest.end(), {deposit.amount, deposit.depositedAmount, deposit.expired ? 1u : 0u,
                                 deposit.withdrawn ? 1u : 0u, deposit.withdrawnAmount});
  }
  return digest;
}

Crypto::Hash orderIdOf(uint8_t seed) {
  Crypto::Hash id{};
  id.data[0] = seed;
  return id;
}

} // namespace

// Hearth, AuntPoLHearth, PWR and limit-order tags change state from v11 only.
// A v10 block may still carry one (only the pool refuses it), so pushing it
// must apply nothing and popping it must reverse nothing: a node that pops the
// block and one that never saw it hold the same ledgers. A tag hidden from the
// block loop by the versioned parse ([0xFF fund, 0x1D]) is read the same way
// on the pop.
void testV10BlockTagsAreNeitherAppliedNorReversed() {
  const uint64_t C = parameters::COIN;
  TestChain t("v10_tags_pop");
  TEST(t.ok);
  uint32_t height = 100;
  auto pushV11 = [&](const std::vector<uint8_t>& extra) {
    auto block = VaultCoreTestAccess::blockWith(auntPolTx(100 * C, {keyOut(C)}, extra), height++, BLOCK_MAJOR_VERSION_11);
    return VaultCoreTestAccess::pushTx(t.chain, block);
  };
  TEST(pushV11(fundExtra(1, 5 * C)));
  const Crypto::Hash liveSell = orderIdOf(1), expiredBuy = orderIdOf(2), withdrawnBuy = orderIdOf(3);
  VaultCoreTestAccess::addLimitDeposit(t.chain, liveSell, 1, 3 * C, 1000, 100);
  VaultCoreTestAccess::addLimitDeposit(t.chain, expiredBuy, 0, 2 * C, 1000, 100);
  VaultCoreTestAccess::expireDeposit(t.chain, expiredBuy);
  VaultCoreTestAccess::addLimitDeposit(t.chain, withdrawnBuy, 0, 2 * C, 1000, 100);
  VaultCoreTestAccess::markWithdrawn(t.chain, withdrawnBuy, 101);
  const std::vector<uint64_t> before = heatwaveLedgerDigest(t.chain);
  const AmmPoolState pool = t.chain.getAmmPool();

  std::vector<std::pair<const char*, std::vector<uint8_t>>> tagged;
  auto tag = [&](const char* name, bool built, const std::vector<uint8_t>& extra) {
    TEST(built);
    tagged.emplace_back(name, extra);
  };
  std::vector<uint8_t> extra;
  tag("swap xfg in", addAmmSwapAuthToExtra(extra, 0, pool.reserveXfg - 1, 5 * C, 0), extra);
  extra.clear();
  tag("swap heat in", addAmmSwapAuthToExtra(extra, 1, pool.reserveHeat / 2, 5 * C, 0), extra);
  extra.clear();
  tag("lp add", addLpAddAuthToExtra(extra, 10 * C, 1 * C, 7), extra);
  extra.clear();
  tag("lp remove", addLpRemoveAuthToExtra(extra, 5, 1, 1), extra);
  tag("fund xfg", true, fundExtra(0, 8 * C));
  tag("fund heat", true, fundExtra(1, 2 * C));
  extra.clear();
  tag("limit deposit", addLimitDepositToExtra(extra, 1, 3 * C, 1000, 0, liveSell, liveSell), extra);
  extra.clear();
  tag("order cancel", addOrderCancelToExtra(extra, expiredBuy, Crypto::PublicKey{}, Crypto::PublicKey{}, Crypto::Signature{}), extra);
  extra.clear();
  tag("limit withdraw", addLimitWithdrawToExtra(extra, withdrawnBuy, Crypto::PublicKey{}, Crypto::PublicKey{},
                                                Crypto::Hash{}, Crypto::Signature{}), extra);
  extra = fundExtra(0, 8 * C);
  Crypto::Hash binding{};
  tag("fund hidden by 0x1D", addAuntPolFeeToExtra(extra, 1 * C, binding), extra);
  TEST(!carriesHeatwaveTagAt(auntPolTx(100 * C, {keyOut(C)}, extra), BLOCK_MAJOR_VERSION_10));

  for (const auto& entry : tagged) {
    auto block = VaultCoreTestAccess::blockWith(auntPolTx(100 * C, {keyOut(C)}, entry.second), height++, BLOCK_MAJOR_VERSION_10);
    TEST(VaultCoreTestAccess::pushTx(t.chain, block));
    if (heatwaveLedgerDigest(t.chain) != before) fprintf(stderr, "v10 push changed state: %s\n", entry.first);
    TEST(heatwaveLedgerDigest(t.chain) == before);
    VaultCoreTestAccess::popTx(t.chain, block);
    if (heatwaveLedgerDigest(t.chain) != before) fprintf(stderr, "v10 pop changed state: %s\n", entry.first);
    TEST(heatwaveLedgerDigest(t.chain) == before);
  }
}

// The AuntPoL fee buy is bounded by the higher of the 8-block and epoch
// medians. Holding spot down for the last blocks of the epoch lowers the
// lower of the two; the buy must not follow it down.
void testAuntPolFeeBuyOracleIgnoresHeldDownSpot() {
  const uint64_t C = parameters::COIN;
  TestChain t("auntpol_fee_buy_held_down", true);
  TEST(t.ok);
  const uint32_t close = afterBootstrapEpochHeight(t.chain);
  const AmmPoolState seeded = t.chain.getAmmPool();
  const uint64_t honestSpot = ammGetSpotPrice(seeded.reserveXfg, seeded.reserveHeat);
  const uint32_t heldDownBlocks = 4;
  VaultCoreTestAccess::setAmmReserves(t.chain, seeded.reserveXfg, seeded.reserveHeat / 10 * 9);
  const AmmPoolState heldDown = t.chain.getAmmPool();
  const uint64_t heldDownSpot = ammGetSpotPrice(heldDown.reserveXfg, heldDown.reserveHeat);
  TEST(heldDownSpot < honestSpot - honestSpot / 20);
  VaultCoreTestAccess::recordSpots(t.chain, 0, close - heldDownBlocks, honestSpot);
  VaultCoreTestAccess::recordSpots(t.chain, close - heldDownBlocks, heldDownBlocks, heldDownSpot);
  TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, close) == heldDownSpot);
  TEST(VaultCoreTestAccess::buyOraclePriceBefore(t.chain, close) == honestSpot);

  const FeeBuyLedgers before = feeBuyLedgers(t.chain);
  TEST(closeEpochWithFees(t.chain, close, 1000 * C));
  const FeeBuyLedgers after = feeBuyLedgers(t.chain);
  TEST(boughtNothing(before, after));
  TEST(after.carry == 1000 * C);
}

// A coinbase output the miner can spend: its amount, key pair and global index.
struct MinedOutput {
  uint64_t amount;
  Crypto::PublicKey key;
  Crypto::SecretKey secret;
  uint32_t globalIndex;
};

MinedOutput largestCoinbaseOutput(TestChain& t, const AccountBase& miner, uint32_t height) {
  Block block;
  TEST(t.chain.getBlockByHash(t.chain.getBlockIdByHeight(height), block));
  const Transaction& coinbase = block.baseTransaction;
  size_t largest = 0;
  for (size_t i = 1; i < coinbase.outputs.size(); ++i) {
    if (coinbase.outputs[i].amount > coinbase.outputs[largest].amount) largest = i;
  }
  const AccountKeys& keys = miner.getAccountKeys();
  Crypto::KeyDerivation derivation;
  TEST(Crypto::generate_key_derivation(getTransactionPublicKeyFromExtra(coinbase.extra), keys.viewSecretKey, derivation));
  MinedOutput output{};
  output.amount = coinbase.outputs[largest].amount;
  TEST(Crypto::derive_public_key(derivation, largest, keys.address.spendPublicKey, output.key));
  TEST(output.key == boost::get<KeyOutput>(coinbase.outputs[largest].target).key);
  Crypto::derive_secret_key(derivation, largest, keys.spendSecretKey, output.secret);
  std::vector<uint32_t> globalIndexes;
  TEST(t.chain.getTransactionOutputGlobalIndexes(getObjectHash(coinbase), globalIndexes));
  output.globalIndex = globalIndexes[largest];
  return output;
}

TransactionOutput keyedCommitmentOut(uint64_t amount, uint32_t term) {
  TransactionOutput out = commitmentOut(amount, term);
  boost::get<TransactionOutputNote>(out.target).key = generateKeyPair().publicKey;
  return out;
}

TransactionOutput keyedLegacyCommitmentOut(uint64_t amount, uint32_t term) {
  TransactionOutput out = legacyCommitmentOut(amount, term);
  boost::get<TransactionOutputCommitment>(out.target).commitKey = generateKeyPair().publicKey;
  return out;
}

TransactionOutput payToFreshKey(uint64_t amount) {
  TransactionOutput out;
  out.amount = amount;
  out.target = KeyOutput{generateKeyPair().publicKey};
  return out;
}

Transaction spendMinedOutput(const MinedOutput& source, const std::vector<TransactionOutput>& outputs,
                             const std::vector<uint8_t>& extra) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  KeyInput input{};
  input.amount = source.amount;
  input.outputIndexes = {source.globalIndex};
  Crypto::generate_key_image(source.key, source.secret, input.keyImage);
  tx.inputs.push_back(input);
  tx.outputs = outputs;
  tx.extra = extra;
  std::vector<const Crypto::PublicKey*> ring = {&source.key};
  std::vector<Crypto::Signature> signatures(1);
  Crypto::generate_ring_signature(getObjectHash(*static_cast<const TransactionPrefix*>(&tx)), input.keyImage, ring,
                                  source.secret, 0, signatures.data());
  tx.signatures.push_back(signatures);
  return tx;
}

uint64_t feeOfAllAssets(const Transaction& tx) {
  uint64_t in = 0, out = 0;
  for (const auto& input : tx.inputs) in += boost::get<KeyInput>(input).amount;
  for (const auto& output : tx.outputs) out += output.amount;
  return in - out;
}

// Mines the next block carrying `tx` and pushes it through the real block
// validation, with the coinbase claiming exactly the fee released nodes compute.
bool blockWithTransactionConnects(TestChain& t, const AccountPublicAddress& miner, const Transaction& tx) {
  Block block = nextBlockTemplate(t, miner, true, feeOfAllAssets(tx), {getObjectHash(tx)});
  return solveBlock(t, block) && VaultCoreTestAccess::pushBlockWithTransactions(t.chain, block, {tx});
}

bool blockWithTransactionsConnect(TestChain& t, const AccountPublicAddress& miner, const std::vector<Transaction>& transactions) {
  uint64_t fee = 0;
  std::vector<Crypto::Hash> hashes;
  for (const Transaction& tx : transactions) {
    fee += feeOfAllAssets(tx);
    hashes.push_back(getObjectHash(tx));
  }
  Block block = nextBlockTemplate(t, miner, true, fee, hashes);
  return solveBlock(t, block) && VaultCoreTestAccess::pushBlockWithTransactions(t.chain, block, transactions);
}

struct V10MintChain {
  TestChain chain;
  AccountBase miner;
  std::vector<MinedOutput> sources;

  explicit V10MintChain(const std::string& tag) : chain(tag, true) {
    miner.generate();
    TEST(chain.ok);
    TEST(mineUpTo(chain, miner.getAccountKeys().address, parameters::TESTNET_UPGRADE_HEIGHT_V10 + 1));
    TEST(chain.chain.getBlockMajorVersionForHeight(chain.chain.getCurrentBlockchainHeight()) == BLOCK_MAJOR_VERSION_10);
    TEST(chain.chain.getCurrentBlockchainHeight() < chain.currency.heatwaveTagCutoffHeight());
    for (uint32_t height = 1; height <= 8; ++height) sources.push_back(largestCoinbaseOutput(chain, miner, height));
  }

  // A mint spending sources[index]: heat = half the input, a quarter back as
  // change, so the fee over all assets is the other quarter and the burn that
  // fee leaves for the pool-rate rule is exactly `heat`.
  Transaction mint(size_t index, uint64_t declaredBurn, uint64_t declaredHeat) const {
    const uint64_t heat = sources[index].amount / 2;
    std::vector<uint8_t> extra;
    TEST(addHeatMintAuthToExtra(extra, declaredBurn, declaredHeat));
    return spendMinedOutput(sources[index],
                            {keyedLegacyCommitmentOut(heat, parameters::HEAT_TERM), payToFreshKey(sources[index].amount / 4)}, extra);
  }
  uint64_t heatOf(size_t index) const { return sources[index].amount / 2; }
  Transaction firstTransactionFiller() const {
    const MinedOutput& source = sources.back();
    return spendMinedOutput(source, {payToFreshKey(source.amount / 2)}, {});
  }
  bool connects(const Transaction& tx) {
    return blockWithTransactionsConnect(chain, miner.getAccountKeys().address, {firstTransactionFiller(), tx});
  }
  void priceAt(uint64_t reserveXfg, uint64_t reserveHeat) {
    VaultCoreTestAccess::setAmmReserves(chain.chain, reserveXfg, reserveHeat);
  }
};

// Released 1.10.x nodes accept a v10 block's HEAT mint only when the burn their
// rule derives (inputs minus outputs minus a fee that already holds every
// asset) buys the minted HEAT at the pool's reserve ratio. A node that judged a
// v10 mint by conservation alone would take blocks they refuse: a chain split
// before v11, and HEAT minted at any price.
void testV10MintFollowsTheReleasedNodeRule() {
  const uint64_t C = parameters::COIN;
  V10MintChain v10("v10_mint_released_rule");
  const uint32_t tip = v10.chain.chain.getCurrentBlockchainHeight();

  const uint64_t heat = v10.heatOf(0);
  TEST(heat > 0);

  // Seeded pool, 8 XFG per HEAT: every mint is above the burn at the pool rate.
  TEST(v10.chain.chain.getAmmPool().reserveXfg > v10.chain.chain.getAmmPool().reserveHeat);
  TEST(!v10.connects(v10.mint(0, heat, heat)));
  TEST(v10.chain.chain.getCurrentBlockchainHeight() == tip);

  // Rate 2: still above the pool rate.
  v10.priceAt(2000 * C, 1000 * C);
  TEST(!v10.connects(v10.mint(1, v10.heatOf(1), v10.heatOf(1))));

  // One atomic above rate 1: the quotient rounds down to heat - 1.
  v10.priceAt(1000 * C + 1, 1000 * C);
  TEST(!v10.connects(v10.mint(2, v10.heatOf(2), v10.heatOf(2))));

  // At rate 1 the declared burn may not exceed the burn the transaction shows,
  // nor the declared HEAT differ from the HEAT it carries.
  v10.priceAt(1000 * C, 1000 * C);
  TEST(!v10.connects(v10.mint(3, v10.heatOf(3) + 1, v10.heatOf(3))));
  TEST(!v10.connects(v10.mint(3, v10.heatOf(3), v10.heatOf(3) - 1)));
  TEST(v10.chain.chain.getCurrentBlockchainHeight() == tip);

  // Priced at the pool rate, the same mint connects.
  TEST(v10.connects(v10.mint(4, v10.heatOf(4), v10.heatOf(4))));
  TEST(v10.chain.chain.getCurrentBlockchainHeight() == tip + 1);
}

// The rule's arithmetic, off any chain: the burn is what the fee leaves, the
// cap is that burn divided by the pool ratio and truncated, so a ratio above 1
// by a single reserve atom already caps the mint below the HEAT it carries.
void testV10MintAuthArithmetic() {
  const uint64_t U = parameters::COIN;
  std::vector<uint8_t> extra;
  TEST(addHeatMintAuthToExtra(extra, 2 * U, 2 * U));
  const Transaction mint = settlementTx({4 * U}, {commitmentOut(2 * U, parameters::HEAT_TERM), keyOut(U)}, extra);
  const HeatMintEngine engine;
  auto accepts = [&](uint64_t reserveXfg, uint64_t reserveHeat, uint64_t fee) {
    return engine.validateV10MintAuth(mint, fee, FixedPoint64::fromRatio(reserveXfg, reserveHeat), 2 * U, 2 * U);
  };
  TEST(accepts(1000 * U, 1000 * U, U));
  TEST(accepts(1000 * U - 1, 1000 * U, U));
  TEST(!accepts(1000 * U + 1, 1000 * U, U));
  TEST(!accepts(2000 * U, 1000 * U, U));
  TEST(accepts(500 * U, 1000 * U, U));

  // A fee of 2U leaves a burn of U, which buys U HEAT at rate 1: not the 2U carried.
  TEST(!accepts(1000 * U, 1000 * U, 2 * U));
  // A fee above the inputs minus the XFG outputs cannot be paid.
  TEST(!accepts(1000 * U, 1000 * U, 4 * U));
  // No declared burn or HEAT, or a zero ratio, never validates.
  TEST(!engine.validateV10MintAuth(mint, U, FixedPoint64::fromUint64(1), 0, 2 * U));
  TEST(!engine.validateV10MintAuth(mint, U, FixedPoint64::fromUint64(1), 2 * U, 0));
  TEST(!engine.validateV10MintAuth(mint, U, FixedPoint64::zero(), 2 * U, 2 * U));
  // The declared burn may be below the shown burn, never above it.
  TEST(engine.validateV10MintAuth(mint, U, FixedPoint64::fromUint64(1), 1, 2 * U));
  TEST(!engine.validateV10MintAuth(mint, U, FixedPoint64::fromUint64(1), 2 * U + 1, 2 * U));
}

// A swap tag in a v10 block is no licence to create HEAT or XFG: released nodes
// hold such a transaction to the plain per-asset balance. Outputs above inputs
// wrap the XFG burn a swap rule derives, so a node that priced the swap itself
// took them.
void testV10SwapTagTransactionIsHeldToPlainBalance() {
  const uint64_t C = parameters::COIN;
  V10MintChain v10("v10_swap_tag_balance");
  v10.priceAt(1000 * C, 1000 * C);
  const uint32_t tip = v10.chain.chain.getCurrentBlockchainHeight();
  std::vector<uint8_t> swap;
  TEST(addAmmSwapAuthToExtra(swap, 0, 1, 1, 0));

  const MinedOutput& source = v10.sources[0];
  TEST(!v10.connects(spendMinedOutput(source, {payToFreshKey(source.amount + source.amount / 2)}, swap)));
  TEST(!v10.connects(spendMinedOutput(source, {keyedCommitmentOut(source.amount / 2, parameters::HEAT_TERM),
                                              payToFreshKey(source.amount / 4)}, swap)));
  TEST(v10.chain.chain.getCurrentBlockchainHeight() == tip);

  TEST(v10.connects(spendMinedOutput(v10.sources[1], {payToFreshKey(v10.sources[1].amount / 2)}, swap)));
  TEST(v10.chain.chain.getCurrentBlockchainHeight() == tip + 1);
}

// A block rejected after the epoch snapshot was taken leaves no snapshot. A
// stale one would shadow the next block at that height, and a later pop of the
// previous boundary would find the wrong newest entry and skip its restore.
void testRejectedEpochBoundaryBlockLeavesNoSnapshot() {
  TestChain t("rejected_boundary_snapshot", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t boundary = 2 * static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  TEST(mineUpTo(t, miner, boundary));
  const size_t snapshotsBefore = VaultCoreTestAccess::epochSnapshotCount(t.chain);

  const uint64_t unbackedFee = 1;
  TEST(!mineAndConnect(t, nextBlockTemplate(t, miner, true, unbackedFee)));
  TEST(t.chain.getCurrentBlockchainHeight() == boundary);
  TEST(VaultCoreTestAccess::epochSnapshotCount(t.chain) == snapshotsBefore);

  TEST(mineAndConnect(t, nextBlockTemplate(t, miner, true)));
  TEST(VaultCoreTestAccess::epochSnapshotCount(t.chain) == snapshotsBefore + 1);
  TEST(VaultCoreTestAccess::newestEpochSnapshotHeight(t.chain) == boundary);
}

// A coinbase basket vote counts from the first v11 block. Testnet epochs are 10
// blocks with a quorum of 4; v11 here starts at height 35, inside epoch [30,40).
constexpr uint32_t FCI_TEST_FIRST_V11 = 35;
// A price moves at most 5% per epoch, so doubling it takes fifteen voting epochs.

const std::function<void(CurrencyBuilder&)> fciTestSchedule = [](CurrencyBuilder& builder) {
  builder.testnet(true);
  builder.upgradeHeightV11(FCI_TEST_FIRST_V11 - 1);
};

bool mineVotingUpTo(TestChain& t, const AccountPublicAddress& miner, uint32_t nextHeight, uint32_t multiple) {
  TransactionExtraMinerBasketVote vote{};
  vote.present_mask = 0x7f;
  vote.power = multiple * parameters::FCI_BASELINE_POWER;
  vote.milk = multiple * parameters::FCI_BASELINE_MILK;
  vote.bread = multiple * parameters::FCI_BASELINE_BREAD;
  vote.beef = multiple * parameters::FCI_BASELINE_BEEF;
  vote.gas = multiple * parameters::FCI_BASELINE_GAS;
  vote.rice = multiple * parameters::FCI_BASELINE_RICE;
  vote.eggs = multiple * parameters::FCI_BASELINE_EGGS;
  while (t.chain.getCurrentBlockchainHeight() < nextHeight) {
    Block b = nextBlockTemplate(t, miner, true);
    if (multiple != 0 && !addMinerBasketVoteToExtra(b.baseTransaction.extra, vote)) return false;
    if (!mineAndConnect(t, b)) return false;
  }
  return true;
}

bool sameFciState(const TestChain& a, const TestChain& b) {
  const auto x = VaultCoreTestAccess::fciState(a.chain);
  const auto y = VaultCoreTestAccess::fciState(b.chain);
  return x.medianPrices == y.medianPrices && x.lastQuorumEpochs == y.lastQuorumEpochs &&
         x.indexCents == y.indexCents && x.hearthstoneCents == y.hearthstoneCents &&
         x.quarterPriceSums == y.quarterPriceSums && x.quarterEpochs == y.quarterEpochs;
}

void testFciVotesBeforeV11AreNotCounted() {
  TestChain t("fci_legacy_votes", fciTestSchedule);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const auto untouched = VaultCoreTestAccess::fciState(t.chain);
  TEST(mineVotingUpTo(t, miner, FCI_TEST_FIRST_V11, 3));
  TEST(mineVotingUpTo(t, miner, 41, 0));
  const auto state = VaultCoreTestAccess::fciState(t.chain);
  TEST(state.indexCents == parameters::FCI_INDEX_SCALE);
  TEST(state.medianPrices == untouched.medianPrices);
  TEST(t.chain.currentHearthState().fciIndexCents == parameters::FCI_INDEX_SCALE);
  TEST(mineVotingUpTo(t, miner, 191, 2));
  TEST(VaultCoreTestAccess::fciState(t.chain).indexCents == 2 * parameters::FCI_INDEX_SCALE);
}

void testFciReorgAcrossTheV11Switch() {
  TestChain t("fci_switch", fciTestSchedule);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineVotingUpTo(t, miner, FCI_TEST_FIRST_V11, 3));
  TEST(mineVotingUpTo(t, miner, 40, 1));
  TEST(mineVotingUpTo(t, miner, 52, 2));
  const auto before = VaultCoreTestAccess::fciState(t.chain);
  const HearthState hearthBefore = t.chain.currentHearthState();
  TEST(before.indexCents == 105);

  std::vector<Block> mined;
  for (uint32_t h = 1; h < 52; ++h) mined.push_back(VaultCoreTestAccess::blockAt(t.chain, h));

  for (uint32_t low : {48u, 32u}) {
    while (t.chain.getCurrentBlockchainHeight() > low) VaultCoreTestAccess::disconnectBlock(t.chain);
    for (uint32_t h = low; h < 52; ++h) TEST(mineAndConnect(t, mined[h - 1]));
  }
  TEST(t.chain.currentHearthState() == hearthBefore);
  TEST(VaultCoreTestAccess::fciState(t.chain).medianPrices == before.medianPrices);

  TestChain fresh("fci_switch_fresh", fciTestSchedule);
  TEST(fresh.ok);
  for (const Block& b : mined) TEST(mineAndConnect(fresh, b));
  TEST(fresh.chain.currentHearthState() == hearthBefore);
  TEST(sameFciState(t, fresh));

  t.chain.rebuildCache();
  TEST(sameFciState(t, fresh));
}

void testFciRollbackOfALegacyBlockLeavesTheVotes() {
  TestChain t("fci_legacy_rollback", fciTestSchedule);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineVotingUpTo(t, miner, 40, 0));
  TEST(mineVotingUpTo(t, miner, 184, 2));
  VaultCoreTestAccess::rollbackTipVoteAs(t.chain, BLOCK_MAJOR_VERSION_10);
  TEST(mineVotingUpTo(t, miner, 191, 0));
  TEST(VaultCoreTestAccess::fciState(t.chain).indexCents == 2 * parameters::FCI_INDEX_SCALE);
}

// Five of the 15 epochs from v11 count 105% of the starting prices, so the
// average is 101.7% of 158 cents; the last epoch alone would give 165.
void testFciTargetIsTheAverageAtV12() {
  const std::function<void(CurrencyBuilder&)> averageSchedule = [](CurrencyBuilder& builder) {
    fciTestSchedule(builder);
    builder.upgradeHeightV12(169);
  };
  TestChain t("fci_average", averageSchedule);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineVotingUpTo(t, miner, 130, 0));
  TEST(mineVotingUpTo(t, miner, 140, 2));
  TEST(mineVotingUpTo(t, miner, 181, 0));
  TEST(VaultCoreTestAccess::fciState(t.chain).hearthstoneCents == 161);
}

// A testnet quarter is 180 blocks. The quarter's price sums are not stored, so
// a pop across its end and a restart must both rebuild them from the blocks.
void testFciQuarterSumsAcrossAReorgAndARestart() {
  const AccountPublicAddress miner = newMinerAddress();
  std::filesystem::path dir;
  std::vector<Block> mined;
  {
    TestChain t("fci_quarter", fciTestSchedule);
    TEST(t.ok);
    TEST(mineVotingUpTo(t, miner, 205, 2));
    const auto before = VaultCoreTestAccess::fciState(t.chain);
    TEST(before.quarterEpochs == 2);
    TEST(before.quarterPriceSums[0] == 2 * before.medianPrices[0]);
    for (uint32_t h = 1; h < 205; ++h) mined.push_back(VaultCoreTestAccess::blockAt(t.chain, h));

    for (const uint32_t height : {195u, 172u}) {
      while (t.chain.getCurrentBlockchainHeight() > height) VaultCoreTestAccess::disconnectBlock(t.chain);
      for (uint32_t h = height; h < 205; ++h) TEST(mineAndConnect(t, mined[h - 1]));
      const auto replayed = VaultCoreTestAccess::fciState(t.chain);
      TEST(replayed.quarterPriceSums == before.quarterPriceSums);
      TEST(replayed.quarterEpochs == before.quarterEpochs);
    }
    t.keepDirectory = true;
    dir = t.dir;
    TEST(t.chain.deinit());
  }
  {
    TestChain fresh("fci_quarter_fresh", fciTestSchedule);
    TEST(fresh.ok);
    for (const Block& b : mined) TEST(mineAndConnect(fresh, b));
    struct Restarted {
      Logging::LoggerGroup log;
      Currency currency;
      RealTimeProvider timeProvider;
      tx_memory_pool pool;
      Blockchain chain;
      Restarted()
          : currency(TestChain::configuredCurrency(log, fciTestSchedule)),
            pool(currency, chain, timeProvider, log),
            chain(currency, pool, log, false, false) {}
    } restarted;
    TEST(restarted.chain.init(dir.string(), true));
    const auto state = VaultCoreTestAccess::fciState(restarted.chain);
    const auto synced = VaultCoreTestAccess::fciState(fresh.chain);
    TEST(restarted.chain.getCurrentBlockchainHeight() == 205);
    TEST(state.quarterEpochs == 2);
    TEST(state.quarterPriceSums == synced.quarterPriceSums);
    TEST(state.medianPrices == synced.medianPrices);
    TEST(state.indexCents == synced.indexCents);
    restarted.chain.deinit();
  }
  std::filesystem::remove_all(dir);
}

int main() {
  testCdInterestCompounding();
  testLegacyDepositWithdrawsForPrincipal();
  testCdInterestStopsAtMaturity();
  testCdYieldFloor();
  testCdEarningWindowMatchesPayout();
  testCommitmentAssetClassification();
  testRebuildCacheKeepsHearthSeed();
  testSettleAssetFlows();
  testValidateSettlementBasics();
  testCoinbaseRejectsEverySettlementTag();
  testAuntPolHearthPairsAtV11EpochBoundary();
  testRejectedBlockUnwindsVaultSpend();
  testVaultUtxoSetLpSurvivesSerialize();
  testVaultReorgKeepsOlderUtxos();
  testVaultSpentSurvivesSerialize();
  testVersionGatesUseConsensusAuthority();
  testVersionHelpersAgree();
  testValidateSettlementSwapCurve();
  testValidateSettlementLimitDeposit();
  testHeatwaveTagCutoffHeight();
  testLimitFillsOnTheCurve();
  testSeedLpSharesMakeFirstDepositFair();
  testHeatMetricsSeedRedemptionPrice();
  testSwapPriceBand();
  testCdActivationHeight();
  testTestnetRunsV11PastTheBootstrap();
  testStoredChainFromAnotherScheduleRollsBack();
  testUserOrderIdsNeverCarryThePoolPrefix();
  testPoolSettlementRefusesAliasTagAtV11();
  testPoolDropsRegistrationFailingTheOwnerRule();
  testMultisigOutputPredicateFollowsTheVersion();
  testNewMultisigOutputsRefusedFromV11();
  testPoolAndBlocksTakeNoNewMultisigOutputAtV11();
  testLegacyMultisigDepositsStayWithdrawable();
  testSignatureSetsMustMatchInputs();
  testCoinbaseMintsOnlyKeyOutputsFromV11();
  testCoinbaseCommitmentIsNoRingMemberFromV11();
  testBankingIndexTallyAndReversal();
  testBankingIndexSerializationRoundtrip();
  testFiftyFiftySplitDust();
  testNoSingleSidedLpMints();
  testCanonicalSpotPriceScale();
  testAuntPolFundTagRoundtrip();
  testLimitWithdrawOwnershipProofRoundtrip();
  testCdBonusClaimTagRoundtrip();
  testVaultSpendNoSurplusBurn();
  testVaultPartitionIsolation();
  testVaultSurplusMintRoundtrip();
  testVaultPopSymmetry();
  testVaultAllBalancesSaturate();
  testVaultSelectUtxosDeterministicTies();
  testHearthSellIntoPoolBandConservesHeat();
  testHearthBuyFromPoolBandConservesHeat();
  testHearthBandSweepsNeverLowerK();
  testHearthOrderbookStateSurvivesRestart();
  testHearthOracleResistsShortPump();
  testHearthMintCapPerBlock();
  testAuntPolHearthSkipsPushedPool();
  testHearthBackstopBoundedByReserves();
  testLimitDepositBounds();
  testWithdrawnDepositsPrunedAndRestored();
  testLimitOrderKeysUnlinkable();
  testHeatSupplyCountsOnlyXfgValuedFees();
  testAuctionSettlesWholeOrNotAtAll();
  testLimitOrderCancelTag();
  testCdCreationFeeWithheldForAuntPolHearth();
  testHearthStateCommittedByProofOfWork();
  testSpotHistoryCoversDeepestRollback();
  testBlockConnectEnforcesHearthStateAndRemint();
  testChainMinesThroughV11();
  testV11BlockRefusesSpendBelowTheFloor();
  testLegacySpendCapRefusesExcessSpendAtV11();
  testBlockTemplateKeepsLegacySpendCap();
  testLegacySpendCapOffBeforeV11();
  testLegacySpendCapCountsOnlyRingSpendableCommitments();
  testLegacySpendCapRetiresPreHeatwaveBurns();
  testLegacySpendCapCountsCommitmentTransfers();
  testFailedPushLeavesLegacySpendCapUnchanged();
  testLegacySpendCapSurvivesBlockCacheRoundTrip();
  testLimitOrderAddressHashMatchesKeys();
  testRestingOrderListFollowsEveryChange();
  testRebuildCacheForgetsUnreplayedDeposits();
  testHeatRingsAfterHeatwave();
  testMarkerTermRingsAfterHeatwave();
  testPoolMarkerIsNoRingMemberForTransferOrSpend();
  testLpRemovePaysTheDeclaredAmounts();
  testOutputCheckUsesTheNetworkTermRange();
  testMarketSellAuthRoundTrips();
  testCommitmentOutputsSurviveRestart();
  testBlockPopKeepsEarlierOutputs();
  testCommitmentSpendConnectsOnce();
  testNodeDecoysAreRingValid();
  testLimitOrdersDueForWithdraw();
  testAliasRegistrationFeeBurned();
  testAuntPolHearthCdCreationFeePushPop();
  testAuntPolHearthMintPremiumPushPop();
  testAuntPolFeeTagRules();
  testAuntPolFeeIsNotMinerFee();
  testAuntPolFeeEpochCounter();
  testAuntPolFeeBuyBoundedByOracleBand();
  testAuntPolFeeBuyCarries();
  testAuntPolFeeBuyBoundaryPopAndRebuild();
  testAuntPolFeePopAndCache();
  testFundHeatCreditsReserveOnlyAndPopsExactly();
  testFundHeatBlockPopAndRebuild();
  testFundXfgIsRefusedAtV11();
  testAuntPolFeeBoundaryPopAfterRestart();
  testTag0x1DIsUnknownBeforeV11();
  testFormerVaultKeyImageIsOrdinary();
  testAliasBurnTotalPushPop();
  testOrderbookBootstrapEndsAtTheNetworksHeight();
  testAliasBurnOnlyWhenRegistrationSucceeds();
  testAliasTagsRefusedInV11Settlement();
  testAliasTagsNotAppliedByV11Block();
  testAliasBurnsRemintedQuarterly();
  testV10BlockTagsAreNeitherAppliedNorReversed();
  testAuntPolFeeBuyOracleIgnoresHeldDownSpot();
  testRejectedEpochBoundaryBlockLeavesNoSnapshot();
  testV10MintFollowsTheReleasedNodeRule();
  testV10MintAuthArithmetic();
  testV10SwapTagTransactionIsHeldToPlainBalance();
  testV11CoinbasePaysOnlyNotes();
  testV11RefusesTwoOutputsToOneKey();
  testHeatDustSinksToAuntPolHearthFromV11();
  testV11NoteOutputsAreOnTheTable();
  testV11FeeFloorPerOutput();
  testFciVotesBeforeV11AreNotCounted();
  testFciReorgAcrossTheV11Switch();
  testFciRollbackOfALegacyBlockLeavesTheVotes();
  testFciTargetIsTheAverageAtV12();
  testFciQuarterSumsAcrossAReorgAndARestart();
  fprintf(stderr, "=== AuntPol/Core Tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
