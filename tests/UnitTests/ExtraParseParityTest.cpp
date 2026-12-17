#include <gtest/gtest.h>

#include <cstring>
#include <sys/resource.h>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "Release11013TransactionExtra.h"

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/TransactionExtra.h"

namespace {

using Bytes = std::vector<uint8_t>;
using CryptoNote::BLOCK_MAJOR_VERSION_10;
using CryptoNote::BLOCK_MAJOR_VERSION_11;
using CryptoNote::BLOCK_MAJOR_VERSION_12;

class Description {
public:
  Description& operator<<(const char* name) { m_text << '|' << name; return *this; }
  Description& operator<<(uint64_t value) { m_text << ':' << value; return *this; }
  Description& operator<<(const std::string& value) { return bytes(value.data(), value.size()); }
  Description& operator<<(const Bytes& value) { return bytes(value.data(), value.size()); }
  Description& operator<<(const Crypto::Hash& value) { return bytes(value.data, sizeof(value.data)); }
  Description& operator<<(const Crypto::PublicKey& value) { return bytes(value.data, sizeof(value.data)); }
  Description& operator<<(const Crypto::Signature& value) { return bytes(&value, sizeof(value)); }
  std::string text() const { return m_text.str(); }

private:
  Description& bytes(const void* data, size_t size) {
    m_text << ":" << size << "=";
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) m_text << std::hex << int(p[i]) << std::dec << '.';
    return *this;
  }
  std::ostringstream m_text;
};

template <typename T>
bool isZero(const T& pod) {
  static const T zero{};
  return std::memcmp(&pod, &zero, sizeof(T)) == 0;
}

