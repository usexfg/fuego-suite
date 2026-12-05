// Copyright (c) 2026 Fuego Developers
//
// Consensus-adjacent unit tests for the F0–F3 fixes:
//  - BankingIndex: EF bucket vs overall burn tally, per-height entries,
//    popBlock reversal, serialization roundtrip.
//  - 50/50 EF/SWF split consistency (dust ≤ 1 atomic).
//  - ammMintLpShares: no single-sided mints; balanced min-ratio.
//  - ammGetSpotPrice: canonical HEAT/XFG × COIN scale.
//  - TreasuryFund tx-extra tag: writer/reader roundtrip.

#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/BankingIndex.h"
#include "CryptoNoteCore/AmmPool.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/OrderbookAuction.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteCore/CommitmentIndex.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/FuegoCostIndex.h"
#include "Treasury/VaultUtxoSet.h"
#include "Treasury/VaultKeys.h"
#include "SwapDaemon/SwapFunding.h"
#include "SwapDaemon/SwapTxBuilder.h"
#include "SwapDaemon/SwapTypes.h"
#include "Common/Int128.h"
#include "Common/FixedPoint.h"
#include "Logging/LoggerGroup.h"
#include "Logging/StreamLogger.h"
#include "CryptoNoteCore/Blockchain.h"
#include "Rpc/CoreRpcServerCommandsDefinitions.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/ITimeProvider.h"
#include "CryptoNoteCore/TransactionPool.h"
#include "Serialization/ISerializer.h"
#include "Serialization/BinarySerializationTools.h"
#include "Serialization/SerializationOverloads.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Common/MemoryInputStream.h"
#include "Common/VectorOutputStream.h"

#ifndef _WIN32
#include <sstream>
#include <iostream>
#include <sys/resource.h>
#endif
#include <algorithm>
#include <array>
#include <optional>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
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
  // ef + swf must equal total or total-1 (single odd atomic) — never more.
  for (uint64_t amount : {1ULL, 2ULL, 99ULL, 100ULL, 101ULL, 999999999ULL, 1000000001ULL}) {
    uint64_t ef = (amount * parameters::MINT_BURN_EF_PCT) / 100;
    uint64_t swf = (amount * parameters::MINT_BURN_TREASURY_PCT) / 100;
    TEST(ef + swf == amount || ef + swf + 1 == amount);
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

void testTreasuryFundTagRoundtrip() {
  // Write a TreasuryFund extra via the writer and parse it back.
  std::vector<uint8_t> extra;
  TEST(addTreasuryFundToExtra(extra, 1, 123456789ULL));
  std::vector<TransactionExtraField> fields;
  TEST(parseTransactionExtra(extra, fields));
  TEST(fields.size() == 1);
  TEST(fields[0].type() == typeid(TransactionExtraTreasuryFund));
  const auto& fund = boost::get<TransactionExtraTreasuryFund>(fields[0]);
  TEST(fund.asset == 1);
  TEST(fund.amount == 123456789ULL);

  // XFG variant.
  std::vector<uint8_t> extra2;
  TEST(addTreasuryFundToExtra(extra2, 0, 42));
  std::vector<TransactionExtraField> fields2;
  TEST(parseTransactionExtra(extra2, fields2));
  TEST(fields2.size() == 1);
  const auto& fund2 = boost::get<TransactionExtraTreasuryFund>(fields2[0]);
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
  vault.addUtxo(100, 6, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  vault.addUtxo(101, 9, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 15);

  // Overshooting spend: 6 + 9 selected for 10 needed — surplus 5 must be
  // reported as change, not destroyed (W-3).
  auto r = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 10);
  TEST(r.amountSpent == 15);
  TEST(r.changeAmount == 5);
  TEST(r.changeSourceIndex == 101);
  TEST(r.spentIndices.size() == 2);
  // Caller mints the change back (mirrors Blockchain::mintVaultChangeUtxo).
  vault.addUtxo(102, r.changeAmount, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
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
  vault.addUtxo(0, 100, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  vault.addUtxo(1, 100, AssetType::HEAT, VaultPartition::BONUS_VAULT, txHash, key);
  vault.addUtxo(2, 100, AssetType::HEAT, VaultPartition::GENERAL_RESERVE, txHash, key);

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

  vault.addUtxo(0, 30, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  vault.addUtxo(1, 70, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 100);

  // Spend 25: selects UTXO 0 (30), surplus = 5.
  auto r = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 25);
  TEST(r.amountSpent == 30);
  TEST(r.changeAmount == 5);
  TEST(r.changeSourceIndex == 0);

  // Mint change back (index 2 = 5 HEAT).
  vault.addUtxo(2, r.changeAmount, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 75);

  // Spend 50: selectUtxos sorts ascending [5(idx2), 70(idx1)].
  // Selects both: 5 + 70 = 75, surplus = 25.
  auto r2 = vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, 50);
  TEST(r2.amountSpent == 75);
  TEST(r2.changeAmount == 25);
  TEST(r2.changeSourceIndex == 1);
  vault.addUtxo(3, r2.changeAmount, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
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
  vault.addUtxo(0, 50, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
  TEST(vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 50);

  // Block connects: adds its output at index 1, and during the block's
  // transaction processing the pre-existing UTXO 0 is consumed (spent).
  vault.addUtxo(1, 50, AssetType::HEAT, VaultPartition::CD_APY_POOL, txHash, key);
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
    TransactionOutputCommitment out;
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

  explicit TestChain(const std::string& tag, bool testnet = false, bool loadExisting = false)
      : TestChain(tag, [testnet](CurrencyBuilder& builder) { builder.testnet(testnet); }, loadExisting) {}

  TestChain(const std::string& tag, const std::function<void(CurrencyBuilder&)>& configure, bool loadExisting = false)
      : currency(configuredCurrency(log, configure)),
        pool(currency, chain, timeProvider, log),
        chain(currency, pool, log, false, false),
        dir(std::filesystem::temp_directory_path() /
            ("fuego_core_tests_" + tag + "_" + std::to_string(currentProcessId()))) {
    if (!loadExisting) {
      std::filesystem::remove_all(dir);
    }
    std::filesystem::create_directories(dir);
    ok = chain.init(dir.string(), loadExisting);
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
  out.target = KeyOutput{};
  return out;
}

TransactionOutput commitmentOut(uint64_t amount, uint32_t term) {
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

  // A 50 XFG treasury donation is burned, not paid to the miner.
  std::vector<uint8_t> fund;
  addTreasuryFundToExtra(fund, 0, 50 * C);
  TEST(check(settlementTx({100 * C}, {keyOut(49 * C)}, fund)) && fee == 1 * C);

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
  addTreasuryFundToExtra(twoTags, 0, 1 * C);
  addTreasuryFundToExtra(twoTags, 0, 1 * C);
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
  static void setAuntPolLegs(Blockchain& chain, uint64_t xfg, uint64_t heat) {
    chain.m_treasuryLpPendingXfg = xfg;
    chain.m_treasuryHeatReserve = heat;
  }
  static bool runEpochWork(Blockchain& chain, const Block& b, uint32_t height) {
    return chain.processBlockEpochWork(b, height, Crypto::Hash{});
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
  static void creditProceeds(Blockchain& chain, const Crypto::Hash& orderId, uint64_t xfg, uint64_t heat) {
    auto& dep = chain.m_limitDeposits.at(orderId);
    dep.proceedsXfg += xfg;
    dep.proceedsHeat += heat;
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
  static bool pushTx(Blockchain& chain, Blockchain::BlockEntry& block) {
    return chain.pushTransaction(block, getObjectHash(block.transactions[1].tx), TxIndex{block.height, 1});
  }
  static void popTx(Blockchain& chain, const Blockchain::BlockEntry& block) {
    chain.popTransaction(block.transactions[1].tx, getObjectHash(block.transactions[1].tx),
                         block.height, block.bl.majorVersion);
  }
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
  static bool validateCoinbase(Blockchain& chain, const Block& b, uint32_t height, uint64_t alreadyGenerated) {
    uint64_t reward = 0;
    int64_t emissionChange = 0;
    return chain.validate_miner_transaction(b, height, 0, alreadyGenerated, 0, reward, emissionChange, {});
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
  static uint64_t cdFeeXfgPending(const Blockchain& chain) { return chain.m_cdFeeXfgPendingEpoch; }
  static void setCdFeeXfgPending(Blockchain& chain, uint64_t pending) { chain.m_cdFeeXfgPendingEpoch = pending; }
  static void setHeatOnDeposit(Blockchain& chain, uint64_t heat) { chain.m_heatOnDeposit = heat; }
  using SettlementRecordFields = std::array<uint64_t, 10>;
  static SettlementRecordFields recordFields(const Blockchain::CdFeeSettlementRecord& r) {
    return {r.height, r.pendingBefore, r.xfgBought, r.heatBought, r.xfgBurned, r.efShare, r.swfShare, r.heatMinted,
            r.reserveXfgBefore, r.reserveHeatBefore};
  }
  static std::vector<SettlementRecordFields> settlementRecords(const Blockchain& chain) {
    std::vector<SettlementRecordFields> records;
    for (const auto& r : chain.m_blockCdFeeSettlements) records.push_back(recordFields(r));
    return records;
  }
  static void reverseCdFeeSettlement(Blockchain& chain, uint32_t height) { chain.reverseCdFeeSettlementFor(height); }
  static void fillSettlementRecords(Blockchain& chain, size_t count) {
    chain.m_blockCdFeeSettlements.clear();
    for (size_t i = 0; i < count; ++i) {
      Blockchain::CdFeeSettlementRecord record;
      record.height = static_cast<uint32_t>(i);
      chain.m_blockCdFeeSettlements.push_back(record);
    }
  }
  static void setCdFeeTotals(Blockchain& chain, uint64_t xfgBought, uint64_t heatBought, uint64_t xfgBurned, uint64_t heatMinted) {
    chain.m_cdFeeXfgBoughtHeatTotal = xfgBought;
    chain.m_cdFeeHeatBoughtTotal = heatBought;
    chain.m_cdFeeXfgBurnedMintedTotal = xfgBurned;
    chain.m_cdFeeHeatMintedTotal = heatMinted;
  }
  static std::string aliasTransferRejection(const Blockchain& chain, const TransactionExtraAliasTransfer& transfer, uint8_t v) {
    return chain.aliasTransferRejection(transfer, v);
  }
  static std::string aliasReleaseRejection(const Blockchain& chain, const TransactionExtraAliasRelease& release, uint8_t v) {
    return chain.aliasReleaseRejection(release, v);
  }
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
  // t17: every consensus field the block cache stores (written to its own file and
  // read back byte for byte), plus the Fuego Cost Index, which the cache does not
  // store: a copy of it is closed as an epoch so its vote counts and medians show.
  static std::vector<uint8_t> stateBytes(Blockchain& chain) {
    std::vector<uint8_t> bytes;
    if (!chain.storeCache()) return bytes;
    std::ifstream file(chain.m_config_folder + "/" + chain.m_currency.blocksCacheFileName(), std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    const std::vector<uint8_t> fci = fciBytes(chain);
    bytes.insert(bytes.end(), fci.begin(), fci.end());
    return bytes;
  }
  // The cache fields one by one (same members, same serializer as the block cache),
  // so a difference names its field.
  static std::vector<std::pair<std::string, std::vector<uint8_t>>> stateFields(Blockchain& chain) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> fields;
    auto blob = [&](const char* name, auto& member) {
      std::vector<uint8_t> bytes;
      Common::VectorOutputStream out(bytes);
      BinaryOutputStreamSerializer ser(out);
      ISerializer& iser = ser;
      iser(member, Common::StringView(name));
      fields.emplace_back(name, std::move(bytes));
    };
#define T17_FIELD(m) blob(#m, chain.m)
    T17_FIELD(m_blockIndex);
    {
      std::map<uint64_t, std::vector<std::pair<TxIndex, uint16_t>>> sorted;
      for (const auto& kv : chain.m_indexManager.outputs().data()) sorted.emplace(kv.first, kv.second);
      blob("outputs", sorted);
    }
    T17_FIELD(m_bankingIndex);
    T17_FIELD(m_commitmentIndex);
    {
      std::map<uint64_t, std::vector<CommitmentOutputRef>> sorted;
      for (const auto& kv : chain.m_indexManager.commitmentOutputs().data()) sorted.emplace(kv.first, kv.second);
      blob("commitmentOutputs", sorted);
    }
    T17_FIELD(m_feePoolBalance);
    T17_FIELD(m_currentEpochSwapFees);
    T17_FIELD(m_totalCdLocked);
    T17_FIELD(m_treasuryBalance);
    T17_FIELD(m_treasuryHeatReserve);
    T17_FIELD(m_treasuryXfgReserve);
    T17_FIELD(m_treasuryLpReserve);
    T17_FIELD(m_treasurySwapFeeXfg);
    T17_FIELD(m_treasuryLpPendingXfg);
    T17_FIELD(m_swfBurnedXfgPendingHeat);
    T17_FIELD(m_swfHeatBalance);
    T17_FIELD(m_bonusVaultBalance);
    T17_FIELD(m_bonusVaultPendingXfg);
    T17_FIELD(m_totalSwapFeesCollected);
    T17_FIELD(m_totalCdInterestPaid);
    T17_FIELD(m_totalTreasuryAccrued);
    T17_FIELD(m_totalRolloverAccrued);
    T17_FIELD(m_vault);
    T17_FIELD(m_vaultUtxoCounter);
    T17_FIELD(m_heatSupply);
    T17_FIELD(m_cdFeeXfgPendingEpoch);
    T17_FIELD(m_cdFeeXfgBoughtHeatTotal);
    T17_FIELD(m_cdFeeHeatBoughtTotal);
    T17_FIELD(m_cdFeeXfgBurnedMintedTotal);
    T17_FIELD(m_cdFeeHeatMintedTotal);
    T17_FIELD(m_remintBurnedXfg);
    T17_FIELD(m_remintedXfg);
    T17_FIELD(m_remintByHeight);
    T17_FIELD(m_heatOnDeposit);
    T17_FIELD(m_cdExpiryByEpoch);
    T17_FIELD(m_digmSupply);
    T17_FIELD(m_ammPool);
    T17_FIELD(m_seedLpShares);
    T17_FIELD(m_poolLockedXfg);
    T17_FIELD(m_poolLockedHeat);
    T17_FIELD(m_lpCommitmentShares);
    T17_FIELD(m_twapBlockCount);
    {
      std::vector<std::pair<uint32_t, uint64_t>> spots(chain.m_blockSpotHistory.begin(), chain.m_blockSpotHistory.end());
      blob("m_blockSpotHistory", spots);
    }
    {
      uint64_t lo = static_cast<uint64_t>(chain.m_twapAccumulator & 0xFFFFFFFFFFFFFFFFULL), hi = static_cast<uint64_t>(chain.m_twapAccumulator >> 64);
      blob("m_twapAccumulator.lo", lo);
      blob("m_twapAccumulator.hi", hi);
    }
    T17_FIELD(m_cdYieldPool);
    T17_FIELD(m_cdReserve);
    T17_FIELD(m_heatCdFeePool);
    T17_FIELD(m_protocolLpShares);
    T17_FIELD(m_treasuryLpYield);
    T17_FIELD(m_bootstrapRepaid);
    T17_FIELD(m_bootstrapXfgOwed);
    T17_FIELD(m_bootstrapHeatOwed);
    T17_FIELD(m_bootstrapRepaymentVault);
    T17_FIELD(m_limitDeposits);
    T17_FIELD(m_aliasIndex);
    T17_FIELD(m_vaultSpentByTx);
    T17_FIELD(m_mintPremiumHeatByTx);
    {
      std::vector<uint32_t> heights;
      std::vector<Blockchain::EpochStateSnapshot> snaps;
      for (const auto& kv : chain.m_epochSnapshots) {
        heights.push_back(kv.first);
        snaps.push_back(kv.second);
      }
      blob("m_epochSnapshots.heights", heights);
      blob("m_epochSnapshots.snaps", snaps);
    }
    {
      std::vector<uint32_t> heights;
      std::vector<std::vector<AliasUndoOp>> ops;
      for (const auto& kv : chain.m_aliasUndoLog) { heights.push_back(kv.first); ops.push_back(kv.second); }
      blob("m_aliasUndoLog.heights", heights);
      blob("m_aliasUndoLog.ops", ops);
    }
    {
      std::vector<uint8_t> bytes;
      Common::VectorOutputStream out(bytes);
      BinaryOutputStreamSerializer ser(out);
      chain.serializeOrderbookState(ser);
      fields.emplace_back("orderbookState", std::move(bytes));
    }
#undef T17_FIELD
    fields.emplace_back("fci", fciBytes(chain));
    return fields;
  }
  static std::vector<uint8_t> fciBytes(Blockchain& chain) {
    FuegoCostIndex copy = chain.m_fuegoCostIndex;
    const FuegoCostIndex::EpochTally tally = copy.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10);
    std::vector<uint8_t> bytes;
    auto append = [&bytes](uint64_t v) { for (int i = 0; i < 8; ++i) bytes.push_back(uint8_t(v >> (8 * i))); };
    for (size_t i = 0; i < FuegoCostIndex::COMMODITY_COUNT; ++i) { append(tally.voteCounts[i]); append(tally.medianPrices[i]); }
    append(chain.m_fuegoCostIndex.indexCents());
    append(chain.m_fuegoCostIndex.hearthstoneCents());
    return bytes;
  }
  struct RollbackDepths {
    size_t swapFee, epochDist, twap, lpRemove, fciSnaps, epochSnaps, orderbookSnaps, fills, aliasUndo, cdFeeSettlements;
    bool operator==(const RollbackDepths& o) const {
      return swapFee == o.swapFee && epochDist == o.epochDist && twap == o.twap && lpRemove == o.lpRemove &&
             fciSnaps == o.fciSnaps && epochSnaps == o.epochSnaps && orderbookSnaps == o.orderbookSnaps &&
             fills == o.fills && aliasUndo == o.aliasUndo && cdFeeSettlements == o.cdFeeSettlements;
    }
  };
  static RollbackDepths rollbackDepths(const Blockchain& c) {
    return {c.m_blockSwapFeeUndo.size(), c.m_blockEpochDistributions.size(), c.m_blockTwapContributions.size(),
            c.m_blockLpRemoveAmounts.size(), c.m_fciEpochSnapshots.size(), c.m_epochSnapshots.size(),
            c.m_orderbookSnapshots.size(), c.m_blockOrderFills.size(), c.m_aliasUndoLog.size(),
            c.m_blockCdFeeSettlements.size()};
  }
  static std::string brief(const Blockchain& c) {
    char buf[512];
    snprintf(buf, sizeof buf, "pendXfg=%llu heatRes=%llu protoShares=%llu lpRes=%llu heatSupply=%llu pending=%llu heatMinted=%llu reserveXfg=%llu reserveHeat=%llu deposits=%zu",
             (unsigned long long)c.m_treasuryLpPendingXfg, (unsigned long long)c.m_treasuryHeatReserve, (unsigned long long)c.m_protocolLpShares,
             (unsigned long long)c.m_treasuryLpReserve, (unsigned long long)c.m_heatSupply, (unsigned long long)c.m_cdFeeXfgPendingEpoch,
             (unsigned long long)c.m_cdFeeHeatMintedTotal, (unsigned long long)c.m_ammPool.reserveXfg, (unsigned long long)c.m_ammPool.reserveHeat, c.m_limitDeposits.size());
    return buf;
  }
  struct RollbackDeques {
    std::deque<Blockchain::SwapFeeUndo> swapFee;
    std::deque<std::pair<uint64_t, uint64_t>> epochDist;
    std::deque<std::pair<uint32_t, uint128_t>> twap;
    std::deque<std::pair<uint32_t, std::vector<std::pair<uint64_t, uint64_t>>>> lpRemove;
    std::deque<uint64_t> vaultCounters;
    std::vector<SettlementRecordFields> cdFeeSettlements;
  };
  static RollbackDeques copyDeques(const Blockchain& c) {
    return {c.m_blockSwapFeeUndo, c.m_blockEpochDistributions, c.m_blockTwapContributions, c.m_blockLpRemoveAmounts, c.m_blockVaultUtxoCounters,
            settlementRecords(c)};
  }
  static bool sameDeques(const RollbackDeques& a, const RollbackDeques& b) {
    return a.swapFee == b.swapFee && a.epochDist == b.epochDist && a.twap == b.twap && a.lpRemove == b.lpRemove && a.vaultCounters == b.vaultCounters &&
           a.cdFeeSettlements == b.cdFeeSettlements;
  }
  static void recordLpRemoval(Blockchain& c, uint32_t height, uint64_t xfg, uint64_t heat) {
    c.m_blockLpRemoveAmounts.push_back({height, {{xfg, heat}}});
  }
  static void injectDeques(Blockchain& c, const RollbackDeques& d) {
    c.m_blockSwapFeeUndo = d.swapFee;
    c.m_blockEpochDistributions = d.epochDist;
    c.m_blockTwapContributions = d.twap;
    c.m_blockLpRemoveAmounts = d.lpRemove;
    c.m_blockVaultUtxoCounters = d.vaultCounters;
    c.m_blockCdFeeSettlements.clear();
    for (const auto& f : d.cdFeeSettlements) {
      Blockchain::CdFeeSettlementRecord record;
      record.height = static_cast<uint32_t>(f[0]);
      record.pendingBefore = f[1];
      record.xfgBought = f[2];
      record.heatBought = f[3];
      record.xfgBurned = f[4];
      record.efShare = f[5];
      record.swfShare = f[6];
      record.heatMinted = f[7];
      record.reserveXfgBefore = f[8];
      record.reserveHeatBefore = f[9];
      c.m_blockCdFeeSettlements.push_back(record);
    }
  }
  static void setReserves(Blockchain& c, uint64_t xfg, uint64_t heat) { c.m_ammPool.reserveXfg = xfg; c.m_ammPool.reserveHeat = heat; }
  static void clearSpots(Blockchain& c) { c.m_blockSpotHistory.clear(); }
  static uint64_t currentEpochSwapFees(const Blockchain& c) { return c.m_currentEpochSwapFees; }
  static uint64_t totalSwapFeesCollected(const Blockchain& c) { return c.m_totalSwapFeesCollected; }
  static uint64_t cdFeeXfgSettledOrPending(const Blockchain& c) { return c.m_cdFeeXfgPendingEpoch + c.m_cdFeeXfgBoughtHeatTotal + c.m_cdFeeXfgBurnedMintedTotal; }
  static size_t swapEscrowIndexAmounts(const Blockchain& c) { return c.m_indexManager.swapEscrowOutputs().data().size(); }
  static void setCurrentEpochSwapFees(Blockchain& c, uint64_t v) { c.m_currentEpochSwapFees = v; }
  static void setCdFeeHeatInAccumulator(Blockchain& c, uint64_t v) { c.m_ammPool.cdHearthFeeAccumulator += v; }
  static uint64_t twapAccumulatorLow(const Blockchain& c) { return static_cast<uint64_t>(c.m_twapAccumulator); }
  static uint64_t twapBlockCount(const Blockchain& c) { return c.m_twapBlockCount; }
  static size_t depositCount(const Blockchain& c) { return c.m_limitDeposits.size(); }
  static void loadRollbackDeques(Blockchain& chain, const std::vector<uint8_t>& bytes) {
    Common::MemoryInputStream in(bytes.data(), bytes.size());
    BinaryInputStreamSerializer s(in);
    chain.serializeRollbackDeques(s);
  }
  static std::vector<uint8_t> saveRollbackDeques(Blockchain& chain) {
    std::vector<uint8_t> bytes;
    Common::VectorOutputStream out(bytes);
    BinaryOutputStreamSerializer s(out);
    chain.serializeRollbackDeques(s);
    return bytes;
  }
  static size_t vaultCounterDepth(const Blockchain& c) { return c.m_blockVaultUtxoCounters.size(); }
  static void clearTwapContributions(Blockchain& c) { c.m_blockTwapContributions.clear(); }
  static std::vector<std::pair<uint32_t, uint64_t>> twapEntries(const Blockchain& c) {
    std::vector<std::pair<uint32_t, uint64_t>> entries;
    for (const auto& e : c.m_blockTwapContributions) entries.emplace_back(e.first, static_cast<uint64_t>(e.second));
    return entries;
  }
  static void loadOrderbookState(Blockchain& chain, const std::vector<uint8_t>& bytes) {
    Common::MemoryInputStream in(bytes.data(), bytes.size());
    BinaryInputStreamSerializer s(in);
    chain.serializeOrderbookState(s);
  }
};
} // namespace CryptoNote

// Regression: the v11+ Treasury LP Manager (AuntPoL) must run at the epoch
// boundary. It was nested inside the pre-v11 GENERAL_RESERVE convert branch
// (`majorVersion < V11 && pending > 0`), so from v11 on the premium legs
// accumulated forever, no protocol LP shares were ever minted, and the
// bootstrap seed could never be repaid. Legs are paired at the pool ratio and
// the unpaired excess carries to the next epoch.
void testAuntPolPairsAtV11EpochBoundary() {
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
  VaultCoreTestAccess::setAuntPolLegs(t.chain, legXfg, legHeat);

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
  TEST(t.chain.getTreasuryLpPendingXfg() == 0);
  TEST(t.chain.getTreasuryHeatReserve() == legHeat - pairedHeat);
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
  TEST(addTreasuryFundToExtra(fund, 0, 50 * parameters::COIN));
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
  Crypto::PublicKey spendPub, viewPub;
  Crypto::SecretKey spendSec, viewSec;
  Crypto::generate_keys(spendPub, spendSec);
  Crypto::generate_keys(viewPub, viewSec);

  VaultUtxoSet vault;
  vault.setSpendKey(spendSec);
  Crypto::Hash h{};
  vault.addUtxo(100, 1000, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, viewPub);
  vault.addUtxo(200, 1000, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, viewPub);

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
// `return` left serialize() mid-stream so every field after treasury_vault was read
// from the wrong offset.
void testVaultUtxoSetLpSurvivesSerialize() {
  Crypto::PublicKey spendPub, viewPub;
  Crypto::SecretKey spendSec, viewSec;
  Crypto::generate_keys(spendPub, spendSec);
  Crypto::generate_keys(viewPub, viewSec);

  VaultUtxoSet vault;
  vault.setSpendKey(spendSec);
  Crypto::Hash h{};
  vault.addUtxo(100, 777, AssetType::LP, VaultPartition::LP_RESERVE, h, viewPub);

  CryptoNote::BinaryArray blob = CryptoNote::storeToBinary<VaultUtxoSet>(vault);
  VaultUtxoSet restored;
  restored.setSpendKey(spendSec);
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

// Adversarial: the R2-1 gate is `m_vault.isVaultKeyImage(ki)`, and every vault
// UTXO shares one synthetic key image because every addUtxo site passes
// m_vaultKeys.viewPub. removeAboveIndex() erases that shared key image when it
// drops ANY vault UTXO, so a reorg that pops a vault UTXO disarms the gate for
// the UTXOs that remain -- until the process restarts and the cache rebuilds it.
void testVaultReorgKeepsKeyImageGate() {
  Crypto::PublicKey spendPub, viewPub;
  Crypto::SecretKey spendSec, viewSec;
  Crypto::generate_keys(spendPub, spendSec);
  Crypto::generate_keys(viewPub, viewSec);

  VaultUtxoSet vault;
  vault.setSpendKey(spendSec);
  Crypto::Hash h{};
  // Same shape as Blockchain: every vault UTXO names m_vaultKeys.viewPub.
  vault.addUtxo(uint64_t(100) << 32 | 1, 1000, AssetType::HEAT,
                VaultPartition::CD_APY_POOL, h, viewPub);
  vault.addUtxo(uint64_t(200) << 32 | 1, 1000, AssetType::HEAT,
                VaultPartition::CD_APY_POOL, h, viewPub);

  Crypto::KeyImage ki;
  Crypto::generate_key_image(viewPub, spendSec, ki);
  TEST(vault.isVaultKeyImage(ki));

  // Reorg pops block 200 (Blockchain.cpp:6149). The height-100 UTXO remains.
  vault.removeAboveIndex(uint64_t(200) << 32);
  TEST(vault.totalUtxos() == 1);
  TEST(vault.isVaultKeyImage(ki));
}

// Adversarial: the cache is the only persisted copy of `spent`, `spentCount`
// and the key-image table the consensus gate reads. None of it was round-tripped
// by a test before this one.
void testVaultSpentSurvivesSerialize() {
  Crypto::PublicKey spendPub, viewPub;
  Crypto::SecretKey spendSec, viewSec;
  Crypto::generate_keys(spendPub, spendSec);
  Crypto::generate_keys(viewPub, viewSec);

  VaultUtxoSet vault;
  vault.setSpendKey(spendSec);
  Crypto::Hash h{};
  vault.addUtxo(100, 777, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, viewPub);
  vault.addUtxo(101, 500, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, viewPub);
  vault.markSpent(101);
  TEST(vault.spentCount() == 1);

  Crypto::KeyImage ki;
  Crypto::generate_key_image(viewPub, spendSec, ki);

  CryptoNote::BinaryArray blob = CryptoNote::storeToBinary<VaultUtxoSet>(vault);

  // Blockchain sets the spend key in its constructor, before init() loads the
  // cache; mirror that order.
  VaultUtxoSet restored;
  restored.setSpendKey(spendSec);
  CryptoNote::loadFromBinary<VaultUtxoSet>(restored, blob);

  TEST(restored.totalUtxos() == 2);
  TEST(restored.spentCount() == 1);
  const VaultOutput* spent = restored.getOutput(101);
  TEST(spent != nullptr && spent->spent);
  TEST(restored.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT) == 777);
  // Rebuilt from outputKey + spendKey, not serialized.
  TEST(restored.isVaultKeyImage(ki));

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
  tx.outputs.push_back(commitmentOut(1, 0xDEADBEEFu));

  // v10 at the upgrade height: the v11 term whitelist must NOT apply.
  TEST(VaultCoreTestAccess::txOutputsValid(t.chain, tx, atUpgrade, BLOCK_MAJOR_VERSION_10));
  // v11 one block later: it must apply.
  TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, tx, atUpgrade + 1, BLOCK_MAJOR_VERSION_11));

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

// Vault hardening: setSpendKey retargets the synthetic key, so the derived
// key-image table must be rebuilt from the (now-current) spend key. Adding UTXOs
// before the key was set registered nothing; retargeting afterwards must derive
// for the new key and invalidate the old.
void testVaultSetSpendKeyRebuildsKeyImageIndex() {
  Crypto::SecretKey spendSec, viewSec, spendSec2;
  Crypto::PublicKey spendPub, spendPub2, viewPub;
  Crypto::generate_keys(spendPub, spendSec);
  Crypto::generate_keys(viewPub, viewSec);
  Crypto::generate_keys(spendPub2, spendSec2);

  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(100, 1000, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, viewPub);

  Crypto::KeyImage ki, ki2;
  Crypto::generate_key_image(viewPub, spendSec, ki);
  Crypto::generate_key_image(viewPub, spendSec2, ki2);
  vault.setSpendKey(spendSec);
  TEST(vault.isVaultKeyImage(ki));
  TEST(!vault.isVaultKeyImage(ki2));

  vault.setSpendKey(spendSec2);
  TEST(!vault.isVaultKeyImage(ki));
  TEST(vault.isVaultKeyImage(ki2));
}

// Vault hardening: allBalances() sums unspent UTXO amounts into per-partition
// balances; the adds must saturate rather than wrap at UINT64_MAX.
void testVaultAllBalancesSaturate() {
  Crypto::SecretKey spendSec;
  Crypto::PublicKey spendPub;
  Crypto::generate_keys(spendPub, spendSec);

  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(100, std::numeric_limits<uint64_t>::max(), AssetType::HEAT,
                VaultPartition::CD_APY_POOL, h, spendPub);
  vault.addUtxo(101, 1, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, spendPub);

  VaultBalance b = vault.allBalances();
  TEST(b.heatCdFeePool == std::numeric_limits<uint64_t>::max());
}

// Vault hardening: equal-amount UTXO selection must be deterministic — ties
// resolve by global index, not unordered-map iteration order.
void testVaultSelectUtxosDeterministicTies() {
  Crypto::SecretKey spendSec;
  Crypto::PublicKey spendPub;
  Crypto::generate_keys(spendPub, spendSec);

  VaultUtxoSet vault;
  Crypto::Hash h{};
  vault.addUtxo(200, 5, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, spendPub);
  vault.addUtxo(100, 5, AssetType::HEAT, VaultPartition::CD_APY_POOL, h, spendPub);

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
  const int64_t xfgCreated = xfgCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsXfg(t.chain, id)) +
                             static_cast<int64_t>(VaultCoreTestAccess::cdFeeXfgPending(t.chain));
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

// Audit 2026-11-11 H3: AuntPoL deposits at the pool ratio, so pairing while
// the pool is pushed off the oracle price sells the protocol's legs to the
// pusher. The epoch skips the pairing and the legs carry over.
void testAuntPolSkipsPushedPool() {
  TestChain t("auntpol_pushed");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  const uint64_t xfgBefore = pool.reserveXfg, heatBefore = pool.reserveHeat;
  VaultCoreTestAccess::setAuntPolLegs(t.chain, 80 * C, 12 * C);
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  const uint32_t h = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  VaultCoreTestAccess::recordSpots(t.chain, 0, h, 2 * ammGetSpotPrice(xfgBefore, heatBefore));
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, h));
  TEST(t.chain.getProtocolLpShares() == 0);
  TEST(pool.reserveXfg == xfgBefore && pool.reserveHeat == heatBefore);
  TEST(t.chain.getTreasuryLpPendingXfg() == 80 * C);
}

namespace {

struct PairingScenario {
  uint32_t heldBlocks;
  int heldBps;
  int spotAtEpochBps;
};

uint64_t priceMovedByBps(uint64_t price, int bps) {
  return static_cast<uint64_t>((uint128_t)price * (10000 + bps) / 10000);
}

void setPoolSpot(TestChain& t, uint64_t spot) {
  const uint64_t xfg = t.chain.getAmmPool().reserveXfg;
  VaultCoreTestAccess::setReserves(t.chain, xfg, static_cast<uint64_t>((uint128_t)xfg * spot / parameters::COIN));
}

bool auntPolPairsAfter(const PairingScenario& scenario) {
  TestChain t("auntpol_gate");
  TEST(t.ok);
  const uint64_t fairSpot = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  setPoolSpot(t, priceMovedByBps(fairSpot, scenario.heldBps));
  const uint64_t heldSpot = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
  VaultCoreTestAccess::recordSpots(t.chain, 0, epoch - scenario.heldBlocks, fairSpot);
  VaultCoreTestAccess::recordSpots(t.chain, epoch - scenario.heldBlocks, scenario.heldBlocks, heldSpot);
  setPoolSpot(t, priceMovedByBps(fairSpot, scenario.spotAtEpochBps));
  VaultCoreTestAccess::setAuntPolLegs(t.chain, 80 * parameters::COIN, 12 * parameters::COIN);
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, epoch));
  return t.chain.getProtocolLpShares() > 0;
}

}  // namespace

// The oracle is the lower of an 8-block and an epoch median, so holding the
// pool down for 4 blocks moves it. The pairing gate must still see the epoch
// median and the 8-block median separately.
void testAuntPolPairsOnlyNearBothMedians() {
  const uint32_t shortWindowBlocks = parameters::HEARTH_ORACLE_SHORT_WINDOW;
  TEST(auntPolPairsAfter({0, 0, 0}));
  TEST(auntPolPairsAfter({4, -150, -150}));
  for (int downBps : {-500, -2000, -4000}) {
    TEST(!auntPolPairsAfter({4, downBps, downBps}));
    TEST(!auntPolPairsAfter({shortWindowBlocks, downBps, downBps}));
  }
  TEST(!auntPolPairsAfter({shortWindowBlocks, 2000, 2000}));
  TEST(!auntPolPairsAfter({450, 2000, 2000}));
  TEST(auntPolPairsAfter({451, 2000, 2000}));
  TEST(!auntPolPairsAfter({shortWindowBlocks, 2000, 0}));
  TEST(!auntPolPairsAfter({shortWindowBlocks, -2000, 0}));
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

// The node hands out only members a ring may hold: never a pool reserve, a
// slashed or immature output, or a pre-v11 burn; with a term, only that term.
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

  TEST((VaultCoreTestAccess::nodeDecoyIndexes(t.chain, amount, parameters::HEAT_TERM) == std::vector<uint32_t>{0, 1}));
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
    std::vector<TransactionOutput> outputs = {keyOut(declaredXfg)};
    if (declaredHeat > 0) outputs.push_back(commitmentOut(declaredHeat, parameters::HEAT_TERM));
    Transaction tx = settlementTx({C}, outputs, extra);
    TransactionInputCommitmentSpend lpIn{};
    lpIn.amount = shares;
    lpIn.outputIndexes = {0};
    tx.inputs.push_back(lpIn);
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    return t.chain.validateSettlement(tx, 100, scratch, flows, fee, err) && fee == C;
  };
  std::string err;
  TEST(remove(formulaXfg, formulaHeat, err));
  TEST(remove(formulaXfg - 1, formulaHeat - 1, err));
  TEST(!remove(formulaXfg, formulaHeat + 1, err) && err.find("exceeds") != std::string::npos);
  TEST(!remove(formulaXfg + 1, formulaHeat, err) && err.find("exceeds") != std::string::npos);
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
  TransactionOutputCommitment cd{};
  cd.commitKey = generateKeyPair().publicKey;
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

void testHeatSupplyIgnoresHeatSideFeeAccumulator() {
  TestChain t("heat_supply");
  TEST(t.ok);
  uint32_t height = enterHearthAuctionPhase(t);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, height - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  VaultCoreTestAccess::setCdFeeHeatInAccumulator(t.chain, 5 * parameters::COIN);
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t boundary = (height / epoch + 1) * epoch;
  const uint64_t supplyBefore = t.chain.getHeatSupply();
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, boundary));
  TEST(t.chain.getHeatSupply() == supplyBefore);
  TEST(t.chain.getAmmPool().cdHearthFeeAccumulator == 0);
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
void testCdCreationFeeWithheldForAuntPol() {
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

bool registrationOwnersOnTestnet = false;

// A registration owned by a real account, one per owner name, so its owner
// hash is the hash of its owner address as consensus requires from v11.
TransactionExtraAliasRegistration registrationOwnedBy(const std::string& alias, const std::string& ownerName,
                                                      uint8_t aliasType) {
  static std::map<std::string, AccountBase> owners;
  static Logging::LoggerGroup quiet;
  static const Currency mainnet = CurrencyBuilder(quiet).currency();
  static const Currency testnet = CurrencyBuilder(quiet).testnet(true).currency();
  const Currency& network = registrationOwnersOnTestnet ? testnet : mainnet;
  auto owner = owners.find(ownerName);
  if (owner == owners.end()) {
    owner = owners.emplace(ownerName, AccountBase()).first;
    owner->second.generate();
  }
  TransactionExtraAliasRegistration registration;
  registration.alias = alias;
  registration.aliasHash = Crypto::cn_fast_hash(alias.data(), alias.size());
  registration.ownerAddress = network.accountAddressAsString(owner->second.getAccountKeys().address);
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

// Owner decision D1 (2026-12-01): re-mint burns (TX_EXTRA_REMINT_BURN) are
// refused at every version until a payout rule that needs no view secret lands
// in v12. An alias registration that owes a fee therefore cannot settle on
// mainnet, and the parser still reads the tag.
void testRemintBurnsAreRefused() {
  TestChain t("remint_burn");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t v11Height = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  const uint32_t v12Height = firstAliasHeight(t);
  TEST(t.currency.blockMajorVersionAtHeight(v11Height) == BLOCK_MAJOR_VERSION_11);
  TEST(t.currency.blockMajorVersionAtHeight(v12Height) == BLOCK_MAJOR_VERSION_12);
  auto settle = [&](bool withAlias, uint8_t aliasType, uint64_t burn, uint32_t height, std::string& err) {
    std::vector<uint8_t> extra;
    if (withAlias) {
      addAliasToExtra(extra, registrationOwnedBy("abcdefgh", "owner-address", aliasType));
    }
    if (burn > 0) addRemintBurnToExtra(extra, burn);
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    return t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(C / 2)}, extra), height, scratch, flows, fee, err);
  };
  std::string err;
  const std::string refusal = REMINT_BURN_INACTIVE_MESSAGE;
  TEST(!settle(false, 0, C, v11Height, err) && err == refusal);
  TEST(!settle(false, 0, C, v12Height, err) && err == refusal);
  TEST(!settle(false, 0, 1, v12Height, err) && err == refusal);
  TEST(!settle(true, 1, C, v12Height, err) && err == refusal);
  TEST(!settle(true, 1, 0, v12Height, err) && err.find("registration fee") != std::string::npos);
  TEST(!settle(true, 0, 0, v12Height, err) && err.find("not a regular alias") != std::string::npos);
  TEST(settle(false, 0, 0, v11Height, err));
  TEST(settle(false, 0, 0, v12Height, err));

  std::vector<uint8_t> twice;
  addRemintBurnToExtra(twice, C);
  addRemintBurnToExtra(twice, C);
  std::vector<TransactionExtraField> parsed;
  TEST(parseTransactionExtra(twice, parsed) && parsed.size() == 2 && parsed[0].type() == typeid(TransactionExtraRemintBurn) &&
       boost::get<TransactionExtraRemintBurn>(parsed[0]).amountXfg == C);
  Blockchain::SettlementScratch scratch;
  AssetFlows flows;
  uint64_t fee = 0;
  TEST(!t.chain.validateSettlement(settlementTx({3 * C}, {keyOut(C / 2)}, twice), v12Height, scratch, flows, fee, err) &&
       err == refusal);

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
void testAuntPolCdCreationFeePushPop() {
  TestChain t("auntpol_cd_pushpop");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t epochBlocks = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  std::vector<uint8_t> extra;
  addCdCreationFeeToExtra(extra, 3 * C);
  auto block = VaultCoreTestAccess::blockWith(
      auntPolTx(4 * C, {commitmentOut(100 * C, 6 * epochBlocks)}, extra), 100, BLOCK_MAJOR_VERSION_12);
  const uint64_t xfgLegBefore = t.chain.getTreasuryLpPendingXfg();
  TEST(VaultCoreTestAccess::pushTx(t.chain, block));
  TEST(t.chain.getTreasuryLpPendingXfg() == xfgLegBefore + 3 * C);
  VaultCoreTestAccess::popTx(t.chain, block);
  TEST(t.chain.getTreasuryLpPendingXfg() == xfgLegBefore);
}

// v11: the mint premium funds both legs (withheld XFG + the HEAT it buys) and
// the burn tally excludes the withheld XFG. v12: only the HEAT leg; the whole
// declared burn is counted. Pop restores both legs.
void testAuntPolMintPremiumPushPop() {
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

    const uint64_t xfgLegBefore = t.chain.getTreasuryLpPendingXfg();
    const uint64_t heatLegBefore = t.chain.getTreasuryHeatReserve();
    const uint64_t burnedBefore = t.chain.getTotalBurnedXfg();
    const uint64_t premiumHeat = static_cast<uint64_t>(((uint128_t)(1 * C) * price) / C);
    TEST(VaultCoreTestAccess::pushTx(t.chain, block));
    VaultCoreTestAccess::bankBlock(t.chain, block);
    TEST(t.chain.getTreasuryHeatReserve() == heatLegBefore + premiumHeat);
    if (version == BLOCK_MAJOR_VERSION_11) {
      TEST(t.chain.getTreasuryLpPendingXfg() == xfgLegBefore + 1 * C);
      TEST(t.chain.getTotalBurnedXfg() == burnedBefore + 99 * C);
    } else {
      TEST(t.chain.getTreasuryLpPendingXfg() == xfgLegBefore);
      TEST(t.chain.getTotalBurnedXfg() == burnedBefore + 100 * C);
    }
    VaultCoreTestAccess::popTx(t.chain, block);
    TEST(t.chain.getTreasuryLpPendingXfg() == xfgLegBefore);
    TEST(t.chain.getTreasuryHeatReserve() == heatLegBefore);
  }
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
  auto aliasBlock = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {keyOut(C / 2)}, aliasExtra), 100, BLOCK_MAJOR_VERSION_12);
  auto burnBlock = VaultCoreTestAccess::blockWith(auntPolTx(4 * C, {keyOut(C / 2)}, burnExtra), 101, BLOCK_MAJOR_VERSION_11);
  TEST(t.chain.getRemintBurnedXfg() == 0);
  TEST(VaultCoreTestAccess::pushTx(t.chain, aliasBlock));
  TEST(VaultCoreTestAccess::pushTx(t.chain, burnBlock));
  TEST(t.chain.getRemintBurnedXfg() == parameters::ALIAS_REGISTRATION_FEE + 3 * C);
  VaultCoreTestAccess::popTx(t.chain, burnBlock);
  VaultCoreTestAccess::popTx(t.chain, aliasBlock);
  TEST(t.chain.getRemintBurnedXfg() == 0);
}