struct ReleaseDescriber : boost::static_visitor<void> {
  Description& d;
  explicit ReleaseDescriber(Description& out) : d(out) {}
  void operator()(const Release11013::TransactionExtraPadding& f) const { d << "Padding" << f.size; }
  void operator()(const Release11013::TransactionExtraPublicKey& f) const { d << "PublicKey" << f.publicKey; }
  void operator()(const Release11013::TransactionExtraNonce& f) const { d << "Nonce" << f.nonce; }
  void operator()(const Release11013::TransactionExtraMergeMiningTag& f) const { d << "MergeMiningTag" << uint64_t(f.depth) << f.merkleRoot; }
  void operator()(const Release11013::tx_extra_message& f) const { d << "Message" << f.data; }
  void operator()(const Release11013::TransactionExtraTTL& f) const { d << "TTL" << f.ttl; }
  void operator()(const Release11013::TransactionExtraAliasRelease& f) const { d << "AliasRelease" << uint64_t(f.version) << f.alias << f.aliasHash << f.ownerAddress << f.proof; }
  void operator()(const Release11013::TransactionExtraAliasTransfer& f) const { d << "AliasTransfer" << uint64_t(f.version) << f.alias << f.aliasHash << f.oldOwnerAddress << f.newOwnerAddress << f.newAddressHash << f.proof; }
  void operator()(const Release11013::TransactionExtraHeatCommitment& f) const { d << "HeatCommitment" << f.commitment << f.amount << f.metadata; }
  void operator()(const Release11013::TransactionExtraColdMigration& f) const { d << "ColdMigration" << f.originalTxHash << f.commitment << f.amount << uint64_t(f.term) << uint64_t(f.targetChainId); }
  void operator()(const Release11013::TransactionExtraBurnReceipt& f) const { d << "BurnReceipt" << f.proof_pubkey << f.tx_hash << f.timestamp; }
  void operator()(const Release11013::TransactionExtraLegacyBond& f) const { d << "LegacyBond" << f.originalTxHash << f.amount << uint64_t(f.originalCreationHeight); }
  void operator()(const Release11013::TransactionExtraLegacyBondClaim& f) const { d << "LegacyBondClaim" << f.claimedInterest; }
  void operator()(const Release11013::TransactionExtraAmmSwap& f) const { d << "AmmSwap" << uint64_t(f.direction) << f.inputAmount << f.minOutput; }
  void operator()(const Release11013::TransactionExtraAmmAddLiquidity& f) const { d << "AmmAddLiquidity" << f.amountXfg << f.amountHeat; }
  void operator()(const Release11013::TransactionExtraAmmRemoveLiquidity& f) const { d << "AmmRemoveLiquidity" << f.lpSharesBurned << f.minAmountXfg << f.minAmountHeat; }
  void operator()(const Release11013::TransactionExtraAmmCompound&) const { d << "AmmCompound"; }
  void operator()(const Release11013::TransactionExtraAmmClaim& f) const { d << "AmmClaim" << f.lpShares << f.minAmountXfg << f.minAmountHeat; }
  void operator()(const Release11013::TransactionExtraHeatMintAuth& f) const { d << "HeatMintAuth" << f.xfgBurned << f.heatMinted; }
  void operator()(const Release11013::TransactionExtraHeatSendAuth& f) const { d << "HeatSendAuth" << f.heatAmount; }
  void operator()(const Release11013::TransactionExtraAmmSwapAuth& f) const { d << "AmmSwapAuth" << uint64_t(f.direction) << f.inputAmount << f.outputAmount << f.minOutput; }
  void operator()(const Release11013::TransactionExtraLpAddAuth& f) const { d << "LpAddAuth" << f.amountXfg << f.amountHeat << f.lpShares; }
  void operator()(const Release11013::TransactionExtraLpRemoveAuth& f) const { d << "LpRemoveAuth" << f.lpSharesBurned << f.minAmountXfg << f.minAmountHeat; }
  void operator()(const Release11013::TransactionExtraOrderPlace& f) const { d << "OrderPlace" << uint64_t(f.side) << f.price << uint64_t(f.expiration); }
  void operator()(const Release11013::TransactionExtraOrderCancel& f) const { d << "OrderCancel" << f.orderId; }
  void operator()(const Release11013::TransactionExtraMarketBuyAuth& f) const { d << "MarketBuyAuth" << f.xfgWanted << f.maxHeatCost; }
  void operator()(const Release11013::TransactionExtraMarketSellAuth& f) const { d << "MarketSellAuth" << f.xfgToSell << f.minHeatReceive; }
  void operator()(const Release11013::TransactionExtraLimitDeposit& f) const { d << "LimitDeposit" << uint64_t(f.side) << f.amount << f.targetPrice << uint64_t(f.expiration) << f.orderId << f.addressHash; }
  void operator()(const Release11013::TransactionExtraLimitWithdraw& f) const { d << "LimitWithdraw" << f.orderId; }
};