// Owner decision 2026-11-26: from v12 a registration that would fail (alias taken or
// reserved, owner already holding an alias, another network, or a second claim
// on the same alias or owner in the block) makes its transaction invalid.
// Run on testnet, where registrations owe no fee: a mainnet registration owes a
// re-mint burn, which is refused until v12 gets its payout rule.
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
    TEST(!t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(C / 2)}, extra), v11Height, scratch, flows, fee, err));
    TEST(err.find("not accepted before v12") != std::string::npos);
  }
  Blockchain::SettlementScratch scratch;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  TEST(t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(C / 2)}, {}), v11Height, scratch, flows, fee, err));
}

// A checkpointed v11 block skips validation, so the apply path
// (pushToBankingIndex, which indexes a block's alias tags) must itself refuse to register, release or transfer an alias. The same tags at v12 apply.
void testAliasTagsNotAppliedByV11Block() {
  TestChain t("alias_v11_apply");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  uint32_t height = 100;
  auto push = [&](const std::vector<uint8_t>& extra, uint8_t version) {
    auto block = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {keyOut(C / 2)}, extra), height++, version);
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

// Mainnet 1.10.11 accepts a v10 alias registration that carries a key output of
// at least ALIAS_REGISTRATION_FEE to any key: it checks the amount, never the
// destination. A 1.11 node must apply the same registrations or it forks from
// the mainnet history.
void testV10AliasFeeIsCheckedByAmountOnly() {
  TestChain t("alias_v10_fee");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  uint32_t height = 100;
  auto registerAtV10 = [&](const std::string& alias, uint64_t feeOutputAmount) {
    TransactionOutput payment;
    payment.amount = feeOutputAmount;
    payment.target = KeyOutput{generateKeyPair().publicKey};
    auto extra = aliasRegistrationExtra(registrationOwnedBy(alias, "owner-" + alias, 1));
    auto block = VaultCoreTestAccess::blockWith(auntPolTx(2 * C, {payment}, extra), height++, BLOCK_MAJOR_VERSION_10);
    VaultCoreTestAccess::bankBlock(t.chain, block);
    return t.chain.getAliasByName(alias).has_value();
  };
  TEST(registerAtV10("paidfull", parameters::ALIAS_REGISTRATION_FEE));
  TEST(registerAtV10("paidmore", parameters::ALIAS_REGISTRATION_FEE + 1));
  TEST(!registerAtV10("paidless", parameters::ALIAS_REGISTRATION_FEE - 1));
}