struct CurrentDescriber : boost::static_visitor<void> {
  Description& d;
  explicit CurrentDescriber(Description& out) : d(out) {}
  void operator()(const CryptoNote::TransactionExtraPadding& f) const { d << "Padding" << f.size; }
  void operator()(const CryptoNote::TransactionExtraPublicKey& f) const { d << "PublicKey" << f.publicKey; }
  void operator()(const CryptoNote::TransactionExtraNonce& f) const { d << "Nonce" << f.nonce; }
  void operator()(const CryptoNote::TransactionExtraMergeMiningTag& f) const { d << "MergeMiningTag" << uint64_t(f.depth) << f.merkleRoot; }
  void operator()(const CryptoNote::tx_extra_message& f) const { d << "Message" << f.data; }
  void operator()(const CryptoNote::TransactionExtraTTL& f) const { d << "TTL" << f.ttl; }
  void operator()(const CryptoNote::TransactionExtraAliasRelease& f) const { d << "AliasRelease" << uint64_t(f.version) << f.alias << f.aliasHash << f.ownerAddress << f.proof; }
  void operator()(const CryptoNote::TransactionExtraAliasTransfer& f) const { d << "AliasTransfer" << uint64_t(f.version) << f.alias << f.aliasHash << f.oldOwnerAddress << f.newOwnerAddress << f.newAddressHash << f.proof; }
  void operator()(const CryptoNote::TransactionExtraHeatCommitment& f) const { d << "HeatCommitment" << f.commitment << f.amount << f.metadata; }
  void operator()(const CryptoNote::TransactionExtraColdMigration& f) const { d << "ColdMigration" << f.originalTxHash << f.commitment << f.amount << uint64_t(f.term) << uint64_t(f.targetChainId); }
  void operator()(const CryptoNote::TransactionExtraBurnReceipt& f) const { d << "BurnReceipt" << f.proof_pubkey << f.tx_hash << f.timestamp; }
  void operator()(const CryptoNote::TransactionExtraLegacyBond& f) const { d << "LegacyBond" << f.originalTxHash << f.amount << uint64_t(f.originalCreationHeight); }
  void operator()(const CryptoNote::TransactionExtraLegacyBondClaim& f) const { d << "LegacyBondClaim" << f.claimedInterest; }
  void operator()(const CryptoNote::TransactionExtraAmmSwap& f) const { d << "AmmSwap" << uint64_t(f.direction) << f.inputAmount << f.minOutput; }
  void operator()(const CryptoNote::TransactionExtraAmmAddLiquidity& f) const { d << "AmmAddLiquidity" << f.amountXfg << f.amountHeat; }
  void operator()(const CryptoNote::TransactionExtraAmmRemoveLiquidity& f) const { d << "AmmRemoveLiquidity" << f.lpSharesBurned << f.minAmountXfg << f.minAmountHeat; }
  void operator()(const CryptoNote::TransactionExtraAmmCompound&) const { d << "AmmCompound"; }
  void operator()(const CryptoNote::TransactionExtraAmmClaim& f) const { d << "AmmClaim" << f.lpShares << f.minAmountXfg << f.minAmountHeat; }
  void operator()(const CryptoNote::TransactionExtraHeatMintAuth& f) const { d << "HeatMintAuth" << f.xfgBurned << f.heatMinted; }
  void operator()(const CryptoNote::TransactionExtraHeatSendAuth& f) const { d << "HeatSendAuth" << f.heatAmount; }
  void operator()(const CryptoNote::TransactionExtraAmmSwapAuth& f) const { d << "AmmSwapAuth" << uint64_t(f.direction) << f.inputAmount << f.outputAmount << f.minOutput; }
  void operator()(const CryptoNote::TransactionExtraLpAddAuth& f) const { d << "LpAddAuth" << f.amountXfg << f.amountHeat << f.lpShares; }
  void operator()(const CryptoNote::TransactionExtraLpRemoveAuth& f) const { d << "LpRemoveAuth" << f.lpSharesBurned << f.minAmountXfg << f.minAmountHeat; }
  void operator()(const CryptoNote::TransactionExtraOrderPlace& f) const { d << "OrderPlace" << uint64_t(f.side) << f.price << uint64_t(f.expiration); }
  void operator()(const CryptoNote::TransactionExtraOrderCancel& f) const {
    d << "OrderCancel" << f.orderId;
    if (!isZero(f.spendPublicKey) || !isZero(f.viewPublicKey) || !isZero(f.proof)) d << "OrderCancelHeatwaveFields";
  }
  void operator()(const CryptoNote::TransactionExtraMarketBuyAuth& f) const { d << "MarketBuyAuth" << f.xfgWanted << f.maxHeatCost; }
  void operator()(const CryptoNote::TransactionExtraMarketSellAuth& f) const { d << "MarketSellAuth" << f.xfgToSell << f.minHeatReceive; }
  void operator()(const CryptoNote::TransactionExtraLimitDeposit& f) const { d << "LimitDeposit" << uint64_t(f.side) << f.amount << f.targetPrice << uint64_t(f.expiration) << f.orderId << f.addressHash; }
  void operator()(const CryptoNote::TransactionExtraLimitWithdraw& f) const {
    d << "LimitWithdraw" << f.orderId;
    if (!isZero(f.spendPublicKey) || !isZero(f.viewPublicKey) || !isZero(f.outputsHash) || !isZero(f.proof)) d << "LimitWithdrawHeatwaveFields";
  }
  template <typename HeatwaveOnlyField>
  void operator()(const HeatwaveOnlyField&) const { d << typeid(HeatwaveOnlyField).name(); }
};

struct ParseOutcome {
  bool parsed;
  std::string fields;
  bool operator==(const ParseOutcome& other) const { return parsed == other.parsed && fields == other.fields; }
};

std::ostream& operator<<(std::ostream& os, const ParseOutcome& outcome) {
  return os << (outcome.parsed ? "parsed " : "rejected ") << outcome.fields;
}

ParseOutcome parseWithRelease11013(const Bytes& extra) {
  std::vector<Release11013::TransactionExtraField> fields;
  ParseOutcome outcome{Release11013::parseTransactionExtra(extra, fields), {}};
  Description d;
  for (const auto& f : fields) boost::apply_visitor(ReleaseDescriber(d), f);
  outcome.fields = d.text();
  return outcome;
}

ParseOutcome parseAt(const Bytes& extra, uint8_t blockMajorVersion) {
  std::vector<CryptoNote::TransactionExtraField> fields;
  ParseOutcome outcome{CryptoNote::parseTransactionExtraAt(extra, fields, blockMajorVersion), {}};
  Description d;
  for (const auto& f : fields) boost::apply_visitor(CurrentDescriber(d), f);
  outcome.fields = d.text();
  return outcome;
}

class ExtraBuilder {
public:
  explicit ExtraBuilder(std::mt19937_64& rng) : m_rng(rng) {}

  Bytes randomBytes(size_t size) {
    Bytes out(size);
    for (auto& b : out) b = static_cast<uint8_t>(m_rng());
    return out;
  }