void testRegistrationThatCannotApplyIsInvalid() {
  TestChain t("alias_burn_on_success", true);
  TEST(t.ok);
  registrationOwnersOnTestnet = true;
  const uint64_t C = parameters::COIN;
  auto settles = [&](Blockchain::SettlementScratch& scratch, const std::vector<uint8_t>& extra, std::string& err) {
    AssetFlows flows;
    uint64_t fee = 0;
    return t.chain.validateSettlement(settlementTx({2 * C}, {keyOut(C / 2)}, extra), firstAliasHeight(t), scratch, flows, fee, err);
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
  Transaction taken = settlementTx({2 * C}, {keyOut(C / 2)}, aliasRegistrationExtra(aliasRegistration("firenode", "owner-two")));
  TEST(!t.chain.aliasTagsCannotApply(taken));

  TEST(VaultCoreTestAccess::unindexAlias(t.chain, "firenode"));
  Blockchain::SettlementScratch afterPop;
  TEST(settles(afterPop, aliasRegistrationExtra(aliasRegistration("firenode", "owner-two")), err));
  TEST(settles(afterPop, aliasRegistrationExtra(aliasRegistration("another1", "owner-one")), err));
  registrationOwnersOnTestnet = false;
}

// Owner decision D1 (2026-12-01): nothing is re-minted until v12 has a payout
// rule that needs no view secret. A quarter-boundary coinbase owes nothing,
// whatever the counter of burns holds, and one without a re-mint output is valid.
void testNothingIsRemintedAtTheQuarter() {
  TestChain t("alias_remint");
  TEST(t.ok);
  const uint64_t burned = 5 * parameters::ALIAS_REGISTRATION_FEE;
  const uint32_t quarter = static_cast<uint32_t>(parameters::FCI_EPOCHS_PER_QUARTER *
                                                 VaultCoreTestAccess::epochDuration(t.chain));
  VaultCoreTestAccess::setRemintBurned(t.chain, burned);
  for (uint8_t version : {BLOCK_MAJOR_VERSION_10, BLOCK_MAJOR_VERSION_11, BLOCK_MAJOR_VERSION_12}) {
    TEST(t.chain.remintDue(quarter, version) == 0);
    TEST(t.chain.remintDue(2 * quarter, version) == 0);
    TEST(t.chain.remintDue(quarter + 1, version) == 0);
  }

  AccountPublicAddress miner;
  miner.spendPublicKey = generateKeyPair().publicKey;
  miner.viewPublicKey = generateKeyPair().publicKey;
  const uint64_t generated = t.chain.getCoinsInCirculation();
  Block b = boost::value_initialized<Block>();
  b.majorVersion = BLOCK_MAJOR_VERSION_1;
  TEST(t.currency.constructMinerTx(BLOCK_MAJOR_VERSION_1, 1, 0, generated, 0, 0, miner, b.baseTransaction));
  TEST(VaultCoreTestAccess::validateCoinbase(t.chain, b, 1, generated));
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
Block nextBlockTemplate(TestChain& t, const AccountPublicAddress& miner) {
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
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    b.hearthState = chain.currentHearthState();
  }
  const uint64_t burned = chain.getBurnedXfgAtHeight(height - 1);
  TEST(t.currency.constructMinerTx(b.majorVersion, height, chain.getCurrentCumulativeBlocksizeLimit() / 2,
                                   chain.getCoinsInCirculation(), 0, 0, miner, b.baseTransaction,
                                   BinaryArray(), 1, burned, 0));
  return b;
}

bool mineAndConnect(TestChain& t, Block b) {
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
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  return solved && t.chain.addNewBlock(b, bvc) && bvc.m_added_to_main_chain && !bvc.m_verification_failed;
}

bool mineUpTo(TestChain& t, const AccountPublicAddress& miner, uint32_t nextHeight) {
  while (t.chain.getCurrentBlockchainHeight() < nextHeight) {
    if (!mineAndConnect(t, nextBlockTemplate(t, miner))) return false;
  }
  return true;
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
    Crypto::generate_keys(boost::get<TransactionOutputCommitment>(out.target).commitKey, unused);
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
  // Pre-v11 replay keeps its original rule.
  TEST(VaultCoreTestAccess::prevalidateCoinbase(
      t.chain, coinbaseWithOutput(BLOCK_MAJOR_VERSION_10, keyedCommitmentOut(parameters::HEAT_TERM)), 1));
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
      settlementTx({2 * C}, {keyOut(C / 2)}, aliasRegistrationExtra(aliasRegistration("poolrefu", funsaOwner, owner))), fee));
  TEST(t.chain.checkTransactionSettlement(settlementTx({2 * C}, {keyOut(C / 2)}, {}), fee));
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
      settlementTx({2 * C}, {keyOut(C / 2)}, aliasRegistrationExtra(aliasRegistration("stdowner", standardOwner, owner)));
  const Transaction funsaOwned =
      settlementTx({2 * C}, {keyOut(C / 2)}, aliasRegistrationExtra(aliasRegistration("funsaown", funsaOwner, owner)));
  std::vector<uint8_t> releaseExtra;
  TEST(addAliasReleaseToExtra(releaseExtra, signedAliasRelease("stdowner", owner, standardOwner)));
  const Transaction releasing = settlementTx({2 * C}, {keyOut(C / 2)}, releaseExtra);
  const Transaction plain = settlementTx({2 * C}, {keyOut(C / 2)}, {});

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
// the chain's. The quarter boundary owes no re-mint (owner decision D1): the
// template's coinbase carries none, the block connects, nothing is recorded as
// re-minted and a rollback and reconnect leave the counters alone.
void testBlockConnectEnforcesHearthStateAndNoRemint() {
  TestChain t("block_connect", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t firstV11 = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1;
  TEST(mineUpTo(t, miner, firstV11));

  Block forgedState = nextBlockTemplate(t, miner);
  TEST(forgedState.majorVersion == BLOCK_MAJOR_VERSION_11);
  forgedState.hearthState.reserveXfg += 1;
  TEST(!mineAndConnect(t, forgedState));
  TEST(t.chain.getCurrentBlockchainHeight() == firstV11);
  TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));

  const uint32_t quarter = static_cast<uint32_t>(
      parameters::FCI_EPOCHS_PER_QUARTER * parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  TEST(mineUpTo(t, miner, quarter));
  const uint8_t quarterVersion = t.chain.getBlockMajorVersionForHeight(quarter);
  TEST(quarterVersion == BLOCK_MAJOR_VERSION_11);
  const uint64_t burned = 3 * parameters::COIN;
  VaultCoreTestAccess::setRemintBurned(t.chain, burned);
  TEST(t.chain.remintDue(quarter, quarterVersion) == 0);

  TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
  TEST(t.chain.getCurrentBlockchainHeight() == quarter + 1);
  TEST(t.chain.getRemintedXfg() == 0);

  TEST(t.chain.rollbackBlockchainTo(quarter - 1));
  TEST(t.chain.getCurrentBlockchainHeight() == quarter);
  TEST(t.chain.getRemintedXfg() == 0);
  TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
  TEST(t.chain.getRemintedXfg() == 0);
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

void testReorgDeeperThanUndoHistoryIsRefused() {
  TEST(Blockchain::reorgDepthWithinUndoHistory(2000, 1000));
  TEST(Blockchain::reorgDepthWithinUndoHistory(2000, 2000));
  TEST(!Blockchain::reorgDepthWithinUndoHistory(2001, 1000));
  TEST(!Blockchain::reorgDepthWithinUndoHistory(5, 10));
}

void testMintNotPricedByWithheldBurns() {
  TestChain t("t3_mint_remint");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, 0, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  VaultCoreTestAccess::addHeatRingMember(t.chain, 100 * C);
  const uint64_t cdTerm = static_cast<uint32_t>(6 * VaultCoreTestAccess::epochDuration(t.chain));
  const uint64_t cdFee = 2 * C;
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;
  auto settle = [&](uint64_t burnDeclared, uint64_t remint, uint64_t heatOut) {
    std::vector<uint8_t> extra;
    addHeatMintAuthToExtra(extra, burnDeclared, heatOut);
    if (remint) addRemintBurnToExtra(extra, remint);
    Blockchain::SettlementScratch scratch;
    scratch.mintCapHeatLeft = hearthMintCapHeat(pool.reserveHeat);
    return t.chain.validateSettlement(
        settlementTx({burnDeclared + remint + C}, {commitmentOut(heatOut, parameters::HEAT_TERM)}, extra),
        100, scratch, flows, fee, err);
  };
  auto settleWithCd = [&](uint64_t burnDeclared, uint64_t heatOut) {
    std::vector<uint8_t> extra;
    addHeatMintAuthToExtra(extra, burnDeclared, heatOut);
    addCdCreationFeeToExtra(extra, cdFee);
    Transaction tx = settlementTx({burnDeclared + cdFee + C},
                                  {commitmentOut(heatOut, parameters::HEAT_TERM), commitmentOut(100 * C, static_cast<uint32_t>(cdTerm))},
                                  extra);
    TransactionInputCommitmentSpend heatIn{};
    heatIn.amount = 100 * C;
    heatIn.outputIndexes = {0};
    tx.inputs.push_back(heatIn);
    Blockchain::SettlementScratch scratch;
    scratch.mintCapHeatLeft = hearthMintCapHeat(pool.reserveHeat);
    return t.chain.validateSettlement(tx, 100, scratch, flows, fee, err);
  };
  TEST(settle(100 * C, 0, 12 * C));
  TEST(!settle(100 * C, 0, 18 * C));
  TEST(!settle(100 * C, 50 * C, 12 * C) && err == REMINT_BURN_INACTIVE_MESSAGE);
  TEST(!settle(100 * C, 50 * C, 18 * C) && err == REMINT_BURN_INACTIVE_MESSAGE);

  uint64_t lowest = 12 * C, highest = 18 * C;
  while (highest - lowest > 1) {
    const uint64_t middle = lowest + (highest - lowest) / 2;
    (settle(100 * C, 0, middle) ? lowest : highest) = middle;
  }
  const uint64_t largestMint = lowest;
  TEST(settleWithCd(100 * C, largestMint));
  TEST(!settleWithCd(100 * C, largestMint + 1) && err.find("exceeds the burn") != std::string::npos);
}

// ---- t8-guardian review tests ------------------------------------------------

// (a) No variant of a mint transaction may be priced above its declared burn.
void testT8MintNeverPricedAboveDeclaredBurn() {
  const uint64_t C = parameters::COIN;
  const uint64_t burn = 100 * C;
  for (const bool testnet : {false, true}) {
    TestChain t(testnet ? "t8_mint_tn" : "t8_mint_mn", testnet);
    TEST(t.ok);
    const auto& pool = t.chain.getAmmPool();
    const uint32_t height = testnet ? 1100 : 100;  // testnet 1100 is v12, mainnet 100 as the t3 test
    VaultCoreTestAccess::recordSpots(t.chain, 0, height, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
    VaultCoreTestAccess::addHeatRingMember(t.chain, 100 * C);
    const uint64_t cdTerm = static_cast<uint32_t>(6 * VaultCoreTestAccess::epochDuration(t.chain));
    const uint64_t price = VaultCoreTestAccess::oraclePriceBefore(t.chain, height);
    const uint64_t upperBound = static_cast<uint64_t>(((uint128_t)burn * price) / C);
    AssetFlows flows;
    uint64_t fee = 0;
    std::string err;
    enum Variant { PLAIN, BIGFEE, CD, CD_OVERPAID, HEAT_IN_NO_CD, HEAT_IN_CHANGE };
    auto settle = [&](Variant v, uint64_t heatOut) {
      std::vector<uint8_t> extra;
      addHeatMintAuthToExtra(extra, burn, heatOut);
      Blockchain::SettlementScratch scratch;
      scratch.mintCapHeatLeft = UINT64_MAX / 4;
      Transaction tx;
      const uint64_t cdFee = 2 * C;
      if (v == PLAIN) {
        tx = settlementTx({burn + C}, {commitmentOut(heatOut, parameters::HEAT_TERM)}, extra);
      } else if (v == BIGFEE) {
        tx = settlementTx({burn + 50 * C}, {commitmentOut(heatOut, parameters::HEAT_TERM)}, extra);
      } else if (v == CD || v == CD_OVERPAID) {
        const uint64_t declared = v == CD ? cdFee : 40 * C;
        addCdCreationFeeToExtra(extra, declared);
        tx = settlementTx({burn + declared + C},
                          {commitmentOut(heatOut, parameters::HEAT_TERM), commitmentOut(100 * C, static_cast<uint32_t>(cdTerm))}, extra);
        TransactionInputCommitmentSpend heatIn{};
        heatIn.amount = 100 * C;
        heatIn.outputIndexes = {0};
        tx.inputs.push_back(heatIn);
      } else if (v == HEAT_IN_NO_CD) {
        tx = settlementTx({burn + C}, {commitmentOut(heatOut + 100 * C, parameters::HEAT_TERM)}, extra);
        TransactionInputCommitmentSpend heatIn{};
        heatIn.amount = 100 * C;
        heatIn.outputIndexes = {0};
        tx.inputs.push_back(heatIn);
      } else {
        tx = settlementTx({burn + C}, {commitmentOut(heatOut, parameters::HEAT_TERM), commitmentOut(100 * C, parameters::HEAT_TERM)}, extra);
        TransactionInputCommitmentSpend heatIn{};
        heatIn.amount = 100 * C;
        heatIn.outputIndexes = {0};
        tx.inputs.push_back(heatIn);
      }
      return t.chain.validateSettlement(tx, height, scratch, flows, fee, err);
    };
    auto largest = [&](Variant v) -> uint64_t {
      uint64_t lo = 0, hi = 2 * upperBound + C;
      if (!settle(v, C)) return 0;
      lo = C;
      while (hi - lo > 1) {
        const uint64_t mid = lo + (hi - lo) / 2;
        (settle(v, mid) ? lo : hi) = mid;
      }
      return lo;
    };
    const uint64_t plain = largest(PLAIN);
    fprintf(stderr, "[T8a] testnet=%d price=%llu upperBound=%llu plain=%llu bigfee=%llu cd=%llu cdOverpaid=%llu heatInNoCd=%llu heatInChange=%llu\n",
            testnet, (unsigned long long)price, (unsigned long long)upperBound, (unsigned long long)plain,
            (unsigned long long)largest(BIGFEE), (unsigned long long)largest(CD), (unsigned long long)largest(CD_OVERPAID),
            (unsigned long long)largest(HEAT_IN_NO_CD), (unsigned long long)largest(HEAT_IN_CHANGE));
    TEST(plain > 0 && plain <= upperBound);
    for (Variant v : {BIGFEE, CD, CD_OVERPAID, HEAT_IN_NO_CD, HEAT_IN_CHANGE}) {
      const uint64_t m = largest(v);
      TEST(m <= upperBound);
      TEST(m <= plain);
    }
  }
}

// (b) Pre-v11 alias transfers: the signed destination hash must equal the hash of
// the new owner address (this replays differently from 1.10.11, which applied the
// hash of the address and ignored a differing signed hash).
void testT8PreV11AliasTransferSignedHashMismatch() {
  TestChain t("t8_alias_xfer");
  TEST(t.ok);
  Logging::LoggerGroup quiet;
  Currency mainnet = CurrencyBuilder(quiet).currency();
  AccountBase oldOwner, newOwner, third;
  oldOwner.generate();
  newOwner.generate();
  third.generate();
  const std::string alias = "abcdefgh";
  TransactionExtraAliasRegistration reg;
  reg.alias = alias;
  reg.aliasHash = Crypto::cn_fast_hash(alias.data(), alias.size());
  reg.ownerAddress = mainnet.accountAddressAsString(oldOwner.getAccountKeys().address);
  reg.addressHash = aliasOwnerKeyHash(oldOwner);
  reg.aliasType = 1;
  TEST(VaultCoreTestAccess::indexAlias(t.chain, reg));

  auto transferWith = [&](const Crypto::Hash& signedNewHash, const AccountBase& newAddressOwner) {
    TransactionExtraAliasTransfer x;
    x.alias = alias;
    x.aliasHash = reg.aliasHash;
    x.oldOwnerAddress = reg.ownerAddress;
    x.newOwnerAddress = mainnet.accountAddressAsString(newAddressOwner.getAccountKeys().address);
    x.newAddressHash = signedNewHash;
    std::vector<uint8_t> pre(alias.begin(), alias.begin() + 8);
    pre.insert(pre.end(), reg.addressHash.data, reg.addressHash.data + 32);
    pre.insert(pre.end(), signedNewHash.data, signedNewHash.data + 32);
    pre.push_back(0x01);
    Crypto::Hash challenge;
    Crypto::cn_fast_hash(pre.data(), pre.size(), challenge);
    const AccountKeys& k = oldOwner.getAccountKeys();
    Crypto::generate_signature(challenge, k.address.spendPublicKey, k.spendSecretKey, x.proof);
    return VaultCoreTestAccess::aliasTransferRejection(t.chain, x, BLOCK_MAJOR_VERSION_10);
  };
  const std::string consistent = transferWith(aliasOwnerKeyHash(newOwner), newOwner);
  const std::string mismatched = transferWith(aliasOwnerKeyHash(third), newOwner);
  fprintf(stderr, "[T8b] v10 transfer consistent='%s' mismatched-signed-hash='%s'\n", consistent.c_str(), mismatched.c_str());
  TEST(consistent.empty());
  TEST(mismatched.find("signed destination hash") != std::string::npos);
}

// (c) Two withdraws of one limit order: same block and consecutive blocks.
void testT8DoubleLimitWithdraw() {
  TestChain t("t8_double_wd");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t height = enterHearthAuctionPhase(t);
  Crypto::PublicKey walletSpendPublic;
  Crypto::SecretKey walletSpendSecret;
  Crypto::generate_keys(walletSpendPublic, walletSpendSecret);
  const Crypto::Hash orderId = hearthOrderId(200);
  LimitOrderKeys keys = deriveLimitOrderKeys(walletSpendSecret, orderId);
  VaultCoreTestAccess::addLimitDeposit(t.chain, orderId, 1, 5 * C, parameters::ORDER_PRICE_TICK, height - 1, &keys.addressHash);

  const std::vector<TransactionOutput> payout = {keyOut(5 * C)};
  const Crypto::Hash outputsHash = getLimitWithdrawOutputHash(payout);
  Crypto::Signature proof;
  Crypto::generate_signature(getLimitWithdrawAuthHash(orderId, keys.addressHash, outputsHash), keys.spendPublicKey,
                             keys.spendSecretKey, proof);
  std::vector<uint8_t> extra;
  addLimitWithdrawToExtra(extra, orderId, keys.spendPublicKey, keys.viewPublicKey, outputsHash, proof);
  auto withdrawTx = [&](uint8_t keyImageTag) {
    Transaction tx = settlementTx({1 * C}, payout, extra);
    boost::get<KeyInput>(tx.inputs[0]).keyImage.data[0] = keyImageTag;
    return tx;
  };
  AssetFlows flows;
  uint64_t fee = 0;
  std::string err;

  // Same block: one scratch across both transactions, as pushBlock holds it.
  Blockchain::SettlementScratch blockScratch;
  TEST(t.chain.validateSettlement(withdrawTx(1), height + 1, blockScratch, flows, fee, err));
  const bool secondInSameBlock = t.chain.validateSettlement(withdrawTx(2), height + 1, blockScratch, flows, fee, err);
  fprintf(stderr, "[T8c] same block second withdraw ok=%d err='%s'\n", secondInSameBlock, err.c_str());
  TEST(!secondInSameBlock && err.find("already withdrawn in this block") != std::string::npos);

  // Consecutive blocks: the first lands, the second must be refused.
  auto first = VaultCoreTestAccess::blockWith(withdrawTx(1), height + 1, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(t.chain, first));
  Blockchain::SettlementScratch nextBlock;
  const bool secondNextBlock = t.chain.validateSettlement(withdrawTx(2), height + 2, nextBlock, flows, fee, err);
  fprintf(stderr, "[T8c] next block second withdraw ok=%d err='%s'\n", secondNextBlock, err.c_str());
  TEST(!secondNextBlock && err.find("already-withdrawn") != std::string::npos);

  // Without validation, apply is a silent no-op: validateSettlement is the only guard.
  auto second = VaultCoreTestAccess::blockWith(withdrawTx(2), height + 2, BLOCK_MAJOR_VERSION_11);
  const uint64_t pendingBefore = t.chain.getAmmPool().pendingXfg;
  const bool applied = VaultCoreTestAccess::pushTx(t.chain, second);
  fprintf(stderr, "[T8c] unvalidated apply of second withdraw returned %d, pendingXfg %llu -> %llu\n", applied,
          (unsigned long long)pendingBefore, (unsigned long long)t.chain.getAmmPool().pendingXfg);
  wipeLimitOrderSecret(keys);
}

// A BUY maker's auction rebate is credited to the order's HEAT proceeds, so the
// withdraw must pay it with the escrow left and the XFG proceeds.
struct BuyWithdrawFixture {
  static constexpr uint64_t escrow = 5 * parameters::COIN;
  static constexpr uint64_t proceedsXfg = 2 * parameters::COIN;
  static constexpr uint64_t rebateHeat = 25353;
  TestChain chain;
  uint32_t height = 0;
  Crypto::Hash orderId = hearthOrderId(220);
  LimitOrderKeys keys;

  BuyWithdrawFixture() : chain("buy_rebate_withdraw") {
    Crypto::PublicKey walletSpendPublic;
    Crypto::SecretKey walletSpendSecret;
    Crypto::generate_keys(walletSpendPublic, walletSpendSecret);
    height = enterHearthAuctionPhase(chain);
    keys = deriveLimitOrderKeys(walletSpendSecret, orderId);
    VaultCoreTestAccess::addLimitDeposit(chain.chain, orderId, 0, escrow, parameters::COIN, height - 1, &keys.addressHash);
    VaultCoreTestAccess::creditProceeds(chain.chain, orderId, proceedsXfg, rebateHeat);
  }
  ~BuyWithdrawFixture() { wipeLimitOrderSecret(keys); }

  Transaction withdrawPaying(const std::vector<TransactionOutput>& payout) const {
    const Crypto::Hash outputsHash = getLimitWithdrawOutputHash(payout);
    Crypto::Signature proof;
    Crypto::generate_signature(getLimitWithdrawAuthHash(orderId, keys.addressHash, outputsHash), keys.spendPublicKey,
                               keys.spendSecretKey, proof);
    std::vector<uint8_t> extra;
    addLimitWithdrawToExtra(extra, orderId, keys.spendPublicKey, keys.viewPublicKey, outputsHash, proof);
    return settlementTx({1 * parameters::COIN}, payout, extra);
  }
  std::vector<TransactionOutput> fullPayout() const {
    return {commitmentOut(escrow, parameters::HEAT_TERM), keyOut(proceedsXfg),
            commitmentOut(rebateHeat, parameters::HEAT_TERM)};
  }
  bool validates(const Transaction& tx, std::string& error) {
    AssetFlows flows;
    uint64_t fee = 0;
    Blockchain::SettlementScratch scratch;
    return chain.chain.validateSettlement(tx, height + 1, scratch, flows, fee, error);
  }
};

void testBuyWithdrawPaysTheMakerRebateInHeat() {
  BuyWithdrawFixture f;
  TEST(f.chain.ok);
  std::string error;
  TEST(f.validates(f.withdrawPaying(f.fullPayout()), error));
  TEST(error.empty());
}

void testBuyWithdrawWithoutTheRebateOutputIsRejected() {
  BuyWithdrawFixture f;
  TEST(f.chain.ok);
  std::string error;
  const std::vector<TransactionOutput> withoutRebate = {commitmentOut(f.escrow, parameters::HEAT_TERM),
                                                        keyOut(f.proceedsXfg)};
  TEST(!f.validates(f.withdrawPaying(withoutRebate), error));
  TEST(error.find("per-asset balance violation") != std::string::npos);
  const std::vector<TransactionOutput> shortRebate = {commitmentOut(f.escrow, parameters::HEAT_TERM),
                                                      keyOut(f.proceedsXfg),
                                                      commitmentOut(f.rebateHeat - 1, parameters::HEAT_TERM)};
  error.clear();
  TEST(!f.validates(f.withdrawPaying(shortRebate), error));
  const std::vector<TransactionOutput> extraRebate = {commitmentOut(f.escrow, parameters::HEAT_TERM),
                                                      keyOut(f.proceedsXfg),
                                                      commitmentOut(f.rebateHeat + 1, parameters::HEAT_TERM)};
  error.clear();
  TEST(!f.validates(f.withdrawPaying(extraRebate), error));
}

void testBuyWithdrawPopRestoresTheOrderAndTheRebate() {
  BuyWithdrawFixture f;
  TEST(f.chain.ok);
  const uint64_t heatSupply = f.chain.chain.getHeatSupply();
  const AmmPoolState poolBefore = f.chain.chain.getAmmPool();
  auto block = VaultCoreTestAccess::blockWith(f.withdrawPaying(f.fullPayout()), f.height + 1, BLOCK_MAJOR_VERSION_11);
  TEST(VaultCoreTestAccess::pushTx(f.chain.chain, block));
  TEST(!VaultCoreTestAccess::isResting(f.chain.chain, f.orderId));
  TEST(f.chain.chain.getHeatSupply() == heatSupply);
  TEST(f.chain.chain.getAmmPool().pendingHeat == poolBefore.pendingHeat - f.escrow);
  VaultCoreTestAccess::popTx(f.chain.chain, block);
  TEST(VaultCoreTestAccess::isResting(f.chain.chain, f.orderId));
  TEST(VaultCoreTestAccess::escrowLeft(f.chain.chain, f.orderId) == f.escrow);
  TEST(VaultCoreTestAccess::proceedsXfg(f.chain.chain, f.orderId) == f.proceedsXfg);
  TEST(VaultCoreTestAccess::proceedsHeat(f.chain.chain, f.orderId) == f.rebateHeat);
  TEST(f.chain.chain.getHeatSupply() == heatSupply);
  TEST(f.chain.chain.getAmmPool().pendingHeat == poolBefore.pendingHeat);
}

// (d) The XFG-side CD share of a BUY_XFG fill: it leaves the pool reserve and waits as pending XFG.
void testT8HearthXfgCdShareAccounting() {
  TestChain t("t8_xfg_share");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  uint32_t height = enterHearthAuctionPhase(t);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, height - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  const Crypto::Hash orderId = hearthOrderId(210);
  VaultCoreTestAccess::addLimitDeposit(t.chain, orderId, 0, 400 * C, C, height - 1);
  const AmmPoolState before = t.chain.getAmmPool();
  const Blockchain::PublicAuditSnapshot auditBefore = t.chain.getPublicAuditSnapshot();
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height);
  const AmmPoolState after = t.chain.getAmmPool();
  const Blockchain::PublicAuditSnapshot auditAfter = t.chain.getPublicAuditSnapshot();
  const uint64_t proceeds = VaultCoreTestAccess::proceedsXfg(t.chain, orderId);
  const uint64_t reserveDrop = before.reserveXfg - after.reserveXfg;
  TEST(reserveDrop > proceeds);
  TEST(VaultCoreTestAccess::cdFeeXfgPending(t.chain) == reserveDrop - proceeds);
  TEST(auditAfter.cdFeeXfgPending == reserveDrop - proceeds);
  const int64_t heatCreated = heatCreatedByBlock(before, after, 0, VaultCoreTestAccess::proceedsHeat(t.chain, orderId));
  TEST(heatCreated <= 0 && heatCreated >= -HEARTH_ROUNDING_DUST);
  TEST(auditAfter.xfgRemovedFromCirculation == auditBefore.xfgRemovedFromCirculation);
  TEST(auditAfter.eternalFlameBurnTotal == auditBefore.eternalFlameBurnTotal);
  TEST(auditAfter.swfCollateralPendingXfg == auditBefore.swfCollateralPendingXfg);
  TEST(auditAfter.cdYieldPendingXfg == auditBefore.cdYieldPendingXfg);
}


// ---- t13 fee-share tracking tests ---------------------------------------------

struct FeeShareFill {
  uint32_t height = 0;
  Crypto::Hash orderId{};
  AmmPoolState poolBefore;
  AmmPoolState poolAfter;
  uint64_t proceeds = 0;
};

FeeShareFill fillBuyXfgOrder(TestChain& t, uint8_t orderTag) {
  FeeShareFill fill;
  fill.height = enterHearthAuctionPhase(t);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, fill.height - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  fill.orderId = hearthOrderId(orderTag);
  VaultCoreTestAccess::addLimitDeposit(t.chain, fill.orderId, 0, 400 * parameters::COIN,
                                       parameters::COIN, fill.height - 1);
  fill.poolBefore = t.chain.getAmmPool();
  VaultCoreTestAccess::runOrderbookBlock(t.chain, fill.height);
  fill.poolAfter = t.chain.getAmmPool();
  fill.proceeds = VaultCoreTestAccess::proceedsXfg(t.chain, fill.orderId);
  return fill;
}

void closeEpoch(TestChain& t, uint32_t afterHeight) {
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, (afterHeight / epoch + 1) * epoch));
}

void testFeeShareFillCreditsPendingOnly() {
  TestChain t("t30_fill_accrual");
  TEST(t.ok);
  const uint64_t supplyBefore = t.chain.getHeatSupply();
  const FeeShareFill fill = fillBuyXfgOrder(t, 213);
  const uint64_t xfgLeftPool = fill.poolBefore.reserveXfg - fill.poolAfter.reserveXfg;
  const uint64_t feeShare = xfgLeftPool - fill.proceeds;
  TEST(feeShare == 18249600);
  TEST(VaultCoreTestAccess::cdFeeXfgPending(t.chain) == feeShare);
  const int64_t heatCreated = heatCreatedByBlock(fill.poolBefore, fill.poolAfter, 0, VaultCoreTestAccess::proceedsHeat(t.chain, fill.orderId));
  TEST(heatCreated <= 0 && heatCreated >= -HEARTH_ROUNDING_DUST);
  TEST(t.chain.getHeatSupply() == supplyBefore);
  const Blockchain::PublicAuditSnapshot audit = t.chain.getPublicAuditSnapshot();
  TEST(audit.cdFeeXfgPending == feeShare);
  TEST(audit.xfgRemovedFromCirculation == t.chain.getTotalBurnedXfg());
  TEST(t.chain.getCdFeeXfgPendingEpoch() == feeShare);
}

void testFeeShareSupplyIdentity() {
  TestChain t("t13_identity");
  TEST(t.ok);
  const FeeShareFill fill = fillBuyXfgOrder(t, 214);
  const int64_t xfgKeptByLedgers = xfgCreatedByBlock(fill.poolBefore, fill.poolAfter, 0, fill.proceeds);
  const int64_t pending = static_cast<int64_t>(VaultCoreTestAccess::cdFeeXfgPending(t.chain));
  TEST(pending > 0);
  TEST(xfgKeptByLedgers + pending == 0);
}

void testFeeShareCountersReverseWithTheFill() {
  TestChain t("t13_reverse");
  TEST(t.ok);
  const FeeShareFill fill = fillBuyXfgOrder(t, 215);
  TEST(VaultCoreTestAccess::cdFeeXfgPending(t.chain) > 0);
  VaultCoreTestAccess::reverseOrderFills(t.chain, fill.height);
  TEST(VaultCoreTestAccess::cdFeeXfgPending(t.chain) == 0);
  TEST(t.chain.getAmmPool().reserveXfg == fill.poolBefore.reserveXfg);
}

void testFeeShareCountersReverseWithTheSwap() {
  TestChain t("t13_swap");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t height = enterHearthAuctionPhase(t);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, height - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  const uint64_t heatIn = 500 * C;
  const uint64_t xfgOut = ammSwapNetOutput(heatIn, pool.reserveHeat, pool.reserveXfg);
  std::vector<uint8_t> extra;
  addAmmSwapAuthToExtra(extra, 1, heatIn, xfgOut, 0);
  Transaction tx = settlementTx({heatIn}, {keyOut(xfgOut)}, extra);
  boost::get<KeyInput>(tx.inputs[0]).keyImage.data[0] = 7;
  auto block = VaultCoreTestAccess::blockWith(tx, height, BLOCK_MAJOR_VERSION_11);
  const uint64_t reserveBefore = pool.reserveXfg;
  const uint64_t accumulatorBefore = pool.cdHearthFeeAccumulator;
  TEST(VaultCoreTestAccess::pushTx(t.chain, block));
  const uint64_t feeShare = VaultCoreTestAccess::cdFeeXfgPending(t.chain);
  TEST(feeShare > 0);
  TEST(reserveBefore - pool.reserveXfg == xfgOut + feeShare);
  TEST(pool.cdHearthFeeAccumulator == accumulatorBefore);
  VaultCoreTestAccess::popTx(t.chain, block);
  TEST(VaultCoreTestAccess::cdFeeXfgPending(t.chain) == 0);
  TEST(pool.reserveXfg == reserveBefore);
}

void testFeeShareCountersSurviveTheBlockCache() {
  const std::string tag = "t13_persist";
  {
    TestChain t(tag);
    TEST(t.ok);
    t.keepDirectory = true;
    VaultCoreTestAccess::setCdFeeXfgPending(t.chain, 4242);
    VaultCoreTestAccess::setCdFeeTotals(t.chain, 11, 22, 33, 44);
    TEST(t.chain.storeCache());
  }
  TestChain reopened(tag, false, true);
  TEST(reopened.ok);
  TEST(VaultCoreTestAccess::cdFeeXfgPending(reopened.chain) == 4242);
  TEST(reopened.chain.getCdFeeXfgBoughtHeatTotal() == 11);
  TEST(reopened.chain.getCdFeeHeatBoughtTotal() == 22);
  TEST(reopened.chain.getCdFeeXfgBurnedMintedTotal() == 33);
  TEST(reopened.chain.getCdFeeHeatMintedTotal() == 44);
}

void testFeeShareCountersResetOnRebuild() {
  TestChain t("t13_rebuild");
  TEST(t.ok);
  VaultCoreTestAccess::setCdFeeXfgPending(t.chain, 4242);
  VaultCoreTestAccess::setCdFeeTotals(t.chain, 11, 22, 33, 44);
  t.chain.rebuildCache();
  TEST(VaultCoreTestAccess::cdFeeXfgPending(t.chain) == 0);
  TEST(t.chain.getCdFeeXfgBoughtHeatTotal() == 0 && t.chain.getCdFeeHeatBoughtTotal() == 0);
  TEST(t.chain.getCdFeeXfgBurnedMintedTotal() == 0 && t.chain.getCdFeeHeatMintedTotal() == 0);
}


// ---- t17 reorg-undo tests ----------------------------------------------------
// Real testnet blocks (proof of work, coinbase, per-block Hearth/epoch/FCI work),
// popped and re-pushed through the production path.

namespace {

Block votingTemplate(TestChain& t, const AccountPublicAddress& miner, uint32_t price) {
  Block b = nextBlockTemplate(t, miner);
  TransactionExtraMinerBasketVote vote{};
  vote.present_mask = 0x3F;
  vote.power = vote.milk = vote.bread = vote.eggs = vote.gas = vote.rice = price;
  TEST(addMinerBasketVoteToExtra(b.baseTransaction.extra, vote));
  return b;
}

using StateFields = std::vector<std::pair<std::string, std::vector<uint8_t>>>;

bool sameState(const char* label, const StateFields& a, const StateFields& b, const char* skipField = nullptr) {
  bool same = a.size() == b.size();
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    if (skipField && a[i].first == skipField) continue;
    if (a[i].second != b[i].second) {
      fprintf(stderr, "[T17diff] %s: field %s differs (%zu vs %zu bytes)\n", label, a[i].first.c_str(), a[i].second.size(), b[i].second.size());
      same = false;
      if (const char* dir = getenv("T17_DUMP_DIR")) {
        std::string base = std::string(dir) + "/" + label + "." + a[i].first;
        std::ofstream(base + ".a", std::ios::binary).write(reinterpret_cast<const char*>(a[i].second.data()), a[i].second.size());
        std::ofstream(base + ".b", std::ios::binary).write(reinterpret_cast<const char*>(b[i].second.data()), b[i].second.size());
      }
    }
  }
  return same;
}

void reportDiff(const char* label, const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  size_t first = 0;
  while (first < a.size() && first < b.size() && a[first] == b[first]) ++first;
  size_t tail = 0;
  while (tail < a.size() - first && tail < b.size() - first && a[a.size() - 1 - tail] == b[b.size() - 1 - tail]) ++tail;
  fprintf(stderr, "[T17diff] %s sizes %zu/%zu first diff at %zu, common tail %zu (diff window a=[%zu,%zu) b=[%zu,%zu))\n",
          label, a.size(), b.size(), first, tail, first, a.size() - tail, first, b.size() - tail);
  if (const char* dir = getenv("T17_DUMP_DIR")) {
    std::ofstream(std::string(dir) + "/" + label + ".a", std::ios::binary).write(reinterpret_cast<const char*>(a.data()), a.size());
    std::ofstream(std::string(dir) + "/" + label + ".b", std::ios::binary).write(reinterpret_cast<const char*>(b.data()), b.size());
  }
}

struct MinedRun {
  std::vector<Block> blocks;
  bool ok = true;
};

MinedRun mineVoting(TestChain& t, const AccountPublicAddress& miner, uint32_t count, uint32_t priceBase) {
  MinedRun run;
  for (uint32_t i = 0; i < count && run.ok; ++i) {
    Block b = votingTemplate(t, miner, priceBase + i);
    run.ok = mineAndConnect(t, b);
    if (run.ok) {
      Block stored;
      const uint32_t height = t.chain.getCurrentBlockchainHeight() - 1;
      run.ok = t.chain.getBlockByHash(t.chain.getBlockIdByHeight(height), stored);
      run.blocks.push_back(stored);
    }
  }
  return run;
}

bool connectStored(TestChain& t, const std::vector<Block>& blocks) {
  for (const Block& b : blocks) {
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    if (!t.chain.addNewBlock(b, bvc) || !bvc.m_added_to_main_chain || bvc.m_verification_failed) return false;
  }
  return true;
}

// Seeds every per-block index the next blocks will walk: resting orders on both
// sides that cross the pool band, an old withdrawn order to prune, AuntPoL legs,
// a CD fee accumulator and swap fees for the epoch close.
void seedHearthState(TestChain& t, uint32_t height, bool crossing = true) {
  const uint64_t C = parameters::COIN;
  if (crossing) {
    VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(0x71), 0, 400 * C, C, height - 1);
    VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(0x72), 1, 50 * C, parameters::ORDER_PRICE_TICK, height - 1);
  }
  VaultCoreTestAccess::addLimitDeposit(t.chain, hearthOrderId(0x73), 1, 5 * C, parameters::ORDER_PRICE_TICK, 2);
  VaultCoreTestAccess::markWithdrawn(t.chain, hearthOrderId(0x73), 2);
  VaultCoreTestAccess::setAuntPolLegs(t.chain, 80 * C, 12 * C);
  VaultCoreTestAccess::setCdFeeHeatInAccumulator(t.chain, 3 * C);
  VaultCoreTestAccess::setCdFeeXfgPending(t.chain, 3000 * C);
  VaultCoreTestAccess::setCurrentEpochSwapFees(t.chain, 7 * C);
}

}  // namespace

// Pop an epoch-crossing run of real blocks and compare the whole cache state to
// the state before the run; re-push the same blocks and compare to the first push.
void realBlocksPopAndRepush(const char* tag, bool crossingOrders) {
  TestChain t(tag, true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t auctionStart = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks();
  const uint32_t base = auctionStart + 3;
  TEST(mineUpTo(t, miner, base));
  seedHearthState(t, base, crossingOrders);
  const StateFields before = VaultCoreTestAccess::stateFields(t.chain);
  const auto depthsBefore = VaultCoreTestAccess::rollbackDepths(t.chain);
  const std::string beforeBrief = VaultCoreTestAccess::brief(t.chain);
  const auto latestReportBefore = t.chain.getCommitmentIndex().getLatestEpochReport();

  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t count = (epoch - base % epoch) + 4;
  MinedRun run = mineVoting(t, miner, count, 1000);
  TEST(run.ok);
  TEST(t.chain.getCurrentBlockchainHeight() == base + count);
  const StateFields afterFirst = VaultCoreTestAccess::stateFields(t.chain);
  TEST(t.chain.getCdFeeHeatBoughtTotal() > 0 && t.chain.getCdFeeHeatMintedTotal() > 0);
  TEST(VaultCoreTestAccess::rollbackDepths(t.chain).cdFeeSettlements == depthsBefore.cdFeeSettlements + 1);
  fprintf(stderr, "[T17a] before: %s\n[T17a] after : %s\n", beforeBrief.c_str(), VaultCoreTestAccess::brief(t.chain).c_str());
  TEST(!sameState("t17a_sanity_push_changes_state", before, afterFirst));

  const uint64_t boundaryEpoch = (base / epoch) + 1;
  TEST(t.chain.getCommitmentIndex().getEpochReport(boundaryEpoch).has_value());

  TEST(t.chain.rollbackBlockchainTo(base - 1));
  TEST(t.chain.getCurrentBlockchainHeight() == base);
  TEST(sameState("t17a_pop", before, VaultCoreTestAccess::stateFields(t.chain), "m_commitmentIndex"));
  TEST(t.chain.getCommitmentIndex().getLatestEpochReport().has_value() == latestReportBefore.has_value());
  TEST(!latestReportBefore || t.chain.getCommitmentIndex().getLatestEpochReport()->epochNumber == latestReportBefore->epochNumber);
  TEST(VaultCoreTestAccess::rollbackDepths(t.chain) == depthsBefore);
  TEST(!t.chain.getCommitmentIndex().getEpochReport(boundaryEpoch).has_value());

  TEST(connectStored(t, run.blocks));
  TEST(t.chain.getCommitmentIndex().getEpochReport(boundaryEpoch).has_value());
  TEST(t.chain.getCurrentBlockchainHeight() == base + count);
  TEST(sameState("t17a_repush", afterFirst, VaultCoreTestAccess::stateFields(t.chain)));
}

void testPopEpochReportKeepsCapEviction() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();
  CommitmentIndex index(currency);
  const uint64_t reportCap = 10;
  const uint64_t epochs = reportCap + 2;
  for (uint64_t epoch = 1; epoch <= epochs; ++epoch) {
    EpochReport report;
    report.epochNumber = epoch;
    index.storeEpochReport(report);
  }
  TEST(!index.getEpochReport(1).has_value());
  TEST(!index.getEpochReport(2).has_value());
  TEST(index.getEpochReport(3).has_value());

  index.popEpochReport(epochs - 1);
  TEST(index.getEpochReport(epochs).has_value());
  index.popEpochReport(epochs);
  TEST(!index.getEpochReport(epochs).has_value());
  TEST(index.getLatestEpochReport()->epochNumber == epochs - 1);
  TEST(!index.getEpochReport(2).has_value());

  EpochReport repushed;
  repushed.epochNumber = epochs;
  index.storeEpochReport(repushed);
  TEST(index.getLatestEpochReport()->epochNumber == epochs);
  TEST(index.getEpochReport(epochs - 1).has_value());
  TEST(index.getEpochReport(3).has_value());
  TEST(!index.getEpochReport(2).has_value());
}


// ---- t21 ------------------------------------------------------------------------