  Bytes payloadFor(uint8_t tag) {
    switch (tag) {
    case TX_EXTRA_TAG_PADDING: return Bytes(m_rng() % 8, 0);
    case TX_EXTRA_TAG_PUBKEY: return randomBytes(32);
    case TX_EXTRA_NONCE: return sized8(randomBytes(m_rng() % 40));
    case TX_EXTRA_MERGE_MINING_TAG: return varintSized(join(varint(m_rng() % 300), randomBytes(32)));
    case TX_EXTRA_MESSAGE_TAG: return varintSized(randomBytes(m_rng() % 40));
    case TX_EXTRA_TTL: return join(varint(m_rng() % 256), varint(m_rng()));
    case TX_EXTRA_HEAT_COMMITMENT: return join(join(randomBytes(32), randomBytes(8)), sized8(randomBytes(m_rng() % 16)));
    case TX_EXTRA_COLD_MIGRATION: return randomBytes(32 + 32 + 8 + 4 + 1);
    case TX_EXTRA_LEGACY_BOND: return randomBytes(32 + 8 + 4);
    case TX_EXTRA_LEGACY_BOND_CLAIM: return randomBytes(8);
    case TX_EXTRA_BURN_RECEIPT: return join(join(randomBytes(32), le32(m_rng() % 6)), randomBytes(m_rng() % 6 + 8));
    case TX_EXTRA_DEPOSIT_SECRET: return sized8(randomBytes(m_rng() % 40));
    case TX_EXTRA_AMM_SWAP: return randomBytes(17);
    case TX_EXTRA_AMM_ADD_LIQ: return randomBytes(16);
    case TX_EXTRA_AMM_REM_LIQ: return randomBytes(24);
    case TX_EXTRA_AMM_COMPOUND: return {};
    case TX_EXTRA_AMM_CLAIM: return randomBytes(24);
    case TX_EXTRA_HEAT_MINT_AUTH: return randomBytes(16);
    case TX_EXTRA_HEAT_SEND_AUTH: return randomBytes(8);
    case TX_EXTRA_AMM_SWAP_AUTH: return randomBytes(25);
    case TX_EXTRA_AMM_LP_ADD_AUTH: return randomBytes(24);
    case TX_EXTRA_AMM_LP_REM_AUTH: return randomBytes(24);
    case TX_EXTRA_ORDER_PLACE: return randomBytes(13);
    case TX_EXTRA_ORDER_CANCEL: return randomBytes(m_rng() % 2 ? 32 : 32 + 32 + 32 + 64);
    case TX_EXTRA_MARKET_BUY_AUTH: return randomBytes(16);
    case TX_EXTRA_MARKET_SELL_AUTH: return join(varint(m_rng()), varint(m_rng()));
    case TX_EXTRA_LIMIT_DEPOSIT: return join(join(randomBytes(1), join(varint(m_rng()), varint(m_rng()))), join(varint(m_rng() % 70000), randomBytes(64)));
    case TX_EXTRA_LIMIT_WITHDRAW: return randomBytes(m_rng() % 2 ? 32 : 32 + 32 + 32 + 32 + 64);
    case TX_EXTRA_ALIAS_RELEASE: return varintSized(aliasRelease());
    case TX_EXTRA_ALIAS_TRANSFER: return varintSized(aliasTransfer());
    case TX_EXTRA_ALIAS: return varintSized(aliasRegistration());
    case TX_EXTRA_ADDITIONAL_PUBKEYS:
    case TX_EXTRA_JANUS_BASE: { const size_t n = m_rng() % 3 + 1; return join(Bytes{uint8_t(n)}, randomBytes(32 * n)); }
    case TX_EXTRA_MINER_BASKET_VOTE: { const uint8_t mask = uint8_t(m_rng() % 64); Bytes out{mask}; for (int bit = 0; bit < 6; ++bit) if (mask & (1 << bit)) out = join(out, varint(m_rng() % 100000)); return out; }
    case TX_EXTRA_MINER_PARADIO_VOTE: return varintSized(randomBytes(m_rng() % 20));
    case TX_EXTRA_CD_BONUS_CLAIM: return randomBytes(9);
    case TX_EXTRA_REMINT_BURN: return randomBytes(8);
    case TX_EXTRA_HEAT_DUST: return randomBytes(8);
    case TX_EXTRA_CD_CREATION_FEE: return randomBytes(8);
    case TX_EXTRA_AUNTPOL_FUND: return randomBytes(9);
    default: return randomBytes(m_rng() % 12);
    }
  }