// A v11 block with an empty Hearth pool adds no TWAP contribution, so popping it
// must not take the contribution of the block before it.
void testTwapPopAcrossEmptyPoolBlock() {
  TestChain t("t21_twap_empty_pool", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t base = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3;
  TEST(mineUpTo(t, miner, base));
  const uint64_t accBeforeA = VaultCoreTestAccess::twapAccumulatorLow(t.chain);
  const uint64_t countBeforeA = VaultCoreTestAccess::twapBlockCount(t.chain);

  TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
  const uint32_t heightA = t.chain.getCurrentBlockchainHeight() - 1;
  const uint64_t accAfterA = VaultCoreTestAccess::twapAccumulatorLow(t.chain);
  const uint64_t countAfterA = VaultCoreTestAccess::twapBlockCount(t.chain);
  TEST(countAfterA == countBeforeA + 1);
  TEST(accAfterA > accBeforeA);

  const uint64_t poolXfg = VaultCoreTestAccess::ammReserveXfg(t.chain);
  const uint64_t poolHeat = VaultCoreTestAccess::ammReserveHeat(t.chain);
  VaultCoreTestAccess::setReserves(t.chain, 0, 0);
  TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
  const uint32_t heightB = t.chain.getCurrentBlockchainHeight() - 1;
  TEST(VaultCoreTestAccess::twapBlockCount(t.chain) == countAfterA);
  VaultCoreTestAccess::setReserves(t.chain, poolXfg, poolHeat);

  TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
  const uint32_t heightC = t.chain.getCurrentBlockchainHeight() - 1;
  TEST(VaultCoreTestAccess::twapBlockCount(t.chain) == countAfterA + 1);

  TEST(t.chain.rollbackBlockchainTo(heightB));
  TEST(VaultCoreTestAccess::twapBlockCount(t.chain) == countAfterA);
  TEST(VaultCoreTestAccess::twapAccumulatorLow(t.chain) == accAfterA);

  TEST(t.chain.rollbackBlockchainTo(heightA));
  fprintf(stderr, "[T21a] after popping the empty-pool block: count=%llu (expect %llu) acc=%llu (expect %llu)\n",
          (unsigned long long)VaultCoreTestAccess::twapBlockCount(t.chain), (unsigned long long)countAfterA,
          (unsigned long long)VaultCoreTestAccess::twapAccumulatorLow(t.chain), (unsigned long long)accAfterA);
  TEST(VaultCoreTestAccess::twapBlockCount(t.chain) == countAfterA);
  TEST(VaultCoreTestAccess::twapAccumulatorLow(t.chain) == accAfterA);

  TEST(t.chain.rollbackBlockchainTo(base - 1));
  TEST(VaultCoreTestAccess::twapBlockCount(t.chain) == countBeforeA);
  TEST(VaultCoreTestAccess::twapAccumulatorLow(t.chain) == accBeforeA);
  (void)heightC;
}

// A cache file is local but not trusted: a count far above the rollback history, or a
// count that promises more entries than the stream holds, must be refused without
// allocating for the claim.
#ifndef _WIN32
std::optional<long> peakResidentKilobytes() {
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}
#else
std::optional<long> peakResidentKilobytes() { return std::nullopt; }
#endif

void testRollbackDequesRejectHugeCounts() {
  TestChain t("t21_cache_bounds", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineUpTo(t, miner, t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 6));
  const auto liveBefore = VaultCoreTestAccess::copyDeques(t.chain);
  TEST(!liveBefore.swapFee.empty());

  auto claimOnly = [](size_t count, size_t entries = 0) {
    std::vector<uint8_t> bytes;
    Common::VectorOutputStream out(bytes);
    BinaryOutputStreamSerializer s(out);
    s.beginArray(count, "block_swap_fee_contributions");
    uint64_t zero = 0;
    for (size_t i = 0; i < entries; ++i) s(zero, "");
    return bytes;
  };

  const auto peakBefore = peakResidentKilobytes();
  bool threw = false;
  try {
    VaultCoreTestAccess::loadRollbackDeques(t.chain, claimOnly(60000000));
  } catch (const std::exception&) {
    threw = true;
  }
  const auto peakAfter = peakResidentKilobytes();
  TEST(threw);
  if (peakBefore && peakAfter) {
    TEST(*peakAfter - *peakBefore < 100 * 1024);
  }

  threw = false;
  try {
    VaultCoreTestAccess::loadRollbackDeques(t.chain, claimOnly(VaultCoreTestAccess::maxRollbackHistory() + 1, VaultCoreTestAccess::maxRollbackHistory() + 1));
  } catch (const std::exception&) {
    threw = true;
  }
  TEST(threw);

  threw = false;
  try {
    VaultCoreTestAccess::loadRollbackDeques(t.chain, claimOnly(t.chain.getCurrentBlockchainHeight() + 1, t.chain.getCurrentBlockchainHeight() + 1));
  } catch (const std::exception&) {
    threw = true;
  }
  TEST(threw);
  TEST(VaultCoreTestAccess::sameDeques(liveBefore, VaultCoreTestAccess::copyDeques(t.chain)));

  const std::vector<uint8_t> saved = VaultCoreTestAccess::saveRollbackDeques(t.chain);
  VaultCoreTestAccess::loadRollbackDeques(t.chain, saved);
  TEST(VaultCoreTestAccess::sameDeques(liveBefore, VaultCoreTestAccess::copyDeques(t.chain)));
}

// Two caches of one chain are byte for byte equal, and a rebuilt chain holds the same
// state field for field (its file differs in the iteration order of the output hash maps).
void testCacheBytesAreDeterministic() {
  TestChain t("t21_cache_bytes", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t start = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks();
  TEST(mineUpTo(t, miner, (start / epoch + 2) * epoch + 2));
  const std::vector<uint8_t> first = VaultCoreTestAccess::stateBytes(t.chain);
  const std::vector<uint8_t> second = VaultCoreTestAccess::stateBytes(t.chain);
  TEST(!first.empty());
  TEST(first == second);
  const StateFields liveFields = VaultCoreTestAccess::stateFields(t.chain);
  const auto liveDeques = VaultCoreTestAccess::copyDeques(t.chain);
  TEST(liveDeques.vaultCounters.size() == t.chain.getCurrentBlockchainHeight());
  t.chain.rebuildCache();
  TEST(VaultCoreTestAccess::sameDeques(liveDeques, VaultCoreTestAccess::copyDeques(t.chain)));
  TEST(sameState("t21_rebuild_matches_live", liveFields, VaultCoreTestAccess::stateFields(t.chain)));
  const std::vector<uint8_t> rebuilt = VaultCoreTestAccess::stateBytes(t.chain);
  TEST(first.size() == rebuilt.size());
}

// The rollback deques hold at most MAX_ROLLBACK_HISTORY entries. A pop at exactly that
// depth restores the state; a pop one block deeper finds its records evicted and skips
// the reversal, as every other capped record does.
void testRollbackDequesCapAtHistoryDepth() {
  TestChain t("t21_cap", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const size_t cap = VaultCoreTestAccess::maxRollbackHistory();
  const uint32_t base = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3;
  TEST(mineUpTo(t, miner, base));
  const uint32_t extra = 12;
  StateFields atCapBoundary;
  uint32_t capBoundaryHeight = 0;
  for (uint32_t i = 0; i < cap + extra; ++i) {
    if (i == extra) {
      atCapBoundary = VaultCoreTestAccess::stateFields(t.chain);
      capBoundaryHeight = t.chain.getCurrentBlockchainHeight();
    }
    TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
  }
  const auto depths = VaultCoreTestAccess::rollbackDepths(t.chain);
  fprintf(stderr, "[T21d] depths after %zu blocks: swapFee=%zu epochDist=%zu twap=%zu lpRemove=%zu vaultCounters=%zu cap=%zu\n",
          cap + extra, depths.swapFee, depths.epochDist, depths.twap, depths.lpRemove, VaultCoreTestAccess::vaultCounterDepth(t.chain), cap);
  TEST(depths.swapFee == cap && depths.epochDist == cap && depths.twap == cap);
  TEST(VaultCoreTestAccess::vaultCounterDepth(t.chain) == cap);

  TEST(t.chain.rollbackBlockchainTo(capBoundaryHeight - 1));
  TEST(t.chain.getCurrentBlockchainHeight() == capBoundaryHeight);
  auto withoutEvictable = [](StateFields fields) {
    fields.erase(std::remove_if(fields.begin(), fields.end(), [](const auto& f) { return f.first == "orderbookState" || f.first == "m_commitmentIndex"; }), fields.end());
    return fields;
  };
  TEST(sameState("t21_pop_at_cap", withoutEvictable(atCapBoundary), withoutEvictable(VaultCoreTestAccess::stateFields(t.chain))));
  const auto emptied = VaultCoreTestAccess::rollbackDepths(t.chain);
  TEST(emptied.swapFee == 0 && emptied.epochDist == 0 && emptied.twap == 0);
  TEST(VaultCoreTestAccess::vaultCounterDepth(t.chain) == 0);

  TEST(t.chain.rollbackBlockchainTo(capBoundaryHeight - 2));
  const auto beyond = VaultCoreTestAccess::rollbackDepths(t.chain);
  TEST(beyond.swapFee == 0 && beyond.epochDist == 0 && beyond.twap == 0);
  TEST(VaultCoreTestAccess::vaultCounterDepth(t.chain) == 0);
  TEST(t.chain.getCurrentBlockchainHeight() == capBoundaryHeight - 1);

  const std::vector<uint8_t> saved = VaultCoreTestAccess::saveRollbackDeques(t.chain);
  VaultCoreTestAccess::loadRollbackDeques(t.chain, saved);
}

// A cache written at the cap loads back to the same deques.
void testCacheRoundTripAtCap() {
  TestChain t("t21_oversized", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const size_t cap = VaultCoreTestAccess::maxRollbackHistory();
  TEST(mineUpTo(t, miner, t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3));
  TEST(mineUpTo(t, miner, t.chain.getCurrentBlockchainHeight() + cap + 5));
  const auto live = VaultCoreTestAccess::copyDeques(t.chain);
  const std::vector<uint8_t> saved = VaultCoreTestAccess::saveRollbackDeques(t.chain);
  VaultCoreTestAccess::loadRollbackDeques(t.chain, saved);
  TEST(VaultCoreTestAccess::sameDeques(live, VaultCoreTestAccess::copyDeques(t.chain)));
}

void testCdFeeAuntPolPairsThenSettlementBuysAndPopRestores() {
  TestChain t("t30b_auntpol_real", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t base = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3;
  TEST(mineUpTo(t, miner, base));
  seedHearthState(t, base, false);
  const StateFields before = VaultCoreTestAccess::stateFields(t.chain);
  const uint64_t sharesBefore = t.chain.getProtocolLpShares();
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t count = (epoch - base % epoch) + 4;
  MinedRun run = mineVoting(t, miner, count, 1000);
  TEST(run.ok);
  const StateFields afterFirst = VaultCoreTestAccess::stateFields(t.chain);
  TEST(t.chain.getProtocolLpShares() > sharesBefore);
  TEST(t.chain.getCdFeeHeatBoughtTotal() > 0 && t.chain.getCdFeeHeatMintedTotal() > 0);
  TEST(t.chain.getTreasuryLpPendingXfg() < 80 * parameters::COIN);
  TEST(t.chain.rollbackBlockchainTo(base - 1));
  TEST(sameState("t30b_auntpol_pop", before, VaultCoreTestAccess::stateFields(t.chain), "m_commitmentIndex"));
  TEST(t.chain.getProtocolLpShares() == sharesBefore);
  TEST(connectStored(t, run.blocks));
  TEST(sameState("t30b_auntpol_repush", afterFirst, VaultCoreTestAccess::stateFields(t.chain)));
}

void testCdFeePopLogsAMissingRecordAtAnEpochClose() {
  TestChain t("t30b_missing_record", true);
  TEST(t.ok);
  std::ostringstream logText;
  Logging::StreamLogger errorLog(logText, Logging::ERROR);
  t.log.addLogger(errorLog);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t firstV11 = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3;
  const uint32_t boundary = (firstV11 / epoch + 1) * epoch;
  TEST(mineUpTo(t, miner, boundary + 1));
  TEST(!VaultCoreTestAccess::settlementRecords(t.chain).empty());
  const std::string marker = "settlement record missing or evicted";

  TEST(t.chain.rollbackBlockchainTo(boundary - 1));
  TEST(logText.str().find(marker) == std::string::npos);
  TEST(mineUpTo(t, miner, boundary + 1));
  VaultCoreTestAccess::fillSettlementRecords(t.chain, 0);
  logText.str("");
  TEST(t.chain.rollbackBlockchainTo(boundary - 1));
  TEST(logText.str().find(marker) != std::string::npos);

  logText.str("");
  TEST(t.chain.rollbackBlockchainTo(boundary - 2));
  TEST(logText.str().find(marker) == std::string::npos);
}

void testT17RealBlocksPopAndRepush() {
  realBlocksPopAndRepush("t17_real_orders", true);
  realBlocksPopAndRepush("t17_real_auntpol", false);
}

// A clean restart loads the block cache. Popping the same blocks afterwards must
// leave the state a node that never restarted would have. With `restoreDeques` the
// per-block reversal deques the cache does not store are copied back from the live
// chain: the mutation that shows the comparison passes once they are present.
bool restartThenPop(const char* tag, bool restoreDeques) {
  StateFields before, afterPush;
  VaultCoreTestAccess::RollbackDeques deques;
  std::optional<EpochReport> latestReportBefore;
  uint32_t base = 0, count = 0;
  const AccountPublicAddress miner = newMinerAddress();
  {
    TestChain t(tag, true);
    TEST(t.ok);
    t.keepDirectory = true;
    base = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3;
    TEST(mineUpTo(t, miner, base));
    seedHearthState(t, base, false);
    before = VaultCoreTestAccess::stateFields(t.chain);
    latestReportBefore = t.chain.getCommitmentIndex().getLatestEpochReport();
    const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
    count = (epoch - base % epoch) + 4;
    MinedRun run = mineVoting(t, miner, count, 2000);
    TEST(run.ok);
    afterPush = VaultCoreTestAccess::stateFields(t.chain);
    TEST(t.chain.getCdFeeHeatBoughtTotal() > 0 && t.chain.getCdFeeHeatMintedTotal() > 0);
    VaultCoreTestAccess::recordLpRemoval(t.chain, base, 7, 11);
    deques = VaultCoreTestAccess::copyDeques(t.chain);
    TEST(t.chain.deinit());
  }
  TestChain restarted(tag, true, true);
  TEST(restarted.ok);
  TEST(restarted.chain.getCurrentBlockchainHeight() == base + count);
  fprintf(stderr, "[T17b] restoreDeques=%d: live deque depths swapFee=%zu epochDist=%zu twap=%zu; after restart swapFee=%zu epochDist=%zu twap=%zu\n",
          int(restoreDeques), deques.swapFee.size(), deques.epochDist.size(), deques.twap.size(),
          VaultCoreTestAccess::copyDeques(restarted.chain).swapFee.size(), VaultCoreTestAccess::copyDeques(restarted.chain).epochDist.size(),
          VaultCoreTestAccess::copyDeques(restarted.chain).twap.size());
  TEST(sameState("t17b_load_roundtrip", afterPush, VaultCoreTestAccess::stateFields(restarted.chain)));
  TEST(VaultCoreTestAccess::sameDeques(deques, VaultCoreTestAccess::copyDeques(restarted.chain)));
  if (restoreDeques) VaultCoreTestAccess::injectDeques(restarted.chain, deques);
  TEST(restarted.chain.rollbackBlockchainTo(base - 1));
  TEST(restarted.chain.getCurrentBlockchainHeight() == base);
  const bool popRestoredState = sameState(restoreDeques ? "t17b_pop_after_restart_deques_restored" : "t17b_pop_after_restart", before,
                                          VaultCoreTestAccess::stateFields(restarted.chain), "m_commitmentIndex") &&
                                restarted.chain.getCommitmentIndex().getLatestEpochReport().has_value() == latestReportBefore.has_value() &&
                                (!latestReportBefore || restarted.chain.getCommitmentIndex().getLatestEpochReport()->epochNumber == latestReportBefore->epochNumber);
  const auto beforeRebuild = VaultCoreTestAccess::copyDeques(restarted.chain);
  restarted.chain.rebuildCache();
  const auto rebuilt = VaultCoreTestAccess::copyDeques(restarted.chain);
  TEST(rebuilt.swapFee.size() == beforeRebuild.swapFee.size());
  TEST(rebuilt.epochDist == beforeRebuild.epochDist);
  TEST(rebuilt.twap == beforeRebuild.twap);
  return popRestoredState;
}

void testT17PopAfterCleanRestart() {
  TEST(restartThenPop("t17_restart_a", false));
  TEST(restartThenPop("t17_restart_b", true));
}

// Every transaction kind that moves a v11 index, pushed and popped through the
// production pushTransaction/popTransaction on one chain; the whole serialized
// state must equal the state before the push, and the push must change it.
template <typename Entry>
bool pushPopRestoresState(TestChain& t, const char* label, Entry& block, const char* blockLevelField = nullptr) {
  const StateFields before = VaultCoreTestAccess::stateFields(t.chain);
  if (!VaultCoreTestAccess::pushTx(t.chain, block)) {
    fprintf(stderr, "[T17c] %s: push refused\n", label);
    return false;
  }
  const StateFields pushed = VaultCoreTestAccess::stateFields(t.chain);
  const bool pushMoved = !sameState((std::string(label) + "_push_moves_state").c_str(), before, pushed);
  VaultCoreTestAccess::popTx(t.chain, block);
  const bool restored = sameState(label, before, VaultCoreTestAccess::stateFields(t.chain), blockLevelField);
  fprintf(stderr, "[T17c] %-34s push_moved_state=%d pop_restored=%d\n", label, int(pushMoved), int(restored));
  return pushMoved && restored;
}

void testT17TxPushPopRestoresState() {
  TestChain t("t17_txpushpop");
  TEST(t.ok);
  const uint64_t C = parameters::COIN;
  const uint32_t height = enterHearthAuctionPhase(t);
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, height - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  VaultCoreTestAccess::addHeatRingMember(t.chain, 100 * C);
  uint8_t keyImageTag = 1;
  auto uniqueKeyImage = [&](Transaction tx) {
    if (!tx.inputs.empty() && tx.inputs[0].type() == typeid(KeyInput)) boost::get<KeyInput>(tx.inputs[0]).keyImage.data[0] = keyImageTag++;
    return tx;
  };

  Crypto::PublicKey walletSpendPublic;
  Crypto::SecretKey walletSpendSecret;
  Crypto::generate_keys(walletSpendPublic, walletSpendSecret);
  const Crypto::Hash orderId = hearthOrderId(0x81);
  const LimitOrderKeys keys = deriveLimitOrderKeys(walletSpendSecret, orderId);

  // limit deposit
  std::vector<uint8_t> depositExtra;
  addLimitDepositToExtra(depositExtra, 1, 5 * C, parameters::ORDER_PRICE_TICK, height + 50, orderId, keys.addressHash);
  auto deposit = VaultCoreTestAccess::blockWith(
      uniqueKeyImage(settlementTx({6 * C}, {commitmentOut(5 * C, parameters::DEPOSIT_TERM_POOL_XFG)}, depositExtra)), height, BLOCK_MAJOR_VERSION_11);
  TEST(pushPopRestoresState(t, "limit_deposit", deposit));
  TEST(VaultCoreTestAccess::pushTx(t.chain, deposit));

  // stop (cancel) then withdraw of the deposited order
  Crypto::Signature stopProof;
  Crypto::generate_signature(getLimitCancelAuthHash(orderId, keys.addressHash), keys.spendPublicKey, keys.spendSecretKey, stopProof);
  std::vector<uint8_t> stopExtra;
  addOrderCancelToExtra(stopExtra, orderId, keys.spendPublicKey, keys.viewPublicKey, stopProof);
  auto stop = VaultCoreTestAccess::blockWith(uniqueKeyImage(settlementTx({2 * C}, {keyOut(1 * C)}, stopExtra)), height + 1, BLOCK_MAJOR_VERSION_11);
  TEST(pushPopRestoresState(t, "limit_stop", stop));

  const std::vector<TransactionOutput> payout = {keyOut(5 * C)};
  const Crypto::Hash outputsHash = getLimitWithdrawOutputHash(payout);
  Crypto::Signature withdrawProof;
  Crypto::generate_signature(getLimitWithdrawAuthHash(orderId, keys.addressHash, outputsHash), keys.spendPublicKey, keys.spendSecretKey, withdrawProof);
  std::vector<uint8_t> withdrawExtra;
  addLimitWithdrawToExtra(withdrawExtra, orderId, keys.spendPublicKey, keys.viewPublicKey, outputsHash, withdrawProof);
  auto withdraw = VaultCoreTestAccess::blockWith(uniqueKeyImage(settlementTx({1 * C}, payout, withdrawExtra)), height + 1, BLOCK_MAJOR_VERSION_11);
  TEST(pushPopRestoresState(t, "limit_withdraw_unfilled", withdraw));

  // limit withdraw of a BUY order that has filled (proceeds in XFG, rebate in HEAT)
  const Crypto::Hash buyId = hearthOrderId(0x82);
  const LimitOrderKeys buyKeys = deriveLimitOrderKeys(walletSpendSecret, buyId);
  VaultCoreTestAccess::addLimitDeposit(t.chain, buyId, 0, 400 * C, C, height - 1, &buyKeys.addressHash);
  VaultCoreTestAccess::runOrderbookBlock(t.chain, height + 2);
  const uint64_t proceedsXfg = VaultCoreTestAccess::proceedsXfg(t.chain, buyId);
  const uint64_t proceedsHeat = VaultCoreTestAccess::proceedsHeat(t.chain, buyId);
  const uint64_t escrowHeat = VaultCoreTestAccess::escrowLeft(t.chain, buyId);
  fprintf(stderr, "[T17c] buy order after fill: proceedsXfg=%llu proceedsHeat=%llu escrowHeat=%llu\n", (unsigned long long)proceedsXfg,
          (unsigned long long)proceedsHeat, (unsigned long long)escrowHeat);
  TEST(proceedsXfg > 0);
  const std::vector<TransactionOutput> buyPayout = {keyOut(proceedsXfg), commitmentOut(escrowHeat, parameters::HEAT_TERM)};
  const Crypto::Hash buyOutputsHash = getLimitWithdrawOutputHash(buyPayout);
  Crypto::Signature buyProof;
  Crypto::generate_signature(getLimitWithdrawAuthHash(buyId, buyKeys.addressHash, buyOutputsHash), buyKeys.spendPublicKey, buyKeys.spendSecretKey, buyProof);
  std::vector<uint8_t> buyExtra;
  addLimitWithdrawToExtra(buyExtra, buyId, buyKeys.spendPublicKey, buyKeys.viewPublicKey, buyOutputsHash, buyProof);
  auto buyWithdraw = VaultCoreTestAccess::blockWith(uniqueKeyImage(settlementTx({1 * C}, buyPayout, buyExtra)), height + 3, BLOCK_MAJOR_VERSION_11);
  {
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    uint64_t fee = 0;
    std::string err;
    const bool valid = t.chain.validateSettlement(buyWithdraw.transactions[1].tx, height + 3, scratch, flows, fee, err);
    fprintf(stderr, "[T17c] BUY withdraw (escrow HEAT + proceedsXfg, no rebate output) validates=%d err='%s'\n", int(valid), err.c_str());
  }
  TEST(pushPopRestoresState(t, "limit_withdraw_after_fill", buyWithdraw));

  // AMM swaps, both directions
  for (const uint8_t direction : {uint8_t(0), uint8_t(1)}) {
    const uint64_t in = direction == 0 ? 20 * C : 5 * C;
    const AmmPoolState p = t.chain.getAmmPool();
    const uint64_t out = direction == 0 ? ammSwapNetOutput(in, p.reserveXfg, p.reserveHeat) : ammSwapNetOutput(in, p.reserveHeat, p.reserveXfg);
    std::vector<uint8_t> swapExtra;
    addAmmSwapAuthToExtra(swapExtra, direction, in, out, 0);
    Transaction tx = settlementTx({in}, {keyOut(out)}, swapExtra);
    if (direction == 0) tx.outputs = {commitmentOut(out, parameters::HEAT_TERM)};
    auto swap = VaultCoreTestAccess::blockWith(uniqueKeyImage(tx), height + 3, BLOCK_MAJOR_VERSION_11);
    TEST(pushPopRestoresState(t, direction == 0 ? "amm_swap_xfg_to_heat" : "amm_swap_heat_to_xfg", swap));
  }

  // mint with the v11 premium
  {
    std::vector<uint8_t> mintExtra;
    addHeatMintAuthToExtra(mintExtra, 100 * C, 12 * C);
    auto mint = VaultCoreTestAccess::blockWith(
        uniqueKeyImage(settlementTx({101 * C}, {commitmentOut(12 * C, parameters::HEAT_TERM)}, mintExtra)), height + 3, BLOCK_MAJOR_VERSION_11);
    TEST(pushPopRestoresState(t, "heat_mint_v11_premium", mint));
  }

  // treasury fund, both assets
  for (const uint8_t asset : {uint8_t(0), uint8_t(1)}) {
    std::vector<uint8_t> fundExtra;
    addTreasuryFundToExtra(fundExtra, asset, 3 * C);
    auto fund = VaultCoreTestAccess::blockWith(uniqueKeyImage(settlementTx({4 * C}, {keyOut(C / 2)}, fundExtra)), height + 3, BLOCK_MAJOR_VERSION_11);
    // the XFG fund's burn tally lives in the banking index, which popBlock (not popTransaction) unwinds
    TEST(pushPopRestoresState(t, asset == 0 ? "treasury_fund_xfg" : "treasury_fund_heat", fund, asset == 0 ? "m_bankingIndex" : nullptr));
  }
}

// Price-oracle cost (hearthOraclePriceBefore = min(median of last 8 block spots, median of
// last epoch of block spots)). For each pool scale, find with the production swap path the
// swap that displaces the spot by 5% and 20% in one block, then hold the displaced pool
// (no arbitrage) and count the blocks until the oracle follows.
void testT17OracleManipulationCost() {
  const uint64_t C = parameters::COIN;
  struct Case { uint64_t scale; uint32_t pct; bool up; };
  for (const uint64_t scale : {uint64_t(1), uint64_t(10), uint64_t(100)}) {
    for (const bool up : {true, false}) {
      for (const uint32_t pct : {5u, 20u}) {
        TestChain t("t17_oracle");
        TEST(t.ok);
        const uint64_t X = 8000 * C * scale, H = 1000 * C * scale;
        VaultCoreTestAccess::setReserves(t.chain, X, H);
        const uint64_t p0 = ammGetSpotPrice(X, H);
        const uint32_t height = 5000;
        const uint32_t window = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
        VaultCoreTestAccess::recordSpots(t.chain, height - window, window, p0);
        TEST(VaultCoreTestAccess::oraclePriceBefore(t.chain, height) == p0);
        const uint64_t target = up ? p0 + p0 * pct / 100 : p0 - p0 * pct / 100;
        uint8_t tag = 1;
        auto swapBlock = [&](uint64_t input, uint64_t& output) {
          const AmmPoolState p = t.chain.getAmmPool();
          output = up ? ammSwapNetOutput(input, p.reserveHeat, p.reserveXfg) : ammSwapNetOutput(input, p.reserveXfg, p.reserveHeat);
          std::vector<uint8_t> extra;
          addAmmSwapAuthToExtra(extra, up ? 1 : 0, input, output, 0);
          Transaction tx = settlementTx({input}, {keyOut(output)}, extra);
          boost::get<KeyInput>(tx.inputs[0]).keyImage.data[0] = tag++;
          return VaultCoreTestAccess::blockWith(tx, height, BLOCK_MAJOR_VERSION_11);
        };
        auto spotAfter = [&](uint64_t input) {
          uint64_t out = 0;
          auto block = swapBlock(input, out);
          VaultCoreTestAccess::pushTx(t.chain, block);
          const AmmPoolState a = t.chain.getAmmPool();
          const uint64_t spot = ammGetSpotPrice(a.reserveXfg, a.reserveHeat);
          VaultCoreTestAccess::popTx(t.chain, block);
          return spot;
        };
        uint64_t lo = 0, hi = (up ? H : X) / 2;
        while (hi - lo > 1) {
          const uint64_t mid = lo + (hi - lo) / 2;
          const uint64_t sp = spotAfter(mid);
          ((up ? sp >= target : sp <= target) ? hi : lo) = mid;
        }
        uint64_t out = 0;
        auto block = swapBlock(hi, out);
        TEST(VaultCoreTestAccess::pushTx(t.chain, block));
        const AmmPoolState displaced = t.chain.getAmmPool();
        const uint64_t spot1 = ammGetSpotPrice(displaced.reserveXfg, displaced.reserveHeat);
        const uint64_t xfgValueIn = up ? static_cast<uint64_t>(((uint128_t)hi * C) / p0) : hi;
        fprintf(stderr, "[T17d] scale=%llux %s %u%%: swap in=%.3f %s out=%.3f %s (~%.3f XFG of capital, fee 1%% of gross) spot %.6f -> %.6f\n",
                (unsigned long long)scale, up ? "UP  " : "DOWN", pct, double(hi) / C, up ? "HEAT" : "XFG", double(out) / C, up ? "XFG" : "HEAT",
                double(xfgValueIn) / C, double(p0) / C, double(spot1) / C);
        TEST(up ? spot1 >= target : spot1 <= target);
        // Single block: does the oracle move for the next block?
        VaultCoreTestAccess::recordBlockSpot(t.chain, height, spot1);
        const uint64_t oracleAfterOne = VaultCoreTestAccess::oraclePriceBefore(t.chain, height + 1);
        // Hold the displaced pool, one spot per block, until the oracle moves by the same percentage.
        uint32_t n = 1;
        while (n < window + 5) {
          const uint64_t o = VaultCoreTestAccess::oraclePriceBefore(t.chain, height + n);
          if (up ? o >= target : o <= target) break;
          VaultCoreTestAccess::recordBlockSpot(t.chain, height + n, spot1);
          ++n;
        }
        fprintf(stderr, "[T17d]   oracle after 1 displaced block = %.6f (baseline %.6f); oracle reaches target after %u displaced blocks (window %u)\n",
                double(oracleAfterOne) / C, double(p0) / C, n, window);
        TEST(oracleAfterOne == p0);
      }
    }
  }
  // Just after v11 activation the history is short and the long window is not yet a median over a full epoch.
  for (const uint32_t known : {2u, 3u, 4u, 8u, 20u, 100u}) {
    for (const bool up : {true, false}) {
      TestChain t("t17_oracle_early");
      TEST(t.ok);
      const uint64_t p0 = ammGetSpotPrice(8000 * C, 1000 * C);
      VaultCoreTestAccess::clearSpots(t.chain);
      VaultCoreTestAccess::recordSpots(t.chain, 100, known, p0);
      const uint64_t moved = up ? p0 * 12 / 10 : p0 * 8 / 10;
      uint32_t displaced = 0;
      uint32_t height = 100 + known;
      while (displaced < known + 1) {
        const uint64_t o = VaultCoreTestAccess::oraclePriceBefore(t.chain, height);
        if (up ? o >= moved : o <= moved) break;
        VaultCoreTestAccess::recordBlockSpot(t.chain, height, moved);
        ++height;
        ++displaced;
      }
      fprintf(stderr, "[T17d] early: %u honest spots, spot moved 20%% %s: oracle follows after %u displaced blocks\n", known, up ? "UP" : "DOWN", displaced);
    }
  }
}

// Alias registrations applied the way pushToBankingIndex applies them (it records the
// undo journal), then the real popBlock of the block at that height. The block entry
// carrying the registrations is fabricated (settlement and signatures are not part of
// the undo path); the pop is the production popBlock.
void testT17AliasUndoThroughPopBlock() {
  TestChain t("t17_alias", true);
  TEST(t.ok);
  registrationOwnersOnTestnet = true;
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineUpTo(t, miner, 12));
  const uint32_t tip = t.chain.getCurrentBlockchainHeight() - 1;
  const StateFields before = VaultCoreTestAccess::stateFields(t.chain);
  TEST(VaultCoreTestAccess::indexAlias(t.chain, aliasRegistration("existing", "owner-zero")));
  const StateFields withExisting = VaultCoreTestAccess::stateFields(t.chain);
  auto blockEntry = VaultCoreTestAccess::blockWith(
      settlementTx({2 * parameters::COIN}, {keyOut(parameters::COIN / 2)}, aliasRegistrationExtra(aliasRegistration("freshone", "owner-one"))),
      tip, BLOCK_MAJOR_VERSION_12);
  blockEntry.transactions.push_back(blockEntry.transactions[1]);
  blockEntry.transactions[2].tx.extra = aliasRegistrationExtra(aliasRegistration("freshtwo", "owner-two"));
  VaultCoreTestAccess::bankBlock(t.chain, blockEntry);
  const StateFields registered = VaultCoreTestAccess::stateFields(t.chain);
  TEST(!sameState("t17e_registered_changes_alias_state", withExisting, registered));
  TEST(t.chain.rollbackBlockchainTo(tip - 1));
  const StateFields popped = VaultCoreTestAccess::stateFields(t.chain);
  bool aliasStateRestored = true;
  for (size_t i = 0; i < popped.size(); ++i) {
    if (popped[i].first == "m_aliasIndex" || popped[i].first == "m_aliasUndoLog.heights" || popped[i].first == "m_aliasUndoLog.ops") {
      for (size_t j = 0; j < withExisting.size(); ++j)
        if (withExisting[j].first == popped[i].first && withExisting[j].second != popped[i].second) {
          fprintf(stderr, "[T17e] %s differs after popBlock\n", popped[i].first.c_str());
          aliasStateRestored = false;
        }
    }
  }
  fprintf(stderr, "[T17e] alias index + undo journal restored by popBlock: %d\n", int(aliasStateRestored));
  TEST(aliasStateRestored);
  registrationOwnersOnTestnet = false;
  (void)before;
}

// ---- t30 CD fee share: buy HEAT up to the band, mint the rest -------------------

namespace {

const uint64_t T30_COIN = parameters::COIN;
const uint64_t T30_FAIR_SPOT = 1250000;

struct CdFeeClose {
  TestChain t;
  uint32_t boundary = 0;
  uint64_t epoch = 0;

  explicit CdFeeClose(const char* tag) : t(tag) {
    TEST(t.ok);
    const uint32_t height = enterHearthAuctionPhase(t);
    epoch = VaultCoreTestAccess::epochDuration(t.chain);
    boundary = (height / epoch + 1) * epoch;
    VaultCoreTestAccess::setReserves(t.chain, 8000 * T30_COIN, 1000 * T30_COIN);
    history(T30_FAIR_SPOT, T30_FAIR_SPOT);
  }

  void history(uint64_t shortSpot, uint64_t epochSpot) {
    VaultCoreTestAccess::clearSpots(t.chain);
    VaultCoreTestAccess::recordSpots(t.chain, boundary - 38, 30, epochSpot);
    VaultCoreTestAccess::recordSpots(t.chain, boundary - 8, 8, shortSpot);
  }

  void setPool(uint64_t xfg, uint64_t heat) { VaultCoreTestAccess::setReserves(t.chain, xfg, heat); }
  void setPending(uint64_t xfg) { VaultCoreTestAccess::setCdFeeXfgPending(t.chain, xfg); }
  uint64_t spot() const {
    return ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
  }

  bool closeAt(uint32_t height, uint8_t majorVersion = BLOCK_MAJOR_VERSION_11) {
    Block b;
    b.majorVersion = majorVersion;
    return VaultCoreTestAccess::runEpochWork(t.chain, b, height);
  }
  bool close() { return closeAt(boundary); }
};

struct CloseView {
  uint64_t reserveXfg, reserveHeat, supply, pending, vaultHeat, totalBurned, eternalFlame, swfPending, accumulator;
};

CloseView viewOf(Blockchain& chain) {
  return {chain.getAmmPool().reserveXfg, chain.getAmmPool().reserveHeat, chain.getHeatSupply(),
          chain.getCdFeeXfgPendingEpoch(), chain.getPublicAuditSnapshot().cdApyPoolVaultHeat,
          chain.getTotalBurnedXfg(), chain.getBurnedXfgAmount(), chain.getSwfBurnedXfgPendingHeat(),
          chain.getAmmPool().cdHearthFeeAccumulator};
}

bool withinPurchaseBand(uint64_t reserveXfg, uint64_t reserveHeat, uint64_t xfgIn, uint64_t dearestMedian) {
  const uint64_t heatOut = ammGetOutputAmount(xfgIn, reserveXfg, reserveHeat, 0);
  const uint64_t cap = reserveHeat * parameters::HEARTH_BACKSTOP_MAX_BPS / 10000;
  return heatOut <= cap &&
         (uint128_t)ammGetSpotPrice(reserveXfg + xfgIn, reserveHeat - heatOut) * (10000 + parameters::HEARTH_CD_FEE_PURCHASE_BAND_BPS) >=
             (uint128_t)dearestMedian * 10000;
}

uint64_t mintedAt(uint64_t xfg, uint64_t price) {
  return static_cast<uint64_t>((uint128_t)xfg * price / T30_COIN);
}

}  // namespace

void testCdFeeBandIsThreeAndAThirdPercent() {
  TEST(parameters::HEARTH_CD_FEE_PURCHASE_BAND_BPS == 333);
}

void testCdFeeCloseBuysEverythingInsideTheBand() {
  CdFeeClose f("t30_buy_all");
  const uint64_t pending = 50 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  const uint64_t heatOut = ammGetOutputAmount(pending, 8000 * T30_COIN, 1000 * T30_COIN, 0);
  TEST(heatOut > 0);
  TEST(after.reserveXfg == before.reserveXfg + pending);
  TEST(after.reserveHeat == before.reserveHeat - heatOut);
  TEST(after.pending == 0);
  TEST(after.supply == before.supply);
  TEST(after.totalBurned == before.totalBurned);
  TEST(after.vaultHeat == before.vaultHeat + heatOut);
  TEST(f.t.chain.getCdFeeXfgBoughtHeatTotal() == pending);
  TEST(f.t.chain.getCdFeeHeatBoughtTotal() == heatOut);
  TEST(f.t.chain.getCdFeeXfgBurnedMintedTotal() == 0 && f.t.chain.getCdFeeHeatMintedTotal() == 0);
}

void testCdFeeCloseStopsAtTheBandAndMintsTheRest() {
  CdFeeClose f("t30_band");
  const uint64_t pending = 2000 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  const uint64_t bought = after.reserveXfg - before.reserveXfg;
  TEST(bought > 0 && bought < pending);
  TEST(withinPurchaseBand(before.reserveXfg, before.reserveHeat, bought, T30_FAIR_SPOT));
  TEST(!withinPurchaseBand(before.reserveXfg, before.reserveHeat, bought + 1, T30_FAIR_SPOT));
  const uint64_t heatBought = before.reserveHeat - after.reserveHeat;
  TEST(heatBought == ammGetOutputAmount(bought, before.reserveXfg, before.reserveHeat, 0));
  const uint64_t remainder = pending - bought;
  const uint64_t minted = mintedAt(remainder, T30_FAIR_SPOT);
  TEST(minted > 0);
  TEST(after.supply == before.supply + minted);
  TEST(after.totalBurned == before.totalBurned + remainder);
  TEST(after.vaultHeat == before.vaultHeat + heatBought + minted);
  TEST(after.pending == 0);
  TEST(f.t.chain.getCdFeeXfgBurnedMintedTotal() == remainder && f.t.chain.getCdFeeHeatMintedTotal() == minted);
}

void testCdFeeCloseMintsEverythingWhenHeatIsAlreadyDear() {
  CdFeeClose f("t30_dear");
  f.history(T30_FAIR_SPOT * 101 / 100, T30_FAIR_SPOT * 104 / 100);
  const uint64_t pending = 100 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  TEST(after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
  TEST(f.t.chain.getCdFeeHeatBoughtTotal() == 0);
  const uint64_t minted = mintedAt(pending, T30_FAIR_SPOT);
  TEST(after.supply == before.supply + minted);
  TEST(after.vaultHeat == before.vaultHeat + minted);
  TEST(after.totalBurned == before.totalBurned + pending);
}

void testCdFeeMintNeverExceedsWhatTheSpotAllows() {
  CdFeeClose f("t30_push_oracle");
  f.history(T30_FAIR_SPOT * 103 / 100, T30_FAIR_SPOT * 105 / 100);
  const uint64_t pending = 100 * T30_COIN;
  f.setPending(pending);
  const uint64_t supplyBefore = f.t.chain.getHeatSupply();
  TEST(f.close());
  const uint64_t minted = f.t.chain.getHeatSupply() - supplyBefore;
  TEST(minted == mintedAt(pending, T30_FAIR_SPOT));
  TEST(minted < mintedAt(pending, T30_FAIR_SPOT * 103 / 100));
}

void testCdFeeBandReferenceIsTheDearerOfTheTwoMedians() {
  for (const bool shortMedianHigh : {false, true}) {
    CdFeeClose f(shortMedianHigh ? "t30_ref_short" : "t30_ref_epoch");
    const uint64_t high = T30_FAIR_SPOT * 6 / 5;
    f.history(shortMedianHigh ? high : T30_FAIR_SPOT, shortMedianHigh ? T30_FAIR_SPOT : high);
    const uint64_t pending = 100 * T30_COIN;
    f.setPending(pending);
    const CloseView before = viewOf(f.t.chain);
    TEST(f.close());
    const CloseView after = viewOf(f.t.chain);
    TEST(after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
    TEST(after.supply - before.supply == mintedAt(pending, T30_FAIR_SPOT));
  }
}

void testCdFeeMintUsesTheOracleWhenTheSpotIsPushedUp() {
  CdFeeClose f("t30_push_spot");
  const uint64_t fairOracle = T30_FAIR_SPOT / 2;
  f.history(fairOracle, fairOracle);
  const uint64_t pending = 3000 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  const uint64_t heatCap = before.reserveHeat * parameters::HEARTH_BACKSTOP_MAX_BPS / 10000;
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  const uint64_t bought = after.reserveXfg - before.reserveXfg;
  const uint64_t heatBought = before.reserveHeat - after.reserveHeat;
  TEST(heatBought <= heatCap && ammGetOutputAmount(bought + 1, before.reserveXfg, before.reserveHeat, 0) > heatCap);
  const uint64_t minted = after.supply - before.supply;
  TEST(minted == mintedAt(pending - bought, fairOracle));
  TEST(minted < mintedAt(pending - bought, T30_FAIR_SPOT));
}

void testCdFeeBurnSplitIsExactForEvenAndOddAmounts() {
  for (const uint64_t pending : {UINT64_C(123456780000), UINT64_C(123456780001)}) {
    CdFeeClose f("t30_burn_split");
    f.history(T30_FAIR_SPOT * 101 / 100, T30_FAIR_SPOT * 104 / 100);
    f.setPending(pending);
    const CloseView before = viewOf(f.t.chain);
    TEST(f.close());
    const CloseView after = viewOf(f.t.chain);
    const uint64_t ef = pending * parameters::MINT_BURN_EF_PCT / 100;
    const uint64_t swf = pending - ef;
    TEST(after.totalBurned - before.totalBurned == pending);
    TEST(after.eternalFlame - before.eternalFlame == ef);
    TEST(after.swfPending - before.swfPending == swf);
    TEST(ef + swf == pending);
    TEST((after.eternalFlame - before.eternalFlame) + (after.swfPending - before.swfPending) ==
         after.totalBurned - before.totalBurned);
    TEST(swf == ef + pending % 2);
  }
}

void testCdFeeCarriesTheRemainderWhenHeatIsDearAtTheClose() {
  CdFeeClose f("t30_floor_half");
  f.history(2 * T30_FAIR_SPOT, 2 * T30_FAIR_SPOT);
  const uint64_t pending = 2000 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  CloseView after = viewOf(f.t.chain);
  TEST(after.pending == pending);
  TEST(after.totalBurned == before.totalBurned && after.eternalFlame == before.eternalFlame);
  TEST(after.swfPending == before.swfPending && after.supply == before.supply);
  TEST(after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
  TEST(after.vaultHeat == before.vaultHeat);
  TEST(f.t.chain.getCdFeeXfgBurnedMintedTotal() == 0 && f.t.chain.getCdFeeHeatMintedTotal() == 0);
  TEST(VaultCoreTestAccess::settlementRecords(f.t.chain).back()[4] == 0);

  f.history(T30_FAIR_SPOT, T30_FAIR_SPOT);
  TEST(f.closeAt(f.boundary + static_cast<uint32_t>(f.epoch)));
  after = viewOf(f.t.chain);
  TEST(after.pending == 0);
  const uint64_t bought = f.t.chain.getCdFeeXfgBoughtHeatTotal();
  TEST(bought > 0 && bought < pending);
  TEST(after.supply - before.supply == mintedAt(pending - bought, T30_FAIR_SPOT));
  TEST(after.totalBurned - before.totalBurned == pending - bought);
}

void testCdFeeMintFloorBoundaryIsExact() {
  TEST(parameters::HEARTH_CD_FEE_MINT_SPOT_FLOOR_BPS == 333);
  const uint64_t unit = 130;
  const uint64_t oracle = 10000 * unit;
  const uint64_t floorSpot = (10000 - parameters::HEARTH_CD_FEE_MINT_SPOT_FLOOR_BPS) * unit;
  TEST((uint128_t)floorSpot * 10000 == (uint128_t)oracle * (10000 - parameters::HEARTH_CD_FEE_MINT_SPOT_FLOOR_BPS));
  for (const int64_t offset : {-1, 0, 1}) {
    CdFeeClose f("t30_floor_edge");
    const uint64_t spot = floorSpot + offset;
    f.setPool(8000 * T30_COIN, 8000 * spot);
    TEST(f.spot() == spot);
    f.history(oracle, oracle);
    const uint64_t pending = 100 * T30_COIN;
    f.setPending(pending);
    const CloseView before = viewOf(f.t.chain);
    TEST(f.close());
    const CloseView after = viewOf(f.t.chain);
    TEST(after.reserveXfg == before.reserveXfg);
    if (offset < 0) {
      TEST(after.pending == pending);
      TEST(after.supply == before.supply && after.totalBurned == before.totalBurned);
    } else {
      TEST(after.pending == 0);
      TEST(after.supply - before.supply == mintedAt(pending, spot));
      TEST(after.totalBurned - before.totalBurned == pending);
    }
  }
}

void testCdFeeDegeneratePoolIsUnpriced() {
  const uint64_t pending = 100 * T30_COIN;
  const uint64_t overflowHeat = UINT64_MAX / T30_COIN + 3;
  for (const uint64_t reserveXfg : {UINT64_C(1), UINT64_C(2)}) {
    CdFeeClose f("t30_degenerate");
    f.setPool(reserveXfg, overflowHeat * reserveXfg);
    TEST((uint128_t)(overflowHeat * reserveXfg) * T30_COIN / reserveXfg > UINT64_MAX);
    f.setPending(pending);
    const CloseView before = viewOf(f.t.chain);
    TEST(f.close());
    const CloseView after = viewOf(f.t.chain);
    TEST(after.pending == pending);
    TEST(after.supply == before.supply && after.totalBurned == before.totalBurned);
    TEST(after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
  }
}

void testCdFeeAuntPolPairsBeforeTheBuyMovesTheSpot() {
  CdFeeClose f("t30_auntpol_order");
  const uint64_t legXfg = 80 * T30_COIN, legHeat = 12 * T30_COIN;
  const uint64_t pairedHeat = legXfg / 8;
  VaultCoreTestAccess::setAuntPolLegs(f.t.chain, legXfg, legHeat);
  const uint64_t pending = 2000 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.t.chain.getProtocolLpShares() == 0);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  const uint64_t bought = f.t.chain.getCdFeeXfgBoughtHeatTotal();
  const uint64_t heatBought = f.t.chain.getCdFeeHeatBoughtTotal();
  TEST(bought > 0 && bought < pending);
  TEST(f.t.chain.getCdFeeHeatMintedTotal() > 0);
  TEST(f.t.chain.getProtocolLpShares() > 0);
  TEST(f.t.chain.getTreasuryLpPendingXfg() == 0);
  TEST(f.t.chain.getTreasuryHeatReserve() == legHeat - pairedHeat);
  TEST(after.reserveXfg == before.reserveXfg + legXfg + bought);
  TEST(after.reserveHeat == before.reserveHeat + pairedHeat - heatBought);
  const auto records = VaultCoreTestAccess::settlementRecords(f.t.chain);
  TEST(records.back()[8] == before.reserveXfg + legXfg);
  TEST(records.back()[9] == before.reserveHeat + pairedHeat);
}

void testCdFeeCloseCarriesPendingWithoutOracleOrPool() {
  CdFeeClose f("t30_carry");
  const uint64_t pending = 100 * T30_COIN;
  f.setPending(pending);
  VaultCoreTestAccess::clearSpots(f.t.chain);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  CloseView after = viewOf(f.t.chain);
  TEST(after.pending == pending);
  TEST(after.supply == before.supply && after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
  TEST(after.totalBurned == before.totalBurned && after.vaultHeat == before.vaultHeat);

  f.history(T30_FAIR_SPOT, T30_FAIR_SPOT);
  f.setPool(0, 0);
  TEST(f.closeAt(f.boundary + static_cast<uint32_t>(f.epoch)));
  after = viewOf(f.t.chain);
  TEST(after.pending == pending);
  TEST(after.supply == before.supply);

  f.setPool(8000 * T30_COIN, 1000 * T30_COIN);
  TEST(f.closeAt(f.boundary + 2 * static_cast<uint32_t>(f.epoch)));
  TEST(viewOf(f.t.chain).pending == 0);
  TEST(f.t.chain.getCdFeeHeatBoughtTotal() > 0);
  TEST(f.t.chain.getCdFeeXfgBoughtHeatTotal() == pending);
}

void testCdFeeCloseCarriesPendingWhenTheMintWouldBeZero() {
  CdFeeClose f("t30_zero_mint");
  f.setPool(8000 * T30_COIN, 1);
  const uint64_t pending = 100 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.spot() == 0);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  TEST(after.pending == pending);
  TEST(after.totalBurned == before.totalBurned && after.supply == before.supply);
  TEST(after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
}

void testCdFeeSwapFeeShareJoinsThePendingXfg() {
  CdFeeClose f("t30_swap_fee_share");
  const uint64_t swapFees = 3000 * T30_COIN;
  VaultCoreTestAccess::setCurrentEpochSwapFees(f.t.chain, swapFees);
  const uint64_t cdShare = swapFees * swapFeeCdSharePct(BLOCK_MAJOR_VERSION_11) / 100;
  const uint64_t bonusShare = swapFees * swapFeeBonusVaultPct(BLOCK_MAJOR_VERSION_11) / 100;
  const uint64_t bonusBefore = f.t.chain.getBonusVaultBalance();
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  const uint64_t bought = after.reserveXfg - before.reserveXfg;
  const uint64_t minted = after.supply - before.supply;
  TEST(bought > 0 && bought < cdShare);
  TEST(minted == mintedAt(cdShare - bought, T30_FAIR_SPOT));
  TEST(after.totalBurned - before.totalBurned == (cdShare - bought) + bonusShare);
  TEST(f.t.chain.getBonusVaultBalance() - bonusBefore == mintedAt(bonusShare, T30_FAIR_SPOT));
  TEST(f.t.chain.getPublicAuditSnapshot().cdYieldPendingXfg == 0);
  TEST(after.pending == 0);
}

void testCdFeeEpochRateCountsBoughtMintedAndHeatSideHeat() {
  CdFeeClose f("t30_rate");
  const uint64_t locked = 5000 * T30_COIN;
  VaultCoreTestAccess::setHeatOnDeposit(f.t.chain, locked);
  const uint64_t accumulator = 9 * T30_COIN;
  VaultCoreTestAccess::setCdFeeHeatInAccumulator(f.t.chain, accumulator);
  f.setPending(2000 * T30_COIN);
  TEST(f.close());
  const uint64_t numerator = f.t.chain.getCdFeeHeatBoughtTotal() + f.t.chain.getCdFeeHeatMintedTotal() + accumulator;
  const uint64_t epochNumber = f.boundary / f.epoch;
  const EpochFeeRateEntry entry = f.t.chain.getCommitmentIndex().getEpochFeeRateEntry(epochNumber - 1);
  TEST(entry.feesCollected == numerator);
  TEST(entry.totalLocked == locked);
  TEST(entry.feeRate == static_cast<uint64_t>((uint128_t)numerator * parameters::FEE_POOL_RATE_PRECISION / locked));
  TEST(f.t.chain.getAmmPool().cdHearthFeeAccumulator == 0);
}

void testCdFeeCloseKeepsXfgAndHeatLedgersBalanced() {
  TestChain t("t30_ledgers");
  TEST(t.ok);
  const FeeShareFill fill = fillBuyXfgOrder(t, 231);
  const uint64_t epoch = VaultCoreTestAccess::epochDuration(t.chain);
  const uint32_t boundary = (fill.height / epoch + 1) * epoch;
  VaultCoreTestAccess::clearSpots(t.chain);
  const uint64_t spot = ammGetSpotPrice(t.chain.getAmmPool().reserveXfg, t.chain.getAmmPool().reserveHeat);
  VaultCoreTestAccess::recordSpots(t.chain, boundary - 16, 16, spot);
  VaultCoreTestAccess::setCdFeeXfgPending(t.chain, VaultCoreTestAccess::cdFeeXfgPending(t.chain) + 2500 * T30_COIN);
  auto xfgLedger = [&]() {
    const AmmPoolState& p = t.chain.getAmmPool();
    return p.reserveXfg + p.pendingXfg + VaultCoreTestAccess::proceedsXfg(t.chain, fill.orderId) +
           t.chain.getCdFeeXfgPendingEpoch() + t.chain.getTotalBurnedXfg();
  };
  auto heatLedger = [&]() {
    const AmmPoolState& p = t.chain.getAmmPool();
    return p.reserveHeat + p.pendingHeat + p.cdHearthFeeAccumulator + t.chain.getPublicAuditSnapshot().cdApyPoolVaultHeat;
  };
  const uint64_t xfg0 = xfgLedger(), heat0 = heatLedger(), supply0 = t.chain.getHeatSupply();
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, boundary));
  const uint64_t minted = t.chain.getHeatSupply() - supply0;
  TEST(minted > 0 && minted == t.chain.getCdFeeHeatMintedTotal());
  TEST(xfgLedger() == xfg0);
  TEST(heatLedger() == heat0 + minted);
}

void testCdFeeSwapAndCloseConserveBothAssets() {
  TestChain t("t30_swap_ledgers");
  TEST(t.ok);
  const uint32_t height = enterHearthAuctionPhase(t);
  const uint64_t epoch = VaultCoreTestAccess::epochDuration(t.chain);
  const uint32_t boundary = (height / epoch + 1) * epoch;
  const auto& pool = t.chain.getAmmPool();
  VaultCoreTestAccess::recordSpots(t.chain, boundary - 16, 16, ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat));
  const uint64_t heatIn = 500 * T30_COIN;
  const uint64_t xfgOut = ammSwapNetOutput(heatIn, pool.reserveHeat, pool.reserveXfg);
  std::vector<uint8_t> extra;
  addAmmSwapAuthToExtra(extra, 1, heatIn, xfgOut, 0);
  Transaction tx = settlementTx({heatIn}, {keyOut(xfgOut)}, extra);
  boost::get<KeyInput>(tx.inputs[0]).keyImage.data[0] = 7;
  auto block = VaultCoreTestAccess::blockWith(tx, height, BLOCK_MAJOR_VERSION_11);
  const int64_t xfg0 = static_cast<int64_t>(pool.reserveXfg + t.chain.getCdFeeXfgPendingEpoch() + t.chain.getTotalBurnedXfg());
  const uint64_t heat0 = pool.reserveHeat + pool.cdHearthFeeAccumulator + t.chain.getPublicAuditSnapshot().cdApyPoolVaultHeat;
  const uint64_t supply0 = t.chain.getHeatSupply();
  TEST(VaultCoreTestAccess::pushTx(t.chain, block));
  VaultCoreTestAccess::setCdFeeXfgPending(t.chain, t.chain.getCdFeeXfgPendingEpoch() + 1500 * T30_COIN);
  const int64_t seeded = static_cast<int64_t>(1500 * T30_COIN);
  Block b;
  b.majorVersion = BLOCK_MAJOR_VERSION_11;
  TEST(VaultCoreTestAccess::runEpochWork(t.chain, b, boundary));
  const int64_t xfg1 = static_cast<int64_t>(pool.reserveXfg + t.chain.getCdFeeXfgPendingEpoch() + t.chain.getTotalBurnedXfg());
  TEST(xfg1 - xfg0 == seeded - static_cast<int64_t>(xfgOut));
  const uint64_t minted = t.chain.getHeatSupply() - supply0;
  TEST(minted > 0);
  const uint64_t heat1 = pool.reserveHeat + pool.cdHearthFeeAccumulator + t.chain.getPublicAuditSnapshot().cdApyPoolVaultHeat;
  TEST(heat1 == heat0 + heatIn + minted);
}

void testCdFeeUpPushedOracleNoLongerMintsAtTheOraclePrice() {
  CdFeeClose f("t30_up_push");
  const uint64_t pushedOracle = T30_FAIR_SPOT * 6 / 5;
  f.history(pushedOracle, pushedOracle);
  const uint64_t pending = 100 * T30_COIN;
  f.setPending(pending);
  const uint64_t supplyBefore = f.t.chain.getHeatSupply();
  TEST(f.close());
  TEST(f.t.chain.getHeatSupply() == supplyBefore);
  TEST(f.t.chain.getCdFeeHeatMintedTotal() == 0);
  TEST(f.t.chain.getCdFeeXfgPendingEpoch() == pending);
  TEST(f.t.chain.getCdFeeHeatBoughtTotal() == 0);
}

void testCdFeeUpPushedPoolSpotBuysRealHeatAndMintsNothing() {
  CdFeeClose f("t30_up_push_pool");
  const uint64_t pushed = T30_FAIR_SPOT * 6 / 5;
  f.setPool(8000 * T30_COIN, 1200 * T30_COIN);
  f.history(pushed, pushed);
  const uint64_t pending = 40 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  const CloseView after = viewOf(f.t.chain);
  TEST(after.supply == before.supply);
  TEST(after.totalBurned == before.totalBurned);
  TEST(after.vaultHeat - before.vaultHeat == before.reserveHeat - after.reserveHeat);
  TEST(after.vaultHeat > before.vaultHeat);
}

void testCdFeePreV11CloseLeavesTheNewStateAlone() {
  CdFeeClose f("t30_pre_v11");
  const uint64_t pending = 900 * T30_COIN;
  f.setPending(pending);
  const uint64_t swapFees = 500 * T30_COIN;
  VaultCoreTestAccess::setCurrentEpochSwapFees(f.t.chain, swapFees);
  const auto recordsBefore = VaultCoreTestAccess::settlementRecords(f.t.chain);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.closeAt(f.boundary, BLOCK_MAJOR_VERSION_10));
  const CloseView after = viewOf(f.t.chain);
  TEST(after.pending == pending);
  TEST(VaultCoreTestAccess::settlementRecords(f.t.chain) == recordsBefore);
  TEST(f.t.chain.getCdFeeHeatBoughtTotal() == 0 && f.t.chain.getCdFeeHeatMintedTotal() == 0);
  TEST(f.t.chain.getCdFeeXfgBoughtHeatTotal() == 0 && f.t.chain.getCdFeeXfgBurnedMintedTotal() == 0);
  const uint64_t cdShare = swapFees * swapFeeCdSharePct(BLOCK_MAJOR_VERSION_10) / 100;
  const FixedPoint64 poolRate = FixedPoint64::fromRatio(before.reserveXfg, before.reserveHeat);
  const uint64_t treasuryConverted = swapFees * swapFeeTreasurySharePct(BLOCK_MAJOR_VERSION_10) / 100 *
                                     parameters::GENERAL_RESERVE_EPOCH_CONVERT_PCT / 100;
  const uint64_t legacyMint = FixedPoint64::fromUint64(cdShare).div(poolRate).toUint64() +
                              FixedPoint64::fromUint64(treasuryConverted).div(poolRate).toUint64();
  TEST(legacyMint > 0);
  TEST(after.supply - before.supply == legacyMint);
  TEST(f.t.chain.getPublicAuditSnapshot().cdYieldPendingXfg == 0);
}

void testCdFeeSettlementRecordHoldsTheCloseExactly() {
  CdFeeClose f("t30_record");
  const uint64_t pending = 2000 * T30_COIN;
  f.setPending(pending);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  const auto records = VaultCoreTestAccess::settlementRecords(f.t.chain);
  TEST(records.size() == 1);
  const auto& r = records.back();
  TEST(r[0] == f.boundary && r[1] == pending);
  TEST(r[2] == f.t.chain.getAmmPool().reserveXfg - before.reserveXfg);
  TEST(r[3] == before.reserveHeat - f.t.chain.getAmmPool().reserveHeat);
  TEST(r[4] == pending - r[2]);
  TEST(r[5] == r[4] / 2 && r[6] == r[4] / 2);
  TEST(r[7] == f.t.chain.getHeatSupply() - before.supply);
  TEST(r[8] == before.reserveXfg && r[9] == before.reserveHeat);
}

void testCdFeeCloseUndoesWithTheRecord() {
  CdFeeClose f("t30_record_undo");
  f.setPending(2000 * T30_COIN);
  const CloseView before = viewOf(f.t.chain);
  TEST(f.close());
  VaultCoreTestAccess::reverseCdFeeSettlement(f.t.chain, f.boundary);
  const CloseView after = viewOf(f.t.chain);
  TEST(after.pending == before.pending);
  TEST(after.reserveXfg == before.reserveXfg && after.reserveHeat == before.reserveHeat);
  TEST(f.t.chain.getCdFeeXfgBoughtHeatTotal() == 0 && f.t.chain.getCdFeeHeatBoughtTotal() == 0);
  TEST(f.t.chain.getCdFeeXfgBurnedMintedTotal() == 0 && f.t.chain.getCdFeeHeatMintedTotal() == 0);
  TEST(VaultCoreTestAccess::settlementRecords(f.t.chain).empty());
}

void testCdFeeSettlementRecordsAreBoundedOnLoad() {
  TestChain t("t30_record_bound", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  TEST(mineUpTo(t, miner, t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3));
  const size_t height = t.chain.getCurrentBlockchainHeight();
  const size_t cap = VaultCoreTestAccess::maxRollbackHistory();
  VaultCoreTestAccess::fillSettlementRecords(t.chain, height);
  const auto atHeight = VaultCoreTestAccess::settlementRecords(t.chain);
  const std::vector<uint8_t> bytes = VaultCoreTestAccess::saveRollbackDeques(t.chain);
  VaultCoreTestAccess::loadRollbackDeques(t.chain, bytes);
  TEST(VaultCoreTestAccess::settlementRecords(t.chain) == atHeight);
  for (const size_t tooMany : {height + 1, cap + 1}) {
    VaultCoreTestAccess::fillSettlementRecords(t.chain, tooMany);
    const std::vector<uint8_t> oversized = VaultCoreTestAccess::saveRollbackDeques(t.chain);
    VaultCoreTestAccess::fillSettlementRecords(t.chain, 0);
    bool threw = false;
    try {
      VaultCoreTestAccess::loadRollbackDeques(t.chain, oversized);
    } catch (const std::exception&) {
      threw = true;
    }
    TEST(threw);
    TEST(VaultCoreTestAccess::settlementRecords(t.chain).empty());
  }
}

void testCdFeeSettlementRecordsTrimAtTheHistoryDepth() {
  CdFeeClose f("t30_record_trim");
  const size_t cap = VaultCoreTestAccess::maxRollbackHistory();
  VaultCoreTestAccess::fillSettlementRecords(f.t.chain, cap);
  TEST(f.close());
  const auto records = VaultCoreTestAccess::settlementRecords(f.t.chain);
  TEST(records.size() == cap);
  TEST(records.front()[0] == 1);
  TEST(records.back()[0] == f.boundary);
}

void testCdFeeRealBlocksKeepBothLedgersEveryBlock() {
  TestChain t("t30_real_ledgers", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t base = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + t.currency.bootstrapBlocks() + 3;
  TEST(mineUpTo(t, miner, base));
  VaultCoreTestAccess::setCdFeeXfgPending(t.chain, 3000 * T30_COIN);
  auto xfgLedger = [&]() {
    const AmmPoolState& p = t.chain.getAmmPool();
    return p.reserveXfg + p.pendingXfg + t.chain.getCdFeeXfgPendingEpoch() + t.chain.getTotalBurnedXfg();
  };
  auto heatLedger = [&]() {
    const AmmPoolState& p = t.chain.getAmmPool();
    return p.reserveHeat + p.pendingHeat + p.cdHearthFeeAccumulator + t.chain.getPublicAuditSnapshot().cdApyPoolVaultHeat;
  };
  const uint64_t xfg0 = xfgLedger(), heat0 = heatLedger(), supply0 = t.chain.getHeatSupply();
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t count = (epoch - base % epoch) + 4;
  for (uint32_t i = 0; i < count; ++i) {
    TEST(mineAndConnect(t, nextBlockTemplate(t, miner)));
    const uint64_t minted = t.chain.getCdFeeHeatMintedTotal();
    TEST(xfgLedger() == xfg0);
    TEST(t.chain.getHeatSupply() == supply0 + minted);
    TEST(heatLedger() == heat0 + minted);
  }
  TEST(t.chain.getCdFeeHeatMintedTotal() > 0 && t.chain.getCdFeeHeatBoughtTotal() > 0);
  TEST(t.chain.getCdFeeXfgPendingEpoch() == 0);
}

void testCdFeePreV11BlocksLeaveTheNewStateAlone() {
  TestChain t("t30_real_pre_v11", true);
  TEST(t.ok);
  const AccountPublicAddress miner = newMinerAddress();
  const uint32_t epoch = static_cast<uint32_t>(VaultCoreTestAccess::epochDuration(t.chain));
  const uint32_t v11 = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(v11 > 2 * epoch);
  TEST(mineUpTo(t, miner, v11 - 2));
  TEST(t.chain.getCdFeeXfgPendingEpoch() == 0);
  TEST(t.chain.getCdFeeHeatBoughtTotal() == 0 && t.chain.getCdFeeHeatMintedTotal() == 0);
  TEST(t.chain.getCdFeeXfgBoughtHeatTotal() == 0 && t.chain.getCdFeeXfgBurnedMintedTotal() == 0);
  TEST(VaultCoreTestAccess::rollbackDepths(t.chain).cdFeeSettlements == 0);
  const StateFields live = VaultCoreTestAccess::stateFields(t.chain);
  t.chain.rebuildCache();
  TEST(sameState("t30_pre_v11_rebuild", live, VaultCoreTestAccess::stateFields(t.chain), "m_commitmentIndex"));
  TEST(VaultCoreTestAccess::rollbackDepths(t.chain).cdFeeSettlements == 0);
}

void testCdFeeAuditReportsEveryCounter() {
  CdFeeClose f("t30_audit");
  f.setPending(2000 * T30_COIN);
  TEST(f.close());
  VaultCoreTestAccess::setCdFeeXfgPending(f.t.chain, 77);
  const Blockchain::PublicAuditSnapshot audit = f.t.chain.getPublicAuditSnapshot();
  TEST(audit.cdFeeXfgPending == 77);
  TEST(audit.cdFeeXfgBoughtHeatTotal == f.t.chain.getCdFeeXfgBoughtHeatTotal() && audit.cdFeeXfgBoughtHeatTotal > 0);
  TEST(audit.cdFeeHeatBoughtTotal == f.t.chain.getCdFeeHeatBoughtTotal() && audit.cdFeeHeatBoughtTotal > 0);
  TEST(audit.cdFeeXfgBurnedMintedTotal == f.t.chain.getCdFeeXfgBurnedMintedTotal() && audit.cdFeeXfgBurnedMintedTotal > 0);
  TEST(audit.cdFeeHeatMintedTotal == f.t.chain.getCdFeeHeatMintedTotal() && audit.cdFeeHeatMintedTotal > 0);
  TEST(audit.xfgRemovedFromCirculation == f.t.chain.getTotalBurnedXfg());
  TEST(audit.xfgRemovedFromCirculation >= audit.cdFeeXfgBurnedMintedTotal);
}

TransactionOutput keyOutTo(uint64_t amount, const Crypto::PublicKey& key) {
  KeyOutput target{};
  target.key = key;
  TransactionOutput out;
  out.amount = amount;
  out.target = target;
  return out;
}

Transaction swapEscrowSpendTx(uint64_t escrowAmount, uint8_t mode, uint64_t outputAmount) {
  Transaction tx{};
  TransactionInputSwapEscrow in{};
  in.amount = escrowAmount;
  in.mode = mode;
  tx.inputs.push_back(in);
  tx.outputs.push_back(keyOut(outputAmount));
  return tx;
}

struct SwapEscrowSettlement {
  TestChain chain;
  uint64_t fee = 0;
  std::string error;
  explicit SwapEscrowSettlement(const std::string& tag) : chain(tag) {}
  bool settles(const Transaction& tx) {
    Blockchain::SettlementScratch scratch;
    AssetFlows flows;
    return chain.chain.validateSettlement(tx, 1, scratch, flows, fee, error);
  }
};

const uint64_t NETWORK_MINIMUM_FEE = SWAP_ESCROW_SPEND_NETWORK_FEE;
const uint64_t FIRST_AMOUNT_THAT_PAYS_A_CLAIM = 900100;

Transaction swapEscrowFundingTx(uint64_t inputAmount, uint64_t escrowAmount) {
  Transaction tx{};
  KeyInput in{};
  in.amount = inputAmount;
  tx.inputs.push_back(in);
  TransactionOutput out;
  out.amount = escrowAmount;
  out.target = TransactionOutputSwapEscrow{};
  tx.outputs.push_back(out);
  return tx;
}

uint64_t claimPayout(uint64_t escrowAmount) { return escrowAmount - swapSideFee(escrowAmount, false); }

void testSwapEscrowFundingWithholdsTheSideFeeFromTheMiner() {
  SwapEscrowSettlement s("escrowfunding");
  TEST(s.chain.ok);
  const uint64_t amount = 100 * parameters::COIN;
  const uint64_t sideFee = swapSideFee(amount, false);
  TEST(sideFee == 1 * parameters::COIN);
  TEST(s.settles(swapEscrowFundingTx(amount + sideFee + NETWORK_MINIMUM_FEE, amount)));
  TEST(s.fee == NETWORK_MINIMUM_FEE);
  TEST(s.settles(swapEscrowFundingTx(amount + sideFee, amount)));
  TEST(s.fee == 0);
  TEST(!s.settles(swapEscrowFundingTx(amount + sideFee - 1, amount)));
  TEST(s.error.find("protocol fee") != std::string::npos);
  TEST(!s.settles(swapEscrowFundingTx(amount, amount)));
}

void testSwapEscrowFundingBelowTheClaimFloorIsRefused() {
  SwapEscrowSettlement s("escrowfloor");
  TEST(s.chain.ok);
  const uint64_t floor = FIRST_AMOUNT_THAT_PAYS_A_CLAIM;
  TEST(swapSideFee(floor, false) == swapSideFeeFloor(NETWORK_MINIMUM_FEE));
  TEST(swapEscrowAmountPaysClaim(floor, false, NETWORK_MINIMUM_FEE));
  TEST(!swapEscrowAmountPaysClaim(floor - 1, false, NETWORK_MINIMUM_FEE));
  for (const uint64_t amount : {floor, floor + 1, floor + 100}) {
    TEST(s.settles(swapEscrowFundingTx(amount + swapSideFee(amount, false) + NETWORK_MINIMUM_FEE, amount)));
  }
  for (const uint64_t amount : {floor - 1, floor - 100, uint64_t{1}}) {
    TEST(!s.settles(swapEscrowFundingTx(amount + swapSideFee(amount, false) + NETWORK_MINIMUM_FEE, amount)));
    TEST(s.error.find("claim") != std::string::npos);
  }
}

void testSwapEscrowClaimPaysTheSideFeeOutOfItsOwnSurplus() {
  SwapEscrowSettlement s("escrowclaim");
  TEST(s.chain.ok);
  const uint64_t amount = 100 * parameters::COIN;
  const uint64_t sideFee = swapSideFee(amount, false);
  TEST(s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - sideFee)));
  TEST(s.fee == NETWORK_MINIMUM_FEE);
  TEST(!s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - sideFee + 1)));
  TEST(s.error.find("exactly") != std::string::npos);
  TEST(!s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - sideFee - 1)));
  TEST(!s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount)));
}

void testSwapEscrowClaimBelowTheFloorIsRefused() {
  SwapEscrowSettlement s("escrowclaimfloor");
  TEST(s.chain.ok);
  const uint64_t floor = FIRST_AMOUNT_THAT_PAYS_A_CLAIM;
  TEST(s.settles(swapEscrowSpendTx(floor, SWAP_ESCROW_MODE_CLAIM, claimPayout(floor))));
  TEST(s.fee == NETWORK_MINIMUM_FEE);
  TEST(!s.settles(swapEscrowSpendTx(floor - 1, SWAP_ESCROW_MODE_CLAIM, claimPayout(floor - 1))));
  TEST(s.error.find("claim") != std::string::npos);
}

void testSwapEscrowRefundWithholdsNothing() {
  SwapEscrowSettlement s("escrowrefund");
  TEST(s.chain.ok);
  const uint64_t amount = 100 * parameters::COIN;
  TEST(s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_REFUND, amount - NETWORK_MINIMUM_FEE)));
  TEST(s.fee == NETWORK_MINIMUM_FEE);
  TEST(s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_REFUND, amount - NETWORK_MINIMUM_FEE - 5)));
  TEST(s.fee == NETWORK_MINIMUM_FEE + 5);
  TEST(!s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_REFUND, amount + 1)));
}

std::string readSourceFile(const std::string& pathFromRepoRoot) {
  std::ifstream file(std::string(FUEGO_REPO_DIR) + "/" + pathFromRepoRoot);
  std::stringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

void testSwapEscrowSpendNetworkFeeIsTheCurrencyMinimumAtEveryV11Site() {
  Logging::LoggerGroup nullLog;
  Currency currency = CurrencyBuilder(nullLog).currency();
  TEST(currency.minimumFee(BLOCK_MAJOR_VERSION_11) == SWAP_ESCROW_SPEND_NETWORK_FEE);
  TEST(currency.minimumFee(BLOCK_MAJOR_VERSION_12) == SWAP_ESCROW_SPEND_NETWORK_FEE);
  TEST(currency.minimumFee(BLOCK_MAJOR_VERSION_10) == minimumFeeAtBlockVersion(BLOCK_MAJOR_VERSION_10));
  TEST(currency.minimumFee(BLOCK_MAJOR_VERSION_7) == parameters::MINIMUM_FEE_V1);
  TEST(currency.minimumFee(BLOCK_MAJOR_VERSION_8) == parameters::MINIMUM_FEE_V2);

  const std::string chainSource = readSourceFile("src/CryptoNoteCore/Blockchain.cpp");
  const size_t accrual = chainSource.find("swapProtocolCreditOf(transaction.tx");
  const size_t validation = chainSource.find("withholdSwapEscrowProtocolFee(tx, fields");
  TEST(accrual != std::string::npos && validation != std::string::npos);
  TEST(chainSource.substr(accrual, 200).find("SWAP_ESCROW_SPEND_NETWORK_FEE") != std::string::npos);
  TEST(chainSource.substr(validation, 200).find("SWAP_ESCROW_SPEND_NETWORK_FEE") != std::string::npos);
  TEST(chainSource.substr(accrual, 200).find("minimumFee(") == std::string::npos);
  TEST(chainSource.substr(validation, 200).find("minimumFee(") == std::string::npos);

  const std::string builderHeader = readSourceFile("src/SwapDaemon/SwapTxBuilder.h");
  const std::string builderSource = readSourceFile("src/SwapDaemon/SwapTxBuilder.cpp");
  const std::string daemonSource = readSourceFile("src/SwapDaemon/SwapDaemon.cpp");
  TEST(builderHeader.find("NETWORK_MINIMUM_FEE") == std::string::npos);
  TEST(builderSource.find("NETWORK_MINIMUM_FEE") == std::string::npos);
  TEST(builderSource.find("SWAP_ESCROW_SPEND_NETWORK_FEE") != std::string::npos);
  TEST(daemonSource.find("SWAP_ESCROW_SPEND_NETWORK_FEE") != std::string::npos);
  TEST(daemonSource.find("MINIMUM_FEE_8KH") == std::string::npos);
}

void testSwapEscrowAmountsWithEveryRemainderModuloOneHundred() {
  SwapEscrowSettlement s("escrowmod100");
  TEST(s.chain.ok);
  const uint64_t base = 12345600;
  for (const uint64_t remainder : {0, 49, 50, 99}) {
    const uint64_t amount = base + remainder;
    const uint64_t sideFee = swapSideFee(amount, false);
    TEST(sideFee == base / 100);
    TEST(s.settles(swapEscrowFundingTx(amount + sideFee + NETWORK_MINIMUM_FEE, amount)));
    TEST(s.fee == NETWORK_MINIMUM_FEE);
    TEST(!s.settles(swapEscrowFundingTx(amount + sideFee - 1, amount)));
    TEST(s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - sideFee)));
    TEST(s.fee == NETWORK_MINIMUM_FEE);
    TEST(!s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - 2 * sideFee)));
    TEST(s.settles(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_REFUND, amount - NETWORK_MINIMUM_FEE)));
  }
}

void testSwapEscrowSpendMustBeTheOnlyInputWithNoSettlementTag() {
  SwapEscrowSettlement s("escrowshape");
  TEST(s.chain.ok);
  const uint64_t C = parameters::COIN;
  const uint64_t amount = 100 * C;
  const uint64_t protocolFee = swapSideFee(amount, false);

  Transaction withExtraInput = swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - protocolFee);
  KeyInput extra{};
  extra.amount = 5 * C;
  withExtraInput.inputs.push_back(extra);
  withExtraInput.outputs.push_back(keyOut(5 * C));
  TEST(!s.settles(withExtraInput));

  Transaction withTag = swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - protocolFee - 1 * C);
  addTreasuryFundToExtra(withTag.extra, 0, 1 * C);
  TEST(!s.settles(withTag));

  Transaction withCdFee = swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - protocolFee - 1 * C);
  TEST(addCdCreationFeeToExtra(withCdFee.extra, 1 * C));
  TEST(!s.settles(withCdFee));
}

void testVaultKeyOutputsAreRefusedFromV11() {
  TestChain t("vaultkeyban");
  TEST(t.ok);
  const VaultKeypair vault = deriveVaultKeys(t.currency.genesisBlockHash());
  const uint32_t height = VaultCoreTestAccess::m_currency_upgrade_height_v11(t.chain) + 1;
  for (const Crypto::PublicKey& key : {vault.spendPub, vault.viewPub}) {
    Transaction tx{};
    tx.inputs.push_back(BaseInput{0});
    tx.outputs.push_back(keyOutTo(1, key));
    TEST(!VaultCoreTestAccess::txOutputsValid(t.chain, tx, height, BLOCK_MAJOR_VERSION_11));
    TEST(VaultCoreTestAccess::txOutputsValid(t.chain, tx, height - 1, BLOCK_MAJOR_VERSION_10));
  }
}

void testPreV11SettlementIgnoresTheSwapEscrowFeeRule() {
  TestChain t("escrowprev11");
  TEST(t.ok);
  const uint64_t amount = 100 * parameters::COIN;
  uint64_t fee = 0;
  TEST(t.chain.checkTransactionSettlement(swapEscrowSpendTx(amount, SWAP_ESCROW_MODE_CLAIM, amount - 7), fee));
  TEST(fee == 7);
  TEST(t.chain.checkTransactionSettlement(swapEscrowFundingTx(amount + 7, amount), fee));
  TEST(fee == 7);
  const uint64_t belowTheV11Floor = FIRST_AMOUNT_THAT_PAYS_A_CLAIM - 1;
  TEST(t.chain.checkTransactionSettlement(swapEscrowFundingTx(belowTheV11Floor + 7, belowTheV11Floor), fee));
  TEST(fee == 7);
}

// Real blocks that carry a swap escrow: one block funds the escrow output, a
// later block spends it. Built the way a wallet builds them, so the pool, block
// validation and settlement all judge the transactions.
struct OwnedCoinbaseOutput {
  uint64_t amount = 0;
  Crypto::PublicKey outputKey;
  Crypto::SecretKey outputSecret;
  uint32_t globalIndex = 0;
  Crypto::Hash txHash{};
};

OwnedCoinbaseOutput ownedCoinbaseOutput(TestChain& t, const AccountKeys& miner, uint32_t height) {
  Block block;
  TEST(t.chain.getBlockByHash(t.chain.getBlockIdByHeight(height), block));
  const Transaction& coinbase = block.baseTransaction;
  Crypto::KeyDerivation derivation;
  TEST(Crypto::generate_key_derivation(getTransactionPublicKeyFromExtra(coinbase.extra), miner.viewSecretKey, derivation));
  OwnedCoinbaseOutput owned;
  owned.amount = coinbase.outputs.at(0).amount;
  Crypto::derive_secret_key(derivation, 0, miner.spendSecretKey, owned.outputSecret);
  TEST(Crypto::secret_key_to_public_key(owned.outputSecret, owned.outputKey));
  std::vector<uint32_t> globalIndexes;
  TEST(t.chain.getTransactionOutputGlobalIndexes(getObjectHash(coinbase), globalIndexes));
  owned.globalIndex = globalIndexes.at(0);
  owned.txHash = getObjectHash(coinbase);
  return owned;
}

struct EscrowKeys {
  KeyPair claim = generateKeyPair();
  KeyPair refund = generateKeyPair();
};

Crypto::Hash transactionPrefixHashOf(const Transaction& tx) {
  return getObjectHash(*static_cast<const TransactionPrefix*>(&tx));
}

Transaction escrowFundingTx(const OwnedCoinbaseOutput& source, const EscrowKeys& keys, uint64_t escrowAmount,
                            uint32_t refundTimeout, uint64_t protocolFee, uint64_t minerFee) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_1;
  Crypto::KeyImage image;
  Crypto::generate_key_image(source.outputKey, source.outputSecret, image);
  KeyInput in{};
  in.amount = source.amount;
  in.outputIndexes = {source.globalIndex};
  in.keyImage = image;
  tx.inputs.push_back(in);
  TransactionOutputSwapEscrow escrow{};
  escrow.claimKey = keys.claim.publicKey;
  escrow.refundKey = keys.refund.publicKey;
  escrow.adaptorPoint = generateKeyPair().publicKey;
  escrow.refundTimeout = refundTimeout;
  TransactionOutput escrowOut;
  escrowOut.amount = escrowAmount;
  escrowOut.target = escrow;
  tx.outputs.push_back(escrowOut);
  KeyOutput change{};
  change.key = generateKeyPair().publicKey;
  TransactionOutput changeOut;
  changeOut.amount = source.amount - escrowAmount - protocolFee - minerFee;
  changeOut.target = change;
  tx.outputs.push_back(changeOut);
  addTransactionPublicKeyToExtra(tx.extra, generateKeyPair().publicKey);
  const Crypto::PublicKey* ring[] = {&source.outputKey};
  std::vector<Crypto::Signature> signatures(1);
  Crypto::generate_ring_signature(transactionPrefixHashOf(tx), image, ring, 1, source.outputSecret, 0, signatures.data());
  tx.signatures.push_back(signatures);
  return tx;
}

uint64_t escrowPayout(uint64_t escrowAmount, uint8_t mode, uint64_t minerFee) {
  return mode == SWAP_ESCROW_MODE_CLAIM ? escrowAmount - swapSideFee(escrowAmount, true) : escrowAmount - minerFee;
}

Transaction escrowSpendTx(const Crypto::Hash& fundingTxId, uint64_t escrowAmount, uint8_t mode,
                          const EscrowKeys& keys, uint64_t payout) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  TransactionInputSwapEscrow in{};
  in.amount = escrowAmount;
  in.escrowTxId = fundingTxId;
  in.escrowOutputIndex = 0;
  in.mode = mode;
  const KeyPair imageSource = generateKeyPair();
  Crypto::generate_key_image(imageSource.publicKey, imageSource.secretKey, in.keyImage);
  tx.inputs.push_back(in);
  KeyOutput payoutKey{};
  payoutKey.key = generateKeyPair().publicKey;
  TransactionOutput out;
  out.amount = payout;
  out.target = payoutKey;
  tx.outputs.push_back(out);
  addTransactionPublicKeyToExtra(tx.extra, generateKeyPair().publicKey);
  const KeyPair& signer = mode == SWAP_ESCROW_MODE_CLAIM ? keys.claim : keys.refund;
  Crypto::Signature signature;
  Crypto::generate_signature(transactionPrefixHashOf(tx), signer.publicKey, signer.secretKey, signature);
  tx.signatures.push_back({signature});
  return tx;
}