  Bytes field(uint8_t tag) { return join(Bytes{tag}, payloadFor(tag)); }

private:
  static Bytes join(Bytes a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
  static Bytes varint(uint64_t value) {
    Bytes out;
    while (value >= 0x80) { out.push_back(uint8_t(value) | 0x80); value >>= 7; }
    out.push_back(uint8_t(value));
    return out;
  }
  static Bytes le32(uint32_t value) { return {uint8_t(value), uint8_t(value >> 8), uint8_t(value >> 16), uint8_t(value >> 24)}; }
  static Bytes sized8(const Bytes& body) { return join(Bytes{uint8_t(body.size())}, body); }
  static Bytes varintSized(const Bytes& body) { return join(varint(body.size()), body); }

  std::string randomText() { const Bytes raw = randomBytes(m_rng() % 12); return std::string(raw.begin(), raw.end()); }

  Bytes aliasRelease() {
    CryptoNote::TransactionExtraAliasRelease release;
    release.alias = randomText();
    release.ownerAddress = randomText();
    return CryptoNote::toBinaryArray(release);
  }
  Bytes aliasTransfer() {
    CryptoNote::TransactionExtraAliasTransfer transfer;
    transfer.alias = randomText();
    transfer.oldOwnerAddress = randomText();
    transfer.newOwnerAddress = randomText();
    return CryptoNote::toBinaryArray(transfer);
  }
  Bytes aliasRegistration() {
    CryptoNote::TransactionExtraAliasRegistration registration;
    registration.alias = randomText();
    registration.ownerAddress = randomText();
    return CryptoNote::toBinaryArray(registration);
  }

  std::mt19937_64& m_rng;
};

const uint8_t RELEASE_1_10_13_TAGS[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x08, 0x0F, 0x18, 0xCB, 0xCC, 0xCE,
                                        0xD5, 0xEC, 0xED, 0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
                                        0xF9, 0xFA, 0xFB, 0xFC, 0xFD, 0xFE};
const uint8_t HEATWAVE_TAGS[] = {0x06, 0x09, 0x0D, 0x0E, 0x10, 0x1D, 0x38, 0x39, 0xD6, 0xEA, 0xFF};

uint8_t pickTag(std::mt19937_64& rng) {
  switch (rng() % 4) {
  case 0: return static_cast<uint8_t>(rng());
  case 1: return HEATWAVE_TAGS[rng() % sizeof(HEATWAVE_TAGS)];
  default: return RELEASE_1_10_13_TAGS[rng() % sizeof(RELEASE_1_10_13_TAGS)];
  }
}

size_t g_comparisons = 0;
size_t g_releaseParsed = 0;

class BoundedAllocations : public ::testing::Environment {
public:
  void SetUp() override {
    const rlim_t addressSpace = rlim_t(1) << 30;
    rlimit limit{addressSpace, addressSpace};
    ASSERT_EQ(0, setrlimit(RLIMIT_AS, &limit));
  }
};

const auto* const g_boundedAllocations = ::testing::AddGlobalTestEnvironment(new BoundedAllocations);

void expectSameAsRelease11013(const Bytes& extra) {
  ++g_comparisons;
  const ParseOutcome expected = parseWithRelease11013(extra);
  g_releaseParsed += expected.parsed ? 1 : 0;
  for (uint8_t version : {uint8_t(1), uint8_t(BLOCK_MAJOR_VERSION_10)}) {
    const ParseOutcome actual = parseAt(extra, version);
    ASSERT_EQ(expected, actual) << "extra " << Common::toHex(extra) << " at block major version " << int(version);
  }
}

TEST(ExtraParseParity, EveryLeadingTagWithEveryTruncationAndOverrun) {
  std::mt19937_64 rng(0x1013);
  ExtraBuilder builder(rng);
  for (int tag = 0; tag <= 0xFF; ++tag) {
    for (int sample = 0; sample < 16; ++sample) {
      const Bytes full = builder.field(static_cast<uint8_t>(tag));
      for (size_t length = 1; length <= full.size(); ++length) {
        expectSameAsRelease11013(Bytes(full.begin(), full.begin() + length));
      }
      for (size_t extraBytes = 1; extraBytes <= 4; ++extraBytes) {
        Bytes overrun = full;
        const Bytes junk = builder.randomBytes(extraBytes);
        overrun.insert(overrun.end(), junk.begin(), junk.end());
        expectSameAsRelease11013(overrun);
      }
      expectSameAsRelease11013(Bytes(full.size() + 8, static_cast<uint8_t>(tag)));
      Bytes zeroPayload(full.size(), 0);
      zeroPayload[0] = static_cast<uint8_t>(tag);
      expectSameAsRelease11013(zeroPayload);
    }
  }
}

TEST(ExtraParseParity, EveryTagFollowedByEveryOtherTag) {
  std::mt19937_64 rng(0x10131);
  ExtraBuilder builder(rng);
  for (int first = 0; first <= 0xFF; ++first) {
    for (int second = 0; second <= 0xFF; ++second) {
      Bytes extra = builder.field(static_cast<uint8_t>(first));
      const Bytes next = builder.field(static_cast<uint8_t>(second));
      extra.insert(extra.end(), next.begin(), next.end());
      expectSameAsRelease11013(extra);
    }
  }
}

TEST(ExtraParseParity, RandomTagSequences) {
  std::mt19937_64 rng(0xF0E6010113ull);
  ExtraBuilder builder(rng);
  const size_t cases = 1000000;
  for (size_t i = 0; i < cases; ++i) {
    Bytes extra;
    const size_t segments = rng() % 6 + 1;
    for (size_t s = 0; s < segments; ++s) {
      Bytes field = builder.field(pickTag(rng));
      if (rng() % 8 == 0) field.resize(rng() % (field.size() + 1));
      extra.insert(extra.end(), field.begin(), field.end());
    }
    if (rng() % 16 == 0 && !extra.empty()) extra[rng() % extra.size()] ^= static_cast<uint8_t>(1u << (rng() % 8));
    expectSameAsRelease11013(extra);
  }
  std::cout << "differential comparisons: " << g_comparisons << ", parsed by 1.10.13: " << g_releaseParsed << std::endl;
}

TEST(ExtraParseParity, HeatwaveTableUnchangedFromV11) {
  std::mt19937_64 rng(0x11);
  ExtraBuilder builder(rng);
  for (int tag = 0; tag <= 0xFF; ++tag) {
    const Bytes extra = builder.field(static_cast<uint8_t>(tag));
    std::vector<CryptoNote::TransactionExtraField> unversioned;
    const bool unversionedParsed = CryptoNote::parseTransactionExtra(extra, unversioned);
    for (uint8_t version : {BLOCK_MAJOR_VERSION_11, BLOCK_MAJOR_VERSION_12}) {
      std::vector<CryptoNote::TransactionExtraField> versioned;
      EXPECT_EQ(unversionedParsed, CryptoNote::parseTransactionExtraAt(extra, versioned, version)) << "tag " << tag;
      EXPECT_EQ(unversioned.size(), versioned.size()) << "tag " << tag;
    }
  }
}

Bytes mergeMiningParentExtraLeadBy(uint8_t leadTag) {
  Bytes extra{leadTag, 1, 2, 3, 4, 5, 6, 7, 8};
  CryptoNote::TransactionExtraMergeMiningTag tag{};
  tag.depth = 3;
  CryptoNote::appendMergeMiningTagToExtra(extra, tag);
  return extra;
}

TEST(ExtraParseParity, MergeMiningTagBehindHeatDustLeadIsRejected) {
  CryptoNote::TransactionExtraMergeMiningTag found{};
  EXPECT_FALSE(CryptoNote::getMergeMiningTagFromExtra(mergeMiningParentExtraLeadBy(TX_EXTRA_HEAT_DUST), found));
  Release11013::TransactionExtraMergeMiningTag release{};
  EXPECT_FALSE(Release11013::getMergeMiningTagFromExtra(mergeMiningParentExtraLeadBy(TX_EXTRA_HEAT_DUST), release));

  EXPECT_TRUE(CryptoNote::getMergeMiningTagFromExtra(mergeMiningParentExtraLeadBy(TX_EXTRA_HEAT_SEND_AUTH), found));
  EXPECT_EQ(3u, found.depth);
}

TEST(ExtraParseParity, MergeMiningLookupMatchesReleaseForEveryLeadTag) {
  for (int lead = 0; lead <= 0xFF; ++lead) {
    const Bytes extra = mergeMiningParentExtraLeadBy(static_cast<uint8_t>(lead));
    CryptoNote::TransactionExtraMergeMiningTag found{};
    Release11013::TransactionExtraMergeMiningTag release{};
    EXPECT_EQ(Release11013::getMergeMiningTagFromExtra(extra, release),
              CryptoNote::getMergeMiningTagFromExtra(extra, found)) << "lead " << lead;
  }
}

bool v10BlockWithParentExtraRoundTrips(const Bytes& parentExtra) {
  CryptoNote::Block block{};
  block.majorVersion = BLOCK_MAJOR_VERSION_10;
  block.minorVersion = 0;
  block.parentBlock.majorVersion = CryptoNote::BLOCK_MAJOR_VERSION_1;
  block.parentBlock.transactionCount = 1;
  block.parentBlock.baseTransaction.extra = parentExtra;
  block.parentBlock.blockchainBranch.resize(3);
  block.baseTransaction.version = 1;
  CryptoNote::BinaryArray blob;
  try {
    if (!CryptoNote::toBinaryArray(block, blob)) return false;
    CryptoNote::Block parsed{};
    return CryptoNote::fromBinaryArray(parsed, blob);
  } catch (const std::exception&) {
    return false;
  }
}

TEST(ExtraParseParity, V10BlockWithHeatDustLeadingParentExtraIsRefusedAsRelease) {
  const Bytes heatDustLead = mergeMiningParentExtraLeadBy(TX_EXTRA_HEAT_DUST);
  Release11013::TransactionExtraMergeMiningTag release{};
  ASSERT_FALSE(Release11013::getMergeMiningTagFromExtra(heatDustLead, release));

  const uint8_t unknownToRelease = 0x11;
  EXPECT_FALSE(v10BlockWithParentExtraRoundTrips(heatDustLead));
  EXPECT_EQ(v10BlockWithParentExtraRoundTrips(mergeMiningParentExtraLeadBy(unknownToRelease)),
            v10BlockWithParentExtraRoundTrips(heatDustLead));
  EXPECT_TRUE(v10BlockWithParentExtraRoundTrips(mergeMiningParentExtraLeadBy(TX_EXTRA_HEAT_SEND_AUTH)));
}

CryptoNote::Transaction transactionWithExtra(const Bytes& extra) {
  CryptoNote::Transaction tx;
  tx.version = 1;
  tx.unlockTime = 0;
  tx.extra = extra;
  CryptoNote::KeyInput in;
  in.amount = 1;
  in.outputIndexes = {0};
  tx.inputs.push_back(in);
  CryptoNote::TransactionOutput out;
  out.amount = 1;
  out.target = CryptoNote::KeyOutput{};
  tx.outputs.push_back(out);
  return tx;
}

Bytes txPublicKeyThen(const Bytes& rest) {
  CryptoNote::KeyPair keys;
  Crypto::generate_keys(keys.publicKey, keys.secretKey);
  Bytes extra{TX_EXTRA_TAG_PUBKEY};
  extra.insert(extra.end(), keys.publicKey.data, keys.publicKey.data + sizeof(keys.publicKey.data));
  extra.insert(extra.end(), rest.begin(), rest.end());
  return extra;
}

Bytes subaddressKeyField(uint8_t tag) {
  CryptoNote::KeyPair keys;
  Crypto::generate_keys(keys.publicKey, keys.secretKey);
  Bytes field{tag, 1};
  field.insert(field.end(), keys.publicKey.data, keys.publicKey.data + sizeof(keys.publicKey.data));
  return field;
}

TEST(ExtraParseParity, V10SubaddressCheckAcceptsWhatReleaseAccepts) {
  Bytes dustThenKeys{TX_EXTRA_HEAT_DUST, 1, 2, 3, 4, 5, 6, 7, 8};
  const Bytes additional = subaddressKeyField(TX_EXTRA_ADDITIONAL_PUBKEYS);
  dustThenKeys.insert(dustThenKeys.end(), additional.begin(), additional.end());

  for (const Bytes& rest : {dustThenKeys, additional, subaddressKeyField(TX_EXTRA_JANUS_BASE)}) {
    const CryptoNote::Transaction tx = transactionWithExtra(txPublicKeyThen(rest));
    EXPECT_FALSE(parseWithRelease11013(tx.extra).parsed);
    std::string error;
    EXPECT_TRUE(CryptoNote::validateSubaddressTxExtra(tx, BLOCK_MAJOR_VERSION_10, false, &error)) << error;
  }
}

TEST(ExtraParseParity, V11SubaddressCheckStillReadsHeatwaveTags) {
  const CryptoNote::Transaction tx = transactionWithExtra(txPublicKeyThen(subaddressKeyField(TX_EXTRA_ADDITIONAL_PUBKEYS)));
  std::string error;
  EXPECT_FALSE(CryptoNote::validateSubaddressTxExtra(tx, BLOCK_MAJOR_VERSION_11, false, &error));
}

}