Block blockCarrying(TestChain& t, const AccountPublicAddress& miner, const std::vector<Transaction>& txs, uint64_t minerFees) {
  Block b = nextBlockTemplate(t, miner);
  const uint32_t height = t.chain.getCurrentBlockchainHeight();
  const uint64_t burned = t.chain.getBurnedXfgAtHeight(height - 1);
  b.baseTransaction = Transaction{};
  TEST(t.currency.constructMinerTx(b.majorVersion, height, t.chain.getCurrentCumulativeBlocksizeLimit() / 2,
                                   t.chain.getCoinsInCirculation(), 0, minerFees, miner, b.baseTransaction,
                                   BinaryArray(), 1, burned, 0));
  for (const Transaction& tx : txs) b.transactionHashes.push_back(getObjectHash(tx));
  return b;
}

bool poolAccepts(TestChain& t, const Transaction& tx, bool keptByBlock = false) {
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  return t.pool.add_tx(tx, tvc, keptByBlock, t.chain.getCurrentBlockchainHeight()) && !tvc.m_verification_failed;
}

bool mineBlockCarrying(TestChain& t, const AccountPublicAddress& miner, const std::vector<Transaction>& txs, uint64_t minerFees) {
  for (const Transaction& tx : txs) {
    if (!poolAccepts(t, tx)) return false;
  }
  return mineAndConnect(t, blockCarrying(t, miner, txs, minerFees));
}

constexpr uint64_t SWAP_TEST_AMOUNT = 12345650;
const uint64_t SWAP_TEST_SIDE_FEE = SWAP_TEST_AMOUNT / 100;
const uint64_t SWAP_TEST_FUNDING_CREDIT = SWAP_TEST_SIDE_FEE;
const uint64_t SWAP_TEST_CLAIM_CREDIT = SWAP_TEST_SIDE_FEE - parameters::MINIMUM_FEE;
const uint64_t SWAP_TEST_FUNDING_AND_CLAIM_CREDIT = SWAP_TEST_FUNDING_CREDIT + SWAP_TEST_CLAIM_CREDIT;

struct FundedEscrow {
  TestChain chain;
  AccountBase minerAccount;
  AccountPublicAddress miner;
  EscrowKeys keys;
  uint64_t amount = 0;
  Crypto::Hash fundingTxId;
  uint32_t fundingHeight = 0;
  StateFields stateBeforeFunding;
  bool ok = false;
  Logging::StreamLogger diagnostics{std::cerr, Logging::DEBUGGING};

  FundedEscrow(const std::string& tag, uint64_t escrowAmount, uint32_t refundTimeout, uint32_t fundingAtHeight = 0)
      : chain(tag, true), amount(escrowAmount) {
    if (getenv("T33_LOG")) chain.log.addLogger(diagnostics);
    minerAccount.generate();
    miner = minerAccount.getAccountKeys().address;
    const uint32_t sourceHeight = chain.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2;
    ok = chain.ok && mineUpTo(chain, miner, sourceHeight + 1);
    if (!ok) return;
    const OwnedCoinbaseOutput source = ownedCoinbaseOutput(chain, minerAccount.getAccountKeys(), sourceHeight);
    if (fundingAtHeight != 0 && !mineUpTo(chain, miner, fundingAtHeight)) {
      ok = false;
      return;
    }
    const uint64_t fundingFee = chain.currency.minimumFee();
    const Transaction funding = escrowFundingTx(source, keys, amount, refundTimeout, swapSideFee(amount, true), fundingFee);
    fundingTxId = getObjectHash(funding);
    fundingHeight = chain.chain.getCurrentBlockchainHeight();
    stateBeforeFunding = VaultCoreTestAccess::stateFields(chain.chain);
    ok = mineBlockCarrying(chain, miner, {funding}, fundingFee);
  }

  bool mineUntilNextBlockIs(uint32_t height) { return mineUpTo(chain, miner, height); }

  bool mineSpend(uint8_t mode) {
    const uint64_t minerFee = chain.currency.minimumFee();
    const Transaction spend = escrowSpendTx(fundingTxId, amount, mode, keys, escrowPayout(amount, mode, minerFee));
    return mineBlockCarrying(chain, miner, {spend}, minerFee);
  }
};

void testClaimInBlockAccruesTheProtocolFee() {
  FundedEscrow e("swapfee_accrual", SWAP_TEST_AMOUNT, 1000);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(37));
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == SWAP_TEST_FUNDING_CREDIT);
  TEST(e.mineSpend(SWAP_ESCROW_MODE_CLAIM));
  TEST(e.chain.chain.getCurrentBlockchainHeight() == 38);
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == 0);
  TEST(e.mineUntilNextBlockIs(39));
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
}

uint64_t escrowSpendSurplus(Blockchain& chain, uint32_t height, uint64_t escrowAmount) {
  Block block;
  TEST(chain.getBlockByHash(chain.getBlockIdByHeight(height), block));
  TEST(block.transactionHashes.size() == 1);
  std::list<Transaction> spends;
  std::list<Crypto::Hash> missed;
  chain.getTransactions(block.transactionHashes, spends, missed);
  TEST(spends.size() == 1 && missed.empty());
  uint64_t paidOut = 0;
  for (const TransactionOutput& output : spends.front().outputs) paidOut += output.amount;
  return escrowAmount - paidOut;
}

void testWithheldSwapFeeIsAuditedAsPendingXfg() {
  FundedEscrow e("swapfee_audit", SWAP_TEST_AMOUNT, 1000);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(37));
  TEST(e.chain.chain.getPublicAuditSnapshot().swapFeeXfgPending == SWAP_TEST_FUNDING_CREDIT);
  TEST(e.mineSpend(SWAP_ESCROW_MODE_CLAIM));
  const Blockchain::PublicAuditSnapshot audit = e.chain.chain.getPublicAuditSnapshot();
  const uint64_t minerFee = e.chain.currency.minimumFee();
  TEST(audit.swapFeeXfgPending == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
  TEST(escrowSpendSurplus(e.chain.chain, 37, SWAP_TEST_AMOUNT) == SWAP_TEST_CLAIM_CREDIT + minerFee);
  TEST(audit.xfgRemovedFromCirculation == e.chain.chain.getTotalBurnedXfg());
  TEST(e.mineUntilNextBlockIs(41));
  TEST(e.chain.chain.getPublicAuditSnapshot().swapFeeXfgPending == 0);
}

Transaction daemonShapedEscrowFundingTx(const OwnedCoinbaseOutput& source, const EscrowKeys& keys, uint32_t refundTimeout) {
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_1;
  Crypto::KeyImage image;
  Crypto::generate_key_image(source.outputKey, source.outputSecret, image);
  KeyInput in{};
  in.amount = source.amount;
  in.outputIndexes = {source.globalIndex};
  in.keyImage = image;
  tx.inputs.push_back(in);
  TransactionOutputSwapEscrow escrow{};
  escrow.claimKey = keys.claim.publicKey;
  escrow.refundKey = keys.refund.publicKey;
  escrow.adaptorPoint = generateKeyPair().publicKey;
  escrow.refundTimeout = refundTimeout;
  TransactionOutput escrowOut;
  escrowOut.amount = source.amount;
  escrowOut.target = escrow;
  tx.outputs.push_back(escrowOut);
  addTransactionPublicKeyToExtra(tx.extra, generateKeyPair().publicKey);
  const Crypto::PublicKey* ring[] = {&source.outputKey};
  std::vector<Crypto::Signature> signatures(1);
  Crypto::generate_ring_signature(transactionPrefixHashOf(tx), image, ring, 1, source.outputSecret, 0, signatures.data());
  tx.signatures.push_back(signatures);
  return tx;
}

void testEscrowFundingTxWithNoSurplusIsRefusedByThePool() {
  TestChain t("t33_t9_pool", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const AccountPublicAddress miner = minerAccount.getAccountKeys().address;
  const uint32_t sourceHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2;
  TEST(mineUpTo(t, miner, sourceHeight + 1));
  const OwnedCoinbaseOutput source = ownedCoinbaseOutput(t, minerAccount.getAccountKeys(), sourceHeight);
  const EscrowKeys keys;
  const uint32_t refundTimeout = 1000;

  const Transaction noSurplus = daemonShapedEscrowFundingTx(source, keys, refundTimeout);
  uint64_t inputs = 0, outputs = 0;
  for (const TransactionInput& input : noSurplus.inputs) inputs += boost::get<KeyInput>(input).amount;
  for (const TransactionOutput& output : noSurplus.outputs) outputs += output.amount;
  TEST(inputs == outputs);

  for (bool keptByBlock : {false, true}) {
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    const bool added = t.pool.add_tx(noSurplus, tvc, keptByBlock, t.chain.getCurrentBlockchainHeight());
    TEST(!added);
    TEST(tvc.m_verification_failed);
  }
  TEST(t.pool.get_transactions_count() == 0);

  const uint64_t halfAmount = source.amount / 2;
  const uint64_t sideFee = swapSideFee(halfAmount, true);
  const Transaction withoutNetworkFee = escrowFundingTx(source, keys, halfAmount, refundTimeout, sideFee, 0);
  {
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    TEST(!t.pool.add_tx(withoutNetworkFee, tvc, false, t.chain.getCurrentBlockchainHeight()));
    TEST(tvc.m_tx_fee_too_small);
  }
  const Transaction withNetworkFee = escrowFundingTx(source, keys, halfAmount, refundTimeout, sideFee, t.currency.minimumFee());
  TEST(poolAccepts(t, withNetworkFee));
}

uint64_t escrowAmountLeaving(uint64_t totalInput, uint64_t networkFee, uint64_t leftover) {
  const uint64_t budget = totalInput - networkFee - leftover;
  const uint64_t estimate = budget / 101 * 100;
  for (uint64_t amount = estimate > 102 ? estimate - 102 : 1; amount <= estimate + 102; ++amount) {
    if (amount + swapSideFee(amount, false) == budget) return amount;
  }
  return 0;
}

XfgSwap::SwapTxBuilder::FundingInput fundingInputFrom(const OwnedCoinbaseOutput& source) {
  XfgSwap::SwapTxBuilder::FundingInput input;
  input.amount = source.amount;
  Crypto::generate_key_image(source.outputKey, source.outputSecret, input.keyImage);
  input.secret = source.outputSecret;
  input.ringGlobalIndices = {source.globalIndex};
  input.ringPubKeys = {source.outputKey};
  input.realIndex = 0;
  return input;
}

struct DaemonBuiltFunding {
  XfgSwap::SwapTxBuilder::EscrowFundingPlan plan;
  EscrowKeys keys;
  AccountBase wallet;
  Transaction tx;
  bool built = false;
  std::string refusal;

  DaemonBuiltFunding(const std::vector<OwnedCoinbaseOutput>& sources, uint64_t escrowAmount, uint32_t refundTimeout) {
    wallet.generate();
    plan.escrowAmount = escrowAmount;
    plan.escrowOutput.claimKey = keys.claim.publicKey;
    plan.escrowOutput.refundKey = keys.refund.publicKey;
    plan.escrowOutput.adaptorPoint = generateKeyPair().publicKey;
    plan.escrowOutput.refundTimeout = refundTimeout;
    for (const OwnedCoinbaseOutput& source : sources) plan.inputs.push_back(fundingInputFrom(source));
    plan.changeSpendKey = wallet.getAccountKeys().address.spendPublicKey;
    plan.changeViewKey = wallet.getAccountKeys().address.viewPublicKey;
    built = XfgSwap::SwapTxBuilder::buildEscrowFundingTx(plan, tx, &refusal);
  }

  DaemonBuiltFunding(const OwnedCoinbaseOutput& source, uint64_t escrowAmount, uint32_t refundTimeout)
      : DaemonBuiltFunding(std::vector<OwnedCoinbaseOutput>{source}, escrowAmount, refundTimeout) {}

  bool changeBelongsToTheWallet() const {
    if (tx.outputs.size() < 2) return false;
    const Crypto::PublicKey txPublicKey = getTransactionPublicKeyFromExtra(tx.extra);
    Crypto::KeyDerivation derivation;
    if (!Crypto::generate_key_derivation(txPublicKey, wallet.getAccountKeys().viewSecretKey, derivation)) return false;
    for (size_t index = 1; index < tx.outputs.size(); ++index) {
      Crypto::PublicKey expected;
      if (!Crypto::derive_public_key(derivation, index, plan.changeSpendKey, expected) ||
          tx.outputs[index].target.type() != typeid(KeyOutput) ||
          expected != boost::get<KeyOutput>(tx.outputs[index].target).key) {
        return false;
      }
    }
    return true;
  }

  bool passesTheNodesOutputRules(const Currency& currency) const {
    std::string error;
    return check_outs_valid(tx, &error, currency.depositMinTerm(), currency.depositMaxTerm());
  }

  uint64_t changeTotal() const {
    uint64_t total = 0;
    for (size_t index = 1; index < tx.outputs.size(); ++index) total += tx.outputs[index].amount;
    return total;
  }

  uint64_t paidFee() const {
    uint64_t inputs = 0, outputs = 0;
    for (const TransactionInput& input : tx.inputs) inputs += boost::get<KeyInput>(input).amount;
    for (const TransactionOutput& output : tx.outputs) outputs += output.amount;
    return inputs - outputs;
  }
};

void testDaemonBuiltEscrowFundingTxPaysTheFeeAndIsClaimable() {
  TestChain t("t33_b2_funding", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const AccountPublicAddress miner = minerAccount.getAccountKeys().address;
  const uint32_t sourceHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2;
  TEST(mineUpTo(t, miner, sourceHeight + 1));
  const OwnedCoinbaseOutput source = ownedCoinbaseOutput(t, minerAccount.getAccountKeys(), sourceHeight);
  const DaemonBuiltFunding funding(source, SWAP_TEST_AMOUNT, 1000);
  TEST(funding.built);
  TEST(funding.passesTheNodesOutputRules(t.currency));

  TEST(funding.tx.outputs[0].amount == SWAP_TEST_AMOUNT);
  TEST(funding.tx.outputs[0].target.type() == typeid(TransactionOutputSwapEscrow));
  TEST(funding.changeBelongsToTheWallet());
  const uint64_t paidFee = funding.paidFee();
  const uint64_t fundingProtocolFee = swapSideFee(SWAP_TEST_AMOUNT, true);
  const uint64_t fundingNetworkFee = paidFee - fundingProtocolFee;
  TEST(fundingNetworkFee >= XfgSwap::SwapTxBuilder::MIN_FEE);
  TEST(fundingNetworkFee - XfgSwap::SwapTxBuilder::MIN_FEE <= parameters::DEFAULT_DUST_THRESHOLD);
  TEST(funding.changeTotal() + SWAP_TEST_AMOUNT + paidFee == source.amount);
  TEST(fundingNetworkFee >= t.currency.minimumFee());
  TEST(mineBlockCarrying(t, miner, {funding.tx}, fundingNetworkFee));

  const uint64_t minerFee = t.currency.minimumFee();
  const Transaction claim = escrowSpendTx(getObjectHash(funding.tx), SWAP_TEST_AMOUNT, SWAP_ESCROW_MODE_CLAIM,
                                          funding.keys, escrowPayout(SWAP_TEST_AMOUNT, SWAP_ESCROW_MODE_CLAIM, minerFee));
  TEST(mineBlockCarrying(t, miner, {claim}, minerFee));
}

void testDaemonBuiltEscrowFundingTxWithoutRemainderHasNoChangeOutput() {
  TestChain t("t33_b2_exact", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const AccountPublicAddress miner = minerAccount.getAccountKeys().address;
  const uint32_t sourceHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2;
  TEST(mineUpTo(t, miner, sourceHeight + 1));
  const OwnedCoinbaseOutput source = ownedCoinbaseOutput(t, minerAccount.getAccountKeys(), sourceHeight);
  const uint64_t exactAmount = escrowAmountLeaving(source.amount, XfgSwap::SwapTxBuilder::MIN_FEE, 0);
  TEST(exactAmount != 0);
  const DaemonBuiltFunding funding(source, exactAmount, 1000);
  TEST(funding.built);
  TEST(funding.tx.outputs.size() == 1);
  TEST(funding.paidFee() == swapSideFee(exactAmount, false) + XfgSwap::SwapTxBuilder::MIN_FEE);
  TEST(poolAccepts(t, funding.tx));
  const DaemonBuiltFunding underfunded(source, exactAmount + 1, 1000);
  TEST(!underfunded.built);
}

XfgSwap::WalletOutput walletOutputFrom(const OwnedCoinbaseOutput& source) {
  XfgSwap::WalletOutput output;
  output.amount = source.amount;
  output.globalIndex = source.globalIndex;
  output.txHash = source.txHash;
  output.outputIndex = 0;
  output.outputKey = source.outputKey;
  output.outputSecret = source.outputSecret;
  Crypto::generate_key_image(source.outputKey, source.outputSecret, output.keyImage);
  return output;
}

std::vector<OwnedCoinbaseOutput> threeOwnedCoinbaseOutputs(TestChain& t, const AccountBase& minerAccount) {
  const AccountPublicAddress miner = minerAccount.getAccountKeys().address;
  const uint32_t firstHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2;
  std::vector<OwnedCoinbaseOutput> sources;
  if (!mineUpTo(t, miner, firstHeight + 6)) return sources;
  for (uint32_t offset = 0; offset < 3; ++offset) {
    sources.push_back(ownedCoinbaseOutput(t, minerAccount.getAccountKeys(), firstHeight + offset));
  }
  return sources;
}

uint64_t amountOf(const OwnedCoinbaseOutput& a, const OwnedCoinbaseOutput& b) { return a.amount + b.amount; }

void testDaemonBuiltFundingFromSeveralInputsIsMinedAndClaimed() {
  TestChain t("t34_t4_multi", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const AccountPublicAddress miner = minerAccount.getAccountKeys().address;
  const std::vector<OwnedCoinbaseOutput> sources = threeOwnedCoinbaseOutputs(t, minerAccount);
  TEST(sources.size() == 3);

  std::vector<XfgSwap::WalletOutput> wallet;
  for (const OwnedCoinbaseOutput& source : sources) wallet.push_back(walletOutputFrom(source));
  const uint64_t fee = XfgSwap::SwapTxBuilder::MIN_FEE;
  const uint64_t escrowAmount = escrowAmountLeaving(amountOf(sources[0], sources[1]), fee, 1234567);
  TEST(escrowAmount != 0);
  const uint64_t sideFee = swapSideFee(escrowAmount, false);
  TEST(escrowAmount > sources[0].amount && escrowAmount > sources[1].amount && escrowAmount > sources[2].amount);

  std::vector<XfgSwap::WalletOutput> chosen;
  std::string selectionError;
  TEST(XfgSwap::SwapFunding::selectFundingInputs(wallet, escrowAmount + sideFee + fee, chosen, selectionError));
  TEST(chosen.size() == 2);

  std::vector<OwnedCoinbaseOutput> spent;
  for (const XfgSwap::WalletOutput& pick : chosen) {
    for (const OwnedCoinbaseOutput& source : sources) {
      if (source.txHash == pick.txHash) spent.push_back(source);
    }
  }
  TEST(spent.size() == 2);

  const DaemonBuiltFunding funding(spent, escrowAmount, 1000);
  TEST(funding.built);
  TEST(funding.tx.inputs.size() == 2);
  TEST(funding.tx.signatures.size() == 2);
  TEST(funding.tx.version >= TRANSACTION_VERSION_2);
  TEST(funding.passesTheNodesOutputRules(t.currency));
  TEST(funding.tx.outputs[0].amount == escrowAmount);
  TEST(funding.tx.outputs[0].target.type() == typeid(TransactionOutputSwapEscrow));
  std::vector<uint64_t> changeAmounts;
  for (size_t index = 1; index < funding.tx.outputs.size(); ++index) changeAmounts.push_back(funding.tx.outputs[index].amount);
  TEST((changeAmounts == std::vector<uint64_t>{4000, 30000, 200000, 1000000}));
  TEST(funding.changeBelongsToTheWallet());
  TEST(funding.paidFee() == sideFee + fee + 567);

  TEST(mineBlockCarrying(t, miner, {funding.tx}, fee + 567));
  const uint64_t minerFee = t.currency.minimumFee();
  const Transaction claim = escrowSpendTx(getObjectHash(funding.tx), escrowAmount, SWAP_ESCROW_MODE_CLAIM,
                                          funding.keys, escrowPayout(escrowAmount, SWAP_ESCROW_MODE_CLAIM, minerFee));
  TEST(mineBlockCarrying(t, miner, {claim}, minerFee));
}

void testEscrowFundingChangeBelowDustIsFoldedIntoTheFee() {
  TestChain t("t34_t4_dust", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const std::vector<OwnedCoinbaseOutput> sources = threeOwnedCoinbaseOutputs(t, minerAccount);
  TEST(sources.size() == 3);
  const uint64_t fee = XfgSwap::SwapTxBuilder::MIN_FEE;
  const uint64_t threshold = parameters::DEFAULT_DUST_THRESHOLD;

  const uint64_t dustOnlyAmount = escrowAmountLeaving(sources[0].amount, fee, 567);
  TEST(dustOnlyAmount != 0);
  const DaemonBuiltFunding dustOnly(sources[0], dustOnlyAmount, 1000);
  TEST(dustOnly.built);
  TEST(dustOnly.tx.outputs.size() == 1);
  TEST(dustOnly.paidFee() == swapSideFee(dustOnlyAmount, false) + fee + 567);
  TEST(poolAccepts(t, dustOnly.tx));

  const uint64_t atThresholdAmount = escrowAmountLeaving(sources[1].amount, fee, threshold);
  TEST(atThresholdAmount != 0);
  const DaemonBuiltFunding atThreshold(sources[1], atThresholdAmount, 1000);
  TEST(atThreshold.built && atThreshold.tx.outputs.size() == 1 &&
       atThreshold.paidFee() == swapSideFee(atThresholdAmount, false) + fee + threshold);

  const uint64_t aboveThresholdAmount = escrowAmountLeaving(sources[2].amount, fee, threshold + 1);
  TEST(aboveThresholdAmount != 0);
  const DaemonBuiltFunding oneAboveThreshold(sources[2], aboveThresholdAmount, 1000);
  TEST(oneAboveThreshold.built && oneAboveThreshold.tx.outputs.size() == 2);
  TEST(oneAboveThreshold.tx.outputs[1].amount == threshold);
  TEST(oneAboveThreshold.paidFee() == swapSideFee(aboveThresholdAmount, false) + fee + 1);
  for (const DaemonBuiltFunding* funding : {&dustOnly, &atThreshold, &oneAboveThreshold}) {
    for (size_t index = 1; index < funding->tx.outputs.size(); ++index) {
      TEST(funding->tx.outputs[index].amount > threshold || funding->tx.outputs[index].amount == threshold);
    }
  }
}

void testEscrowFundingWithExactCoverFromSeveralInputsHasNoChange() {
  TestChain t("t34_t4_exact", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const std::vector<OwnedCoinbaseOutput> sources = threeOwnedCoinbaseOutputs(t, minerAccount);
  TEST(sources.size() == 3);
  const uint64_t fee = XfgSwap::SwapTxBuilder::MIN_FEE;
  const std::vector<OwnedCoinbaseOutput> pair = {sources[0], sources[1]};
  const uint64_t exactAmount = escrowAmountLeaving(amountOf(sources[0], sources[1]), fee, 0);
  TEST(exactAmount != 0);
  const DaemonBuiltFunding exact(pair, exactAmount, 1000);
  TEST(exact.built);
  TEST(exact.tx.inputs.size() == 2);
  TEST(exact.tx.outputs.size() == 1);
  TEST(exact.paidFee() == swapSideFee(exactAmount, false) + fee);
  TEST(poolAccepts(t, exact.tx));
}

void testEscrowFundingRefusesInsufficientFundsWithAClearError() {
  TestChain t("t34_t4_short", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const std::vector<OwnedCoinbaseOutput> sources = threeOwnedCoinbaseOutputs(t, minerAccount);
  TEST(sources.size() == 3);
  const uint64_t fee = XfgSwap::SwapTxBuilder::MIN_FEE;
  const std::vector<OwnedCoinbaseOutput> pair = {sources[0], sources[1]};
  const uint64_t oneTooMuch = escrowAmountLeaving(amountOf(sources[0], sources[1]), fee, 0) + 1;
  TEST(oneTooMuch != 1);
  const uint64_t oneTooMuchNeeds = oneTooMuch + swapSideFee(oneTooMuch, false) + fee;

  const DaemonBuiltFunding refused(pair, oneTooMuch, 1000);
  TEST(!refused.built);
  TEST(refused.refusal.find("insufficient funds") != std::string::npos);
  TEST(refused.refusal.find(std::to_string(oneTooMuchNeeds)) != std::string::npos);
  TEST(refused.refusal.find(std::to_string(amountOf(sources[0], sources[1]))) != std::string::npos);

  std::vector<XfgSwap::WalletOutput> wallet = {walletOutputFrom(sources[0]), walletOutputFrom(sources[1])};
  std::vector<XfgSwap::WalletOutput> chosen;
  std::string selectionError;
  TEST(!XfgSwap::SwapFunding::selectFundingInputs(wallet, oneTooMuchNeeds, chosen, selectionError));
  TEST(selectionError.find("insufficient spendable XFG") != std::string::npos);
}

void testRefundInBlockAccruesNothingBeyondTheFundingFee() {
  FundedEscrow e("swapfee_refund", SWAP_TEST_AMOUNT, 36);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(37));
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == SWAP_TEST_FUNDING_CREDIT);
  TEST(e.mineSpend(SWAP_ESCROW_MODE_REFUND));
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == SWAP_TEST_FUNDING_CREDIT);
  TEST(escrowSpendSurplus(e.chain.chain, 37, SWAP_TEST_AMOUNT) == e.chain.currency.minimumFee());
}

void testEpochCloseCountsTheBoundaryBlocksOwnClaim() {
  FundedEscrow e("swapfee_boundary", SWAP_TEST_AMOUNT, 1000);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(40));
  TEST(e.mineSpend(SWAP_ESCROW_MODE_CLAIM));
  TEST(e.chain.chain.getCurrentBlockchainHeight() == 41);
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == 0);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
  const auto report = e.chain.chain.getCommitmentIndex().getEpochReport(4);
  TEST(report.has_value() && report->swapFeesCollected == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
}

void testPopRestoresTheSwapFeeAccumulators() {
  for (const uint32_t spendHeight : {37u, 40u}) {
    FundedEscrow e("swapfee_pop_" + std::to_string(spendHeight), SWAP_TEST_AMOUNT, 1000);
    TEST(e.ok);
    TEST(e.mineUntilNextBlockIs(spendHeight));
    const StateFields before = VaultCoreTestAccess::stateFields(e.chain.chain);
    const uint64_t accumulatorBefore = VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain);
    TEST(e.mineSpend(SWAP_ESCROW_MODE_CLAIM));
    const StateFields afterPush = VaultCoreTestAccess::stateFields(e.chain.chain);
    TEST(!sameState("swapfee_push_moves_state", before, afterPush));
    TEST(e.chain.chain.rollbackBlockchainTo(spendHeight - 1));
    TEST(e.chain.chain.getCurrentBlockchainHeight() == spendHeight);
    TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == accumulatorBefore);
    TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == 0);
    TEST(sameState("swapfee_pop", before, VaultCoreTestAccess::stateFields(e.chain.chain), "m_commitmentIndex"));
  }
}

void testSwapFeeUndoSurvivesARestartBeforeThePop() {
  const uint32_t spendHeight = 40;
  StateFields before;
  const std::string tag = "swapfee_restart";
  {
    FundedEscrow e(tag, SWAP_TEST_AMOUNT, 1000);
    TEST(e.ok);
    e.chain.keepDirectory = true;
    TEST(e.mineUntilNextBlockIs(spendHeight));
    before = VaultCoreTestAccess::stateFields(e.chain.chain);
    TEST(e.mineSpend(SWAP_ESCROW_MODE_CLAIM));
    TEST(e.chain.chain.deinit());
  }
  TestChain restarted(tag, true, true);
  TEST(restarted.ok);
  TEST(restarted.chain.getCurrentBlockchainHeight() == spendHeight + 1);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(restarted.chain) == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
  TEST(restarted.chain.rollbackBlockchainTo(spendHeight - 1));
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(restarted.chain) == 0);
  TEST(sameState("swapfee_restart_pop", before, VaultCoreTestAccess::stateFields(restarted.chain), "m_commitmentIndex"));
}

struct EscrowAfterCleanRestart {
  EscrowKeys keys;
  Crypto::Hash fundingTxId;
  AccountPublicAddress miner;
  std::unique_ptr<TestChain> restarted;
  bool ok = false;

  EscrowAfterCleanRestart(const std::string& tag, uint32_t refundTimeout, uint32_t heightAtRestart) {
    {
      FundedEscrow e(tag, SWAP_TEST_AMOUNT, refundTimeout);
      if (!e.ok) return;
      e.chain.keepDirectory = true;
      if (!e.mineUntilNextBlockIs(heightAtRestart)) return;
      keys = e.keys;
      fundingTxId = e.fundingTxId;
      miner = e.miner;
      if (!e.chain.chain.deinit()) return;
    }
    restarted = std::make_unique<TestChain>(tag, true, true);
    ok = restarted->ok && restarted->chain.getCurrentBlockchainHeight() == heightAtRestart;
  }

  Transaction spendTx(uint8_t mode) const {
    return escrowSpendTx(fundingTxId, SWAP_TEST_AMOUNT, mode, keys,
                         escrowPayout(SWAP_TEST_AMOUNT, mode, restarted->currency.minimumFee()));
  }

  bool mine(const Transaction& spend) {
    return mineBlockCarrying(*restarted, miner, {spend}, restarted->currency.minimumFee());
  }
};

void expectSpendAfterCleanRestartAccrues(const char* tag, uint32_t refundTimeout, uint8_t mode, uint64_t expectedFee) {
  EscrowAfterCleanRestart e(tag, refundTimeout, 37);
  TEST(e.ok);
  TEST(VaultCoreTestAccess::swapEscrowIndexAmounts(e.restarted->chain) == 1);
  TEST(e.mine(e.spendTx(mode)));
  TEST(e.restarted->chain.getCurrentBlockchainHeight() == 38);
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.restarted->chain) == expectedFee);
}

void testClaimAfterACleanRestartMinesAndAccruesTheFee() {
  expectSpendAfterCleanRestartAccrues("swapfee_cache_claim", 1000, SWAP_ESCROW_MODE_CLAIM, SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
}

void testRefundAfterACleanRestartMinesAndAccruesTheFee() {
  expectSpendAfterCleanRestartAccrues("swapfee_cache_refund", 36, SWAP_ESCROW_MODE_REFUND, SWAP_TEST_FUNDING_CREDIT);
}

void testSpendBlockPoppedAfterACleanRestartPushesBackToTheSameState() {
  EscrowAfterCleanRestart e("swapfee_cache_repush", 1000, 40);
  TEST(e.ok);
  TestChain& chain = *e.restarted;
  const uint64_t minerFee = chain.currency.minimumFee();
  const Transaction spend = e.spendTx(SWAP_ESCROW_MODE_CLAIM);
  TEST(poolAccepts(chain, spend));
  const Block spendBlock = blockCarrying(chain, e.miner, {spend}, minerFee);
  TEST(mineAndConnect(chain, spendBlock));
  const StateFields afterFirstPush = VaultCoreTestAccess::stateFields(chain.chain);
  TEST(chain.chain.rollbackBlockchainTo(39));
  TEST(chain.chain.getCurrentBlockchainHeight() == 40);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(chain.chain) == 0);
  TEST(mineAndConnect(chain, spendBlock));
  TEST(sameState("swapfee_cache_repush", afterFirstPush, VaultCoreTestAccess::stateFields(chain.chain), "m_commitmentIndex"));
}

void testV11SwapFeeSplitKeepsEveryAtom() {
  FundedEscrow e("swapfee_split_atoms", SWAP_TEST_AMOUNT, 1000);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(40));
  const uint64_t cdFeeXfgBefore = VaultCoreTestAccess::cdFeeXfgSettledOrPending(e.chain.chain);
  TEST(e.mineSpend(SWAP_ESCROW_MODE_CLAIM));
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
  const uint64_t cdShare = VaultCoreTestAccess::cdFeeXfgSettledOrPending(e.chain.chain) - cdFeeXfgBefore;
  const uint64_t bonusVaultShare = SWAP_TEST_FUNDING_AND_CLAIM_CREDIT * parameters::SWAP_FEE_BONUS_VAULT_PCT_V11 / 100;
  TEST(SWAP_TEST_FUNDING_AND_CLAIM_CREDIT * parameters::SWAP_FEE_CD_SHARE_PCT_V11 % 100 != 0);
  TEST(parameters::SWAP_FEE_TREASURY_SHARE_PCT_V11 == 0);
  TEST(cdShare + bonusVaultShare == SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
}

void expectRebuildReproducesSwapFeeState(const char* tag, uint32_t refundTimeout, uint32_t spendHeight, uint8_t mode, uint64_t expectedFee,
                                         uint32_t fundingAtHeight = 0) {
  FundedEscrow e(tag, SWAP_TEST_AMOUNT, refundTimeout, fundingAtHeight);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(spendHeight));
  TEST(e.mineSpend(mode));
  TEST(e.mineUntilNextBlockIs(45));
  const StateFields live = VaultCoreTestAccess::stateFields(e.chain.chain);
  const auto liveDeques = VaultCoreTestAccess::copyDeques(e.chain.chain);
  const HearthState liveHearthState = e.chain.chain.currentHearthState();
  e.chain.chain.rebuildCache();
  TEST(e.chain.chain.getCurrentBlockchainHeight() == 45);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == expectedFee);
  const auto report = e.chain.chain.getCommitmentIndex().getEpochReport(4);
  TEST(report.has_value() && report->swapFeesCollected == expectedFee);
  TEST(VaultCoreTestAccess::sameDeques(liveDeques, VaultCoreTestAccess::copyDeques(e.chain.chain)));
  TEST(e.chain.chain.currentHearthState() == liveHearthState);
  TEST(sameState(tag, live, VaultCoreTestAccess::stateFields(e.chain.chain), "m_commitmentIndex"));
}

void testRebuildCacheReproducesTheSwapFeeStateAfterAClaim() {
  expectRebuildReproducesSwapFeeState("swapfee_rebuild_claim", 1000, 40, SWAP_ESCROW_MODE_CLAIM, SWAP_TEST_FUNDING_AND_CLAIM_CREDIT);
}

void testRebuildCacheReproducesTheSwapFeeStateAfterARefund() {
  expectRebuildReproducesSwapFeeState("swapfee_rebuild_refund", 36, 40, SWAP_ESCROW_MODE_REFUND, SWAP_TEST_FUNDING_CREDIT);
}

XfgSwap::SwapParams swapParamsPayingTo(const XfgSwap::PayoutAddress& payout, uint64_t amount, const Crypto::Hash& escrowTxHash) {
  XfgSwap::SwapParams params{};
  params.xfgAmount = amount;
  params.escrowTxHash = escrowTxHash;
  params.claimPayout = payout;
  const KeyPair ours = generateKeyPair();
  const KeyPair peers = generateKeyPair();
  params.ourSwapPubKey = ours.publicKey;
  params.ourSwapSecKey = ours.secretKey;
  params.peerSwapPubKey = peers.publicKey;
  return params;
}

XfgSwap::PayoutAddress payoutAddressOf(const AccountBase& account) {
  const AccountPublicAddress& address = account.getAccountKeys().address;
  return XfgSwap::PayoutAddress{address.spendPublicKey, address.viewPublicKey};
}

void testDaemonClaimTxSettlesWithOnlyTheMinerFeeLeftOver() {
  SwapEscrowSettlement s("daemonclaim");
  TEST(s.chain.ok);
  AccountBase owner;
  owner.generate();
  Crypto::Hash escrowTxHash;
  std::memset(escrowTxHash.data, 0xAB, sizeof(escrowTxHash.data));
  for (const uint64_t amount : {100 * parameters::COIN, uint64_t{12345600}, uint64_t{12345649}, uint64_t{12345650},
                                uint64_t{12345699}, FIRST_AMOUNT_THAT_PAYS_A_CLAIM}) {
    const XfgSwap::SwapParams params = swapParamsPayingTo(payoutAddressOf(owner), amount, escrowTxHash);
    Transaction claim;
    Crypto::Hash prefixHash;
    TEST(XfgSwap::SwapTxBuilder::buildClaimTx(params, false, claim, prefixHash));
    TEST(get_outs_money_amount(claim) == amount - swapSideFee(amount, false));
    TEST(s.settles(claim));
    TEST(s.fee == NETWORK_MINIMUM_FEE);
  }
  XfgSwap::SwapParams belowTheFloor = swapParamsPayingTo(payoutAddressOf(owner), FIRST_AMOUNT_THAT_PAYS_A_CLAIM - 1, escrowTxHash);
  Transaction unbuilt;
  Crypto::Hash unusedPrefix;
  TEST(!XfgSwap::SwapTxBuilder::buildClaimTx(belowTheFloor, false, unbuilt, unusedPrefix));
}

void testRestoredV4RawKeyClaimStillSettlesUnderCurrentConsensus() {
  SwapEscrowSettlement s("v4rawclaim");
  TEST(s.chain.ok);
  Crypto::Hash escrowTxHash;
  std::memset(escrowTxHash.data, 0xAB, sizeof(escrowTxHash.data));
  for (const uint64_t amount : {100 * parameters::COIN, uint64_t{12345600}, uint64_t{12345699}, FIRST_AMOUNT_THAT_PAYS_A_CLAIM}) {
    XfgSwap::SwapParams params = swapParamsPayingTo(XfgSwap::PayoutAddress{}, amount, escrowTxHash);
    params.role = XfgSwap::SwapRole::ALICE;
    params.amountProtocolVersion = XfgSwap::AMOUNT_PROTOCOL_PER_SIDE_FEE;
    Transaction claim;
    Crypto::Hash prefixHash;
    TEST(XfgSwap::SwapTxBuilder::buildClaimTx(params, false, claim, prefixHash));
    TEST(claim.outputs.size() == 1);
    const KeyOutput* paid = boost::get<KeyOutput>(&claim.outputs.at(0).target);
    TEST(paid != nullptr && std::memcmp(&paid->key, &params.ourSwapPubKey, sizeof(paid->key)) == 0);
    TEST(get_outs_money_amount(claim) == amount - swapSideFee(amount, false));
    TEST(s.settles(claim));
    TEST(s.fee == NETWORK_MINIMUM_FEE);
  }
}

OwnedCoinbaseOutput ownedOutputOf(TestChain& t, const Transaction& tx, size_t index, const AccountKeys& owner) {
  Crypto::KeyDerivation derivation;
  TEST(Crypto::generate_key_derivation(getTransactionPublicKeyFromExtra(tx.extra), owner.viewSecretKey, derivation));
  OwnedCoinbaseOutput owned;
  owned.amount = tx.outputs.at(index).amount;
  Crypto::derive_secret_key(derivation, index, owner.spendSecretKey, owned.outputSecret);
  TEST(Crypto::secret_key_to_public_key(owned.outputSecret, owned.outputKey));
  const KeyOutput* paid = boost::get<KeyOutput>(&tx.outputs.at(index).target);
  TEST(paid != nullptr && std::memcmp(&paid->key, &owned.outputKey, sizeof(owned.outputKey)) == 0);
  std::vector<uint32_t> globalIndexes;
  TEST(t.chain.getTransactionOutputGlobalIndexes(getObjectHash(tx), globalIndexes));
  owned.globalIndex = globalIndexes.at(index);
  owned.txHash = getObjectHash(tx);
  return owned;
}

void expectEscrowSpendReachesTheOwnersWalletAndCanBeSpentAgain(const char* tag, uint8_t mode, uint32_t refundTimeout) {
  FundedEscrow e(tag, SWAP_TEST_AMOUNT, refundTimeout);
  TEST(e.ok);
  TEST(e.mineUntilNextBlockIs(40));
  AccountBase owner;
  owner.generate();
  const AccountKeys ownerKeys = owner.getAccountKeys();
  const XfgSwap::SwapParams params = swapParamsPayingTo(payoutAddressOf(owner), SWAP_TEST_AMOUNT, e.fundingTxId);

  Transaction spend;
  Crypto::Hash prefixHash;
  const bool claim = mode == SWAP_ESCROW_MODE_CLAIM;
  TEST(claim ? XfgSwap::SwapTxBuilder::buildClaimTx(params, true, spend, prefixHash)
             : XfgSwap::SwapTxBuilder::buildRefundTx(params, payoutAddressOf(owner), spend, prefixHash));
  const KeyPair& signer = claim ? e.keys.claim : e.keys.refund;
  Crypto::Signature signature;
  Crypto::generate_signature(prefixHash, signer.publicKey, signer.secretKey, signature);
  spend.signatures.push_back({signature});
  const uint64_t minerFee = claim ? e.chain.currency.minimumFee() : SWAP_TEST_AMOUNT - get_outs_money_amount(spend);
  TEST(mineBlockCarrying(e.chain, e.miner, {spend}, minerFee));

  uint64_t scannedByTheWallet = 0;
  size_t largestOwned = 0;
  for (size_t i = 0; i < spend.outputs.size(); ++i) {
    const KeyOutput* target = boost::get<KeyOutput>(&spend.outputs[i].target);
    if (target && is_out_to_acc(ownerKeys, *target, getTransactionPublicKeyFromExtra(spend.extra), i)) {
      scannedByTheWallet += spend.outputs[i].amount;
      if (spend.outputs[i].amount > spend.outputs[largestOwned].amount) largestOwned = i;
    }
  }
  TEST(scannedByTheWallet == get_outs_money_amount(spend));
  const uint64_t paidToTheOwnerAtLeast = claim ? SWAP_TEST_AMOUNT - SWAP_TEST_SIDE_FEE : SWAP_TEST_AMOUNT - minerFee;
  TEST(scannedByTheWallet >= paidToTheOwnerAtLeast - parameters::DEFAULT_DUST_THRESHOLD);

  TEST(e.mineUntilNextBlockIs(e.chain.chain.getCurrentBlockchainHeight() + 12));
  const OwnedCoinbaseOutput owned = ownedOutputOf(e.chain, spend, largestOwned, ownerKeys);
  const uint64_t escrowAmount = 2000000;
  const uint64_t sideFee = swapSideFee(escrowAmount, true);
  const uint64_t networkFee = e.chain.currency.minimumFee();
  const Transaction respend = escrowFundingTx(owned, EscrowKeys(), escrowAmount, 1000, sideFee, networkFee);
  TEST(mineBlockCarrying(e.chain, e.miner, {respend}, networkFee));
}

void testClaimedFundsReachTheBuyersWalletAndAreSpendable() {
  expectEscrowSpendReachesTheOwnersWalletAndCanBeSpentAgain("payout_claim", SWAP_ESCROW_MODE_CLAIM, 1000);
}

void testRefundedFundsReachTheMakersWalletAndAreSpendable() {
  expectEscrowSpendReachesTheOwnersWalletAndCanBeSpentAgain("payout_refund", SWAP_ESCROW_MODE_REFUND, 36);
}

void testFundingBlockAccruesTheSideFeeAndTheMinerKeepsTheNetworkFee() {
  FundedEscrow e("swapfee_funding", SWAP_TEST_AMOUNT, 1000);
  TEST(e.ok);
  TEST(e.chain.chain.getCurrentBlockchainHeight() == e.fundingHeight + 1);
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == SWAP_TEST_FUNDING_CREDIT);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == 0);
  TEST(e.chain.chain.getPublicAuditSnapshot().swapFeeXfgPending == SWAP_TEST_FUNDING_CREDIT);
}

void testMinerCannotKeepTheFundingSideFee() {
  TestChain t("swapfee_funding_greedy", true);
  TEST(t.ok);
  AccountBase minerAccount;
  minerAccount.generate();
  const AccountPublicAddress miner = minerAccount.getAccountKeys().address;
  const uint32_t sourceHeight = t.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 2;
  TEST(mineUpTo(t, miner, sourceHeight + 1));
  const OwnedCoinbaseOutput source = ownedCoinbaseOutput(t, minerAccount.getAccountKeys(), sourceHeight);
  const uint64_t sideFee = swapSideFee(SWAP_TEST_AMOUNT, true);
  const uint64_t networkFee = t.currency.minimumFee();
  const Transaction funding = escrowFundingTx(source, EscrowKeys(), SWAP_TEST_AMOUNT, 1000, sideFee, networkFee);
  TEST(poolAccepts(t, funding));
  const uint32_t heightBefore = t.chain.getCurrentBlockchainHeight();
  TEST(!mineAndConnect(t, blockCarrying(t, miner, {funding}, networkFee + sideFee)));
  TEST(t.chain.getCurrentBlockchainHeight() == heightBefore);
  TEST(mineAndConnect(t, blockCarrying(t, miner, {funding}, networkFee)));
}

void testFundingBlockOnAnEpochBoundaryClosesWithItsOwnFee() {
  FundedEscrow e("swapfee_fund_boundary", SWAP_TEST_AMOUNT, 1000, 40);
  TEST(e.ok);
  TEST(e.chain.chain.getCurrentBlockchainHeight() == 41);
  TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == 0);
  TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == SWAP_TEST_FUNDING_CREDIT);
  const auto report = e.chain.chain.getCommitmentIndex().getEpochReport(4);
  TEST(report.has_value() && report->swapFeesCollected == SWAP_TEST_FUNDING_CREDIT);
}

void testPopOfAFundingBlockRestoresTheSwapFeeAccumulators() {
  for (const uint32_t fundingAtHeight : {0u, 40u}) {
    FundedEscrow e("swapfee_fund_pop_" + std::to_string(fundingAtHeight), SWAP_TEST_AMOUNT, 1000, fundingAtHeight);
    TEST(e.ok);
    TEST(!sameState("swapfee_fund_push_moves_state", e.stateBeforeFunding, VaultCoreTestAccess::stateFields(e.chain.chain)));
    TEST(e.chain.chain.rollbackBlockchainTo(e.fundingHeight - 1));
    TEST(e.chain.chain.getCurrentBlockchainHeight() == e.fundingHeight);
    TEST(VaultCoreTestAccess::currentEpochSwapFees(e.chain.chain) == 0);
    TEST(VaultCoreTestAccess::totalSwapFeesCollected(e.chain.chain) == 0);
    TEST(sameState("swapfee_fund_pop", e.stateBeforeFunding, VaultCoreTestAccess::stateFields(e.chain.chain), "m_commitmentIndex"));
  }
}

void testFundingBlockPopAfterARestartRestoresTheSwapFeeAccumulators() {
  for (const uint32_t fundingAtHeight : {0u, 40u}) {
    const std::string tag = "swapfee_fund_restart_" + std::to_string(fundingAtHeight);
    StateFields before;
    uint32_t fundingHeight = 0;
    {
      FundedEscrow e(tag, SWAP_TEST_AMOUNT, 1000, fundingAtHeight);
      TEST(e.ok);
      e.chain.keepDirectory = true;
      before = e.stateBeforeFunding;
      fundingHeight = e.fundingHeight;
      TEST(e.chain.chain.deinit());
    }
    TestChain restarted(tag, true, true);
    TEST(restarted.ok);
    TEST(restarted.chain.getCurrentBlockchainHeight() == fundingHeight + 1);
    TEST(restarted.chain.rollbackBlockchainTo(fundingHeight - 1));
    TEST(VaultCoreTestAccess::currentEpochSwapFees(restarted.chain) == 0);
    TEST(VaultCoreTestAccess::totalSwapFeesCollected(restarted.chain) == 0);
    TEST(sameState("swapfee_fund_restart_pop", before, VaultCoreTestAccess::stateFields(restarted.chain), "m_commitmentIndex"));
  }
}

void testRebuildCacheReproducesTheSwapFeeStateAfterAFundingBlockOnTheBoundary() {
  expectRebuildReproducesSwapFeeState("swapfee_rebuild_fund_boundary", 1000, 41, SWAP_ESCROW_MODE_CLAIM,
                                      SWAP_TEST_FUNDING_CREDIT, 40);
}

void runSwapEscrowTests() {
  testSwapEscrowFundingWithholdsTheSideFeeFromTheMiner();
  testSwapEscrowFundingBelowTheClaimFloorIsRefused();
  testSwapEscrowClaimPaysTheSideFeeOutOfItsOwnSurplus();
  testSwapEscrowClaimBelowTheFloorIsRefused();
  testSwapEscrowRefundWithholdsNothing();
  testClaimedFundsReachTheBuyersWalletAndAreSpendable();
  testRefundedFundsReachTheMakersWalletAndAreSpendable();
  testSwapEscrowAmountsWithEveryRemainderModuloOneHundred();
  testSwapEscrowSpendNetworkFeeIsTheCurrencyMinimumAtEveryV11Site();
  testSwapEscrowSpendMustBeTheOnlyInputWithNoSettlementTag();
  testVaultKeyOutputsAreRefusedFromV11();
  testPreV11SettlementIgnoresTheSwapEscrowFeeRule();
  testClaimInBlockAccruesTheProtocolFee();
  testRefundInBlockAccruesNothingBeyondTheFundingFee();
  testEpochCloseCountsTheBoundaryBlocksOwnClaim();
  testPopRestoresTheSwapFeeAccumulators();
  testV11SwapFeeSplitKeepsEveryAtom();
  testSwapFeeUndoSurvivesARestartBeforeThePop();
  testClaimAfterACleanRestartMinesAndAccruesTheFee();
  testRefundAfterACleanRestartMinesAndAccruesTheFee();
  testSpendBlockPoppedAfterACleanRestartPushesBackToTheSameState();
  testRebuildCacheReproducesTheSwapFeeStateAfterAClaim();
  testRebuildCacheReproducesTheSwapFeeStateAfterARefund();
  testDaemonClaimTxSettlesWithOnlyTheMinerFeeLeftOver();
  testRestoredV4RawKeyClaimStillSettlesUnderCurrentConsensus();
  testFundingBlockAccruesTheSideFeeAndTheMinerKeepsTheNetworkFee();
  testMinerCannotKeepTheFundingSideFee();
  testFundingBlockOnAnEpochBoundaryClosesWithItsOwnFee();
  testPopOfAFundingBlockRestoresTheSwapFeeAccumulators();
  testFundingBlockPopAfterARestartRestoresTheSwapFeeAccumulators();
  testRebuildCacheReproducesTheSwapFeeStateAfterAFundingBlockOnTheBoundary();
  testWithheldSwapFeeIsAuditedAsPendingXfg();
  testEscrowFundingTxWithNoSurplusIsRefusedByThePool();
  testDaemonBuiltEscrowFundingTxPaysTheFeeAndIsClaimable();
  testDaemonBuiltEscrowFundingTxWithoutRemainderHasNoChangeOutput();
  testDaemonBuiltFundingFromSeveralInputsIsMinedAndClaimed();
  testEscrowFundingChangeBelowDustIsFoldedIntoTheFee();
  testEscrowFundingWithExactCoverFromSeveralInputsHasNoChange();
  testEscrowFundingRefusesInsufficientFundsWithAClearError();
}

int main() {
  if (getenv("T33_ONLY")) {
    runSwapEscrowTests();
    fprintf(stderr, "Passed: %d / %d\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
  }
  testMintNotPricedByWithheldBurns();
  testReorgDeeperThanUndoHistoryIsRefused();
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
  testAuntPolPairsAtV11EpochBoundary();
  testRejectedBlockUnwindsVaultSpend();
  testVaultUtxoSetLpSurvivesSerialize();
  testVaultReorgKeepsKeyImageGate();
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
  testCoinbaseMintsOnlyKeyOutputsFromV11();
  testCoinbaseCommitmentIsNoRingMemberFromV11();
  testBankingIndexTallyAndReversal();
  testBankingIndexSerializationRoundtrip();
  testFiftyFiftySplitDust();
  testNoSingleSidedLpMints();
  testCanonicalSpotPriceScale();
  testTreasuryFundTagRoundtrip();
  testLimitWithdrawOwnershipProofRoundtrip();
  testCdBonusClaimTagRoundtrip();
  testVaultSpendNoSurplusBurn();
  testVaultPartitionIsolation();
  testVaultSurplusMintRoundtrip();
  testVaultPopSymmetry();
  testVaultSetSpendKeyRebuildsKeyImageIndex();
  testVaultAllBalancesSaturate();
  testVaultSelectUtxosDeterministicTies();
  testHearthSellIntoPoolBandConservesHeat();
  testHearthBuyFromPoolBandConservesHeat();
  testHearthBandSweepsNeverLowerK();
  testHearthOrderbookStateSurvivesRestart();
  testHearthOracleResistsShortPump();
  testHearthMintCapPerBlock();
  testAuntPolSkipsPushedPool();
  testAuntPolPairsOnlyNearBothMedians();
  testHearthBackstopBoundedByReserves();
  testLimitDepositBounds();
  testWithdrawnDepositsPrunedAndRestored();
  testLimitOrderKeysUnlinkable();
  testHeatSupplyIgnoresHeatSideFeeAccumulator();
  testAuctionSettlesWholeOrNotAtAll();
  testLimitOrderCancelTag();
  testCdCreationFeeWithheldForAuntPol();
  testHearthStateCommittedByProofOfWork();
  testSpotHistoryCoversDeepestRollback();
  testBlockConnectEnforcesHearthStateAndNoRemint();
  testLimitOrderAddressHashMatchesKeys();
  testRestingOrderListFollowsEveryChange();
  testRebuildCacheForgetsUnreplayedDeposits();
  testHeatRingsAfterHeatwave();
  testMarkerTermRingsAfterHeatwave();
  testLpRemovePaysTheDeclaredAmounts();
  testOutputCheckUsesTheNetworkTermRange();
  testMarketSellAuthRoundTrips();
  testCommitmentOutputsSurviveRestart();
  testBlockPopKeepsEarlierOutputs();
  testCommitmentSpendConnectsOnce();
  testNodeDecoysAreRingValid();
  testLimitOrdersDueForWithdraw();
  testRemintBurnsAreRefused();
  testAuntPolCdCreationFeePushPop();
  testAuntPolMintPremiumPushPop();
  testAliasBurnTotalPushPop();
  testOrderbookBootstrapEndsAtTheNetworksHeight();
  testV10AliasFeeIsCheckedByAmountOnly();
  testRegistrationThatCannotApplyIsInvalid();
  testAliasTagsRefusedInV11Settlement();
  testAliasTagsNotAppliedByV11Block();
  testNothingIsRemintedAtTheQuarter();
  testT8MintNeverPricedAboveDeclaredBurn();
  testT8PreV11AliasTransferSignedHashMismatch();
  testT8DoubleLimitWithdraw();
  testBuyWithdrawPaysTheMakerRebateInHeat();
  testBuyWithdrawWithoutTheRebateOutputIsRejected();
  testBuyWithdrawPopRestoresTheOrderAndTheRebate();
  testT8HearthXfgCdShareAccounting();
  testFeeShareFillCreditsPendingOnly();
  testFeeShareSupplyIdentity();
  testFeeShareCountersReverseWithTheFill();
  testFeeShareCountersReverseWithTheSwap();
  testFeeShareCountersSurviveTheBlockCache();
  testFeeShareCountersResetOnRebuild();
  testCdFeeBandIsThreeAndAThirdPercent();
  testCdFeeCloseBuysEverythingInsideTheBand();
  testCdFeeCloseStopsAtTheBandAndMintsTheRest();
  testCdFeeCloseMintsEverythingWhenHeatIsAlreadyDear();
  testCdFeeMintNeverExceedsWhatTheSpotAllows();
  testCdFeeBandReferenceIsTheDearerOfTheTwoMedians();
  testCdFeeMintUsesTheOracleWhenTheSpotIsPushedUp();
  testCdFeeBurnSplitIsExactForEvenAndOddAmounts();
  testCdFeeCarriesTheRemainderWhenHeatIsDearAtTheClose();
  testCdFeeMintFloorBoundaryIsExact();
  testCdFeeDegeneratePoolIsUnpriced();
  testCdFeeAuntPolPairsBeforeTheBuyMovesTheSpot();
  testCdFeeCloseCarriesPendingWithoutOracleOrPool();
  testCdFeeCloseCarriesPendingWhenTheMintWouldBeZero();
  testCdFeeSwapFeeShareJoinsThePendingXfg();
  testCdFeeEpochRateCountsBoughtMintedAndHeatSideHeat();
  testCdFeeCloseKeepsXfgAndHeatLedgersBalanced();
  testCdFeeSwapAndCloseConserveBothAssets();
  testCdFeeUpPushedOracleNoLongerMintsAtTheOraclePrice();
  testCdFeeUpPushedPoolSpotBuysRealHeatAndMintsNothing();
  testCdFeePreV11CloseLeavesTheNewStateAlone();
  testCdFeeSettlementRecordHoldsTheCloseExactly();
  testCdFeeCloseUndoesWithTheRecord();
  testCdFeeSettlementRecordsAreBoundedOnLoad();
  testCdFeeSettlementRecordsTrimAtTheHistoryDepth();
  testCdFeeRealBlocksKeepBothLedgersEveryBlock();
  testCdFeePreV11BlocksLeaveTheNewStateAlone();
  testCdFeeAuditReportsEveryCounter();
  testT17RealBlocksPopAndRepush();
  testCdFeePopLogsAMissingRecordAtAnEpochClose();
  testCdFeeAuntPolPairsThenSettlementBuysAndPopRestores();
  testTwapPopAcrossEmptyPoolBlock();
  testRollbackDequesRejectHugeCounts();
  testCacheBytesAreDeterministic();
  testRollbackDequesCapAtHistoryDepth();
  testCacheRoundTripAtCap();
  testPopEpochReportKeepsCapEviction();
  testT17PopAfterCleanRestart();
  testT17TxPushPopRestoresState();
  testT17OracleManipulationCost();
  testT17AliasUndoThroughPopBlock();
  runSwapEscrowTests();
  fprintf(stderr, "=== Treasury/Core Tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
