#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include <boost/multiprecision/cpp_int.hpp>
#include <random>

#include "gtest/gtest.h"

#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/FuegoCostIndex.h"
#include "CryptoNoteCore/TransactionExtra.h"

using namespace CryptoNote;

namespace {

using Basket = std::array<uint32_t, FuegoCostIndex::COMMODITY_COUNT>;

// Index order matches the vote struct: power, milk, bread, eggs, gas, rice, beef.
constexpr size_t POWER = 0;
constexpr size_t MILK = 1;
constexpr size_t BREAD = 2;
constexpr size_t EGGS = 3;
constexpr size_t GAS = 4;
constexpr size_t RICE = 5;
constexpr size_t BEEF = 6;

// Every category bit set.
constexpr uint8_t ALL = 0x7f;
// The five categories that existed before rice was added.
constexpr uint8_t PRE_RICE = 0x1f;

std::vector<uint8_t> makeVote(uint8_t mask, const Basket& prices) {
  TransactionExtraMinerBasketVote vote{};
  vote.present_mask = mask;
  vote.power = prices[POWER];
  vote.milk = prices[MILK];
  vote.bread = prices[BREAD];
  vote.eggs = prices[EGGS];
  vote.gas = prices[GAS];
  vote.rice = prices[RICE];
  vote.beef = prices[BEEF];
  std::vector<uint8_t> extra;
  EXPECT_TRUE(addMinerBasketVoteToExtra(extra, vote));
  return extra;
}

Basket baselinePrices() {
  return {parameters::FCI_BASELINE_POWER, parameters::FCI_BASELINE_MILK,
          parameters::FCI_BASELINE_BREAD, parameters::FCI_BASELINE_EGGS,
          parameters::FCI_BASELINE_GAS, parameters::FCI_BASELINE_RICE,
          parameters::FCI_BASELINE_BEEF};
}

Basket doubledPrices() {
  Basket prices = baselinePrices();
  for (auto& price : prices) price *= 2;
  return prices;
}

// A basket where only the listed categories carry a price. The caller pairs
// this with a mask containing exactly those bits.
Basket onlyAt(std::initializer_list<std::pair<size_t, uint32_t>> entries) {
  Basket prices{};
  for (const auto& entry : entries) prices[entry.first] = entry.second;
  return prices;
}

void addRepeatedVotes(FuegoCostIndex& index, uint32_t count, uint8_t mask,
                      const Basket& prices) {
  const auto extra = makeVote(mask, prices);
  for (uint32_t vote = 0; vote < count; ++vote)
    EXPECT_TRUE(index.addCoinbaseVote(extra));
}

void addRepeatedVotes(FuegoCostIndex& index, uint32_t count,
                      const Basket& prices) {
  addRepeatedVotes(index, count, ALL, prices);
}

// Fourteen epochs toward a price up to double or half the baseline, so that the
// caller's next epoch lands on it. Epoch 0 leaves the quarter's freshness alone.
void approach(FuegoCostIndex& index, uint8_t mask, const Basket& prices) {
  for (int epoch = 0; epoch < 14; ++epoch) {
    addRepeatedVotes(index, 4, mask, prices);
    index.closeEpoch(0, BLOCK_MAJOR_VERSION_11, 10);
  }
}

}  // namespace

TEST(FuegoCostIndexTest, StartsAtTheConfiguredBasketAndReference) {
  FuegoCostIndex index;

  EXPECT_EQ(parameters::FCI_INDEX_SCALE, index.indexCents());
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS,
            index.hearthstoneCents());

  const auto tally = index.closeEpoch(1, BLOCK_MAJOR_VERSION_11,
                                      parameters::FCI_EPOCH_BLOCKS);
  EXPECT_EQ(parameters::FCI_INDEX_SCALE, tally.indexCents);
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS,
            tally.hearthstoneCents);
}

// The basket and the reference are integers, but not all on the same grid:
// five categories are cents per retail unit, power is milli-USD per kWh. If
// power ever drops back to a cent grid, a $0.196/kWh reading starts
// quantising into 5% steps and the index inherits that noise.
TEST(FuegoCostIndexTest, BasketBaselinesSitOnTheirIntegerGrids) {
  EXPECT_EQ(parameters::FCI_BASELINE_POWER, 194U); // $0.194/kWh, milli-USD
  EXPECT_EQ(parameters::FCI_BASELINE_GAS, 411U);   // $4.11/gal
  EXPECT_EQ(parameters::FCI_BASELINE_MILK, 419U);  // $4.19/gal
  EXPECT_EQ(parameters::FCI_BASELINE_BREAD, 413U); // $4.13/kg
  EXPECT_EQ(parameters::FCI_BASELINE_BEEF, 3072U); // $30.72/kg sirloin
  EXPECT_EQ(parameters::FCI_BASELINE_EGGS, 230U);  // $2.30/dozen
  EXPECT_EQ(parameters::FCI_BASELINE_RICE, 246U);  // $2.46/kg
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS, 158U);
}

TEST(FuegoCostIndexTest, WeightsCoverSevenCategoriesAndTotalOneHundred) {
  EXPECT_EQ(7u, FuegoCostIndex::COMMODITY_COUNT);
  EXPECT_EQ(100u, parameters::FCI_WEIGHT_POWER +
                      parameters::FCI_WEIGHT_GAS +
                      parameters::FCI_WEIGHT_RICE +
                      parameters::FCI_WEIGHT_MILK +
                      parameters::FCI_WEIGHT_BREAD +
                      parameters::FCI_WEIGHT_EGGS +
                      parameters::FCI_WEIGHT_BEEF);
}

TEST(FuegoCostIndexTest, DoublingOnlyBeefMovesTheIndexByItsWeight) {
  FuegoCostIndex index;
  Basket prices = baselinePrices();
  prices[BEEF] *= 2;
  approach(index, ALL, prices);
  addRepeatedVotes(index, 4, prices);

  const auto tally = index.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10);
  EXPECT_EQ(5u, parameters::FCI_WEIGHT_BEEF);
  EXPECT_EQ(5u, parameters::FCI_WEIGHT_EGGS);
  EXPECT_EQ(105u, tally.indexCents);
}

TEST(FuegoCostIndexTest, ScalesQuorumToTheNetworkEpochLength) {
  EXPECT_EQ(351, FuegoCostIndex::minimumQuorumForEpoch(900));
  EXPECT_EQ(4, FuegoCostIndex::minimumQuorumForEpoch(10));
  EXPECT_EQ(0, FuegoCostIndex::minimumQuorumForEpoch(0));
}

TEST(FuegoCostIndexTest, TrimsOutliersAndCarriesCategoriesWithoutQuorum) {
  FuegoCostIndex index;
  for (uint32_t price : {10u, 190u, 200u, 210u, 1000u}) {
    const auto extra = makeVote(1u, onlyAt({{POWER, price}}));
    ASSERT_TRUE(index.addCoinbaseVote(extra));
  }

  const auto tally = index.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10);
  EXPECT_EQ(5, tally.voteCounts[POWER]);
  EXPECT_EQ(200, tally.medianPrices[POWER]);
  EXPECT_EQ(parameters::FCI_BASELINE_MILK, tally.medianPrices[MILK]);
  EXPECT_EQ(parameters::FCI_BASELINE_GAS, tally.medianPrices[GAS]);
  EXPECT_EQ(parameters::FCI_BASELINE_RICE, tally.medianPrices[RICE]);
}

TEST(FuegoCostIndexTest, RemovesTheLastVoteDuringAnIntraEpochRollback) {
  FuegoCostIndex index;
  const auto earlierVote = makeVote(1u, onlyAt({{POWER, 100}}));
  const auto lastVote = makeVote(1u, onlyAt({{POWER, 200}}));
  ASSERT_TRUE(index.addCoinbaseVote(earlierVote));
  ASSERT_TRUE(index.addCoinbaseVote(lastVote));

  EXPECT_TRUE(index.removeCoinbaseVote(lastVote));
  const auto tally = index.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10);
  EXPECT_EQ(1, tally.voteCounts[POWER]);
}

TEST(FuegoCostIndexTest, IgnoresDuplicateUnknownAndZeroValuedVotes) {
  FuegoCostIndex index;
  const Basket prices = onlyAt({{POWER, 120}});
  auto duplicate = makeVote(1u, prices);
  ASSERT_TRUE(addMinerBasketVoteToExtra(
      duplicate,
      TransactionExtraMinerBasketVote{1u, 120, 0, 0, 0, 0, 0}));
  EXPECT_FALSE(index.addCoinbaseVote(duplicate));

  // Bit 7 is outside the seven-category basket.
  EXPECT_FALSE(index.addCoinbaseVote(makeVote(0x80u, prices)));
  EXPECT_FALSE(index.addCoinbaseVote(makeVote(1u, Basket{})));

  const auto tally = index.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10);
  EXPECT_EQ(0, tally.voteCounts[POWER]);
  EXPECT_EQ(parameters::FCI_BASELINE_POWER, tally.medianPrices[POWER]);
}

// Rice was appended as mask bit 5 so that every five-category vote authored
// before the upgrade still serializes to the identical byte string. If this
// ever fails, old coinbases stop parsing and the chain splits.
TEST(FuegoCostIndexTest, FiveCategoryVotesDoNotCarryRiceOnTheWire) {
  const Basket prices = baselinePrices();

  TransactionExtraMinerBasketVote withoutRice{};
  withoutRice.present_mask = PRE_RICE;
  withoutRice.power = prices[POWER];
  withoutRice.milk = prices[MILK];
  withoutRice.bread = prices[BREAD];
  withoutRice.eggs = prices[EGGS];
  withoutRice.gas = prices[GAS];

  TransactionExtraMinerBasketVote withRice = withoutRice;
  withRice.rice = 99999;

  std::vector<uint8_t> encodedWithout;
  std::vector<uint8_t> encodedWith;
  ASSERT_TRUE(addMinerBasketVoteToExtra(encodedWithout, withoutRice));
  ASSERT_TRUE(addMinerBasketVoteToExtra(encodedWith, withRice));
  EXPECT_EQ(encodedWithout, encodedWith);
}

TEST(FuegoCostIndexTest, TalliesBeforeV12WithoutChangingTheReference) {
  FuegoCostIndex index;
  approach(index, ALL, doubledPrices());
  addRepeatedVotes(index, 4, doubledPrices());

  const auto tally = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                                      BLOCK_MAJOR_VERSION_11, 10);
  EXPECT_EQ(parameters::FCI_INDEX_SCALE * 2, tally.indexCents);
  EXPECT_FALSE(tally.referenceUpdated);
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS,
            tally.hearthstoneCents);
}

TEST(FuegoCostIndexTest, ChangesTheReferenceOnlyAtV12QuarterBoundaries) {
  FuegoCostIndex index;
  addRepeatedVotes(index, 4, doubledPrices());
  auto tally = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER - 1,
                                BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_FALSE(tally.referenceUpdated);
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS,
            tally.hearthstoneCents);

  addRepeatedVotes(index, 4, doubledPrices());
  tally = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                           BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_EQ(504u, parameters::FCI_MAX_QUARTERLY_DRIFT_BPS);
  const uint64_t allowedChange =
      parameters::FCI_HEARTHSTONE_INITIAL_CENTS *
      parameters::FCI_MAX_QUARTERLY_DRIFT_BPS / 10000;
  EXPECT_TRUE(tally.referenceUpdated);
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS + allowedChange,
            tally.hearthstoneCents);

  addRepeatedVotes(index, 4, doubledPrices());
  tally = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER + 1,
                           BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_FALSE(tally.referenceUpdated);
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS + allowedChange,
            tally.hearthstoneCents);
}

namespace {

uint8_t bits(std::initializer_list<size_t> categories) {
  uint8_t mask = 0;
  for (size_t category : categories) mask |= static_cast<uint8_t>(1u << category);
  return mask;
}

bool doubledVotesOpenTheGate(uint8_t mask) {
  FuegoCostIndex index;
  addRepeatedVotes(index, 4, mask, doubledPrices());
  return index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                          BLOCK_MAJOR_VERSION_12, 10).referenceUpdated;
}

bool gateWithMilkAt(uint64_t milkEpoch) {
  FuegoCostIndex index;
  addRepeatedVotes(index, 4, bits({MILK}), doubledPrices());
  index.closeEpoch(milkEpoch, BLOCK_MAJOR_VERSION_12, 10);
  addRepeatedVotes(index, 4, bits({GAS}), doubledPrices());
  return index.closeEpoch(2 * parameters::FCI_EPOCHS_PER_QUARTER,
                          BLOCK_MAJOR_VERSION_12, 10).referenceUpdated;
}

}  // namespace

TEST(FuegoCostIndexTest, OneEnergyAndOneFoodOpenTheGate) {
  EXPECT_TRUE(doubledVotesOpenTheGate(bits({GAS, MILK})));
  EXPECT_TRUE(doubledVotesOpenTheGate(bits({POWER, BEEF})));
  for (size_t food : {MILK, BREAD, EGGS, RICE, BEEF}) {
    EXPECT_TRUE(doubledVotesOpenTheGate(bits({POWER, food}))) << food;
    EXPECT_TRUE(doubledVotesOpenTheGate(bits({GAS, food}))) << food;
  }
}

TEST(FuegoCostIndexTest, OneGroupAloneLeavesTheGateShut) {
  EXPECT_FALSE(doubledVotesOpenTheGate(bits({POWER, GAS})));
  EXPECT_FALSE(doubledVotesOpenTheGate(bits({MILK, BREAD, EGGS, RICE, BEEF})));
}

TEST(FuegoCostIndexTest, AFoodOneEpochTooOldDoesNotCount) {
  EXPECT_FALSE(gateWithMilkAt(parameters::FCI_EPOCHS_PER_QUARTER));
  EXPECT_TRUE(gateWithMilkAt(parameters::FCI_EPOCHS_PER_QUARTER + 1));
}

TEST(FuegoCostIndexTest, AnUnvotedItemKeepsItsLastVotedPrice) {
  FuegoCostIndex index;
  approach(index, bits({BEEF}), doubledPrices());
  addRepeatedVotes(index, 4, bits({BEEF}), doubledPrices());
  index.closeEpoch(1, BLOCK_MAJOR_VERSION_12, 10);

  const auto tally = index.closeEpoch(2, BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_EQ(2 * parameters::FCI_BASELINE_BEEF, tally.medianPrices[BEEF]);
  EXPECT_EQ(105u, tally.indexCents);
}

// Gas 453 and milk 461 are the first whole vote units at least 10% up: the
// basket is 65 + 25*453/411 + 10*461/419 = 103.557, the target 163.62.
TEST(FuegoCostIndexTest, GasAndMilkTenPercentUpMoveTheWholeBasket) {
  FuegoCostIndex index;
  Basket prices = baselinePrices();
  prices[GAS] = 453;
  prices[MILK] = 461;
  approach(index, bits({GAS, MILK}), prices);
  addRepeatedVotes(index, 4, bits({GAS, MILK}), prices);

  const auto tally = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                                      BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_EQ(104u, tally.indexCents);
  EXPECT_EQ(164u, tally.hearthstoneCents);
}

// A category that stopped reporting must age out of the window rather than
// count forever.
TEST(FuegoCostIndexTest, CategoriesThatStaleOutBothDropOutOfTheGate) {
  FuegoCostIndex index;

  addRepeatedVotes(index, 4, ALL, doubledPrices());
  index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER - 1,
                   BLOCK_MAJOR_VERSION_12, 10);

  // Two quarters later every category last cleared quorum at epoch 17, which
  // is outside the trailing window, so the gate is closed.
  const auto tally = index.closeEpoch(
      2 * parameters::FCI_EPOCHS_PER_QUARTER, BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_FALSE(tally.referenceUpdated);
}

TEST(FuegoCostIndexTest, FreezesTheReferenceWhenTheQuarterHasNoFreshBasket) {
  FuegoCostIndex index;
  addRepeatedVotes(index, 4, doubledPrices());
  index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                   BLOCK_MAJOR_VERSION_12, 10);
  const uint64_t firstQuarterReference = index.hearthstoneCents();

  const auto staleTally = index.closeEpoch(
      2 * parameters::FCI_EPOCHS_PER_QUARTER,
      BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_FALSE(staleTally.referenceUpdated);
  EXPECT_EQ(firstQuarterReference, staleTally.hearthstoneCents);
}

TEST(FuegoCostIndexTest, CapsDownwardReferenceMovementAt504BasisPoints) {
  FuegoCostIndex index;
  Basket lowerPrices = baselinePrices();
  for (auto& price : lowerPrices) price /= 2;
  approach(index, ALL, lowerPrices);
  addRepeatedVotes(index, 4, lowerPrices);

  const auto tally = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                                      BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_EQ(parameters::FCI_INDEX_SCALE / 2, tally.indexCents);
  EXPECT_TRUE(tally.referenceUpdated);

  const uint64_t allowedChange =
      parameters::FCI_HEARTHSTONE_INITIAL_CENTS *
      parameters::FCI_MAX_QUARTERLY_DRIFT_BPS / 10000;
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS - allowedChange,
            tally.hearthstoneCents);
}

TEST(FuegoCostIndexTest, SnapshotRestoreReturnsThePriorEpochState) {
  FuegoCostIndex index;
  const auto beforeEpoch = index.snapshot();
  addRepeatedVotes(index, 4, doubledPrices());
  index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                   BLOCK_MAJOR_VERSION_12, 10);

  index.restore(beforeEpoch);
  EXPECT_EQ(parameters::FCI_INDEX_SCALE, index.indexCents());
  EXPECT_EQ(parameters::FCI_HEARTHSTONE_INITIAL_CENTS,
            index.hearthstoneCents());
}

// The quarterly gate reads per-category last-quorum epochs, so a reorg that
// rewinds an epoch boundary has to rewind that history too. Otherwise a
// replayed boundary would count categories from the abandoned branch.
TEST(FuegoCostIndexTest, SnapshotRestoreAlsoRewindsTheQuorumWindow) {
  FuegoCostIndex index;

  addRepeatedVotes(index, 4, 0x11u,
                   onlyAt({{POWER, parameters::FCI_BASELINE_POWER * 2},
                           {GAS, parameters::FCI_BASELINE_GAS * 2}}));
  index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER - 1,
                   BLOCK_MAJOR_VERSION_12, 10);

  const auto beforeBoundary = index.snapshot();
  auto tallied = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                                  BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_FALSE(tallied.referenceUpdated);

  // Restore, then let a third category report inside the same window. The
  // gate must see three fresh categories, which can only happen if the two
  // earlier ones survive the restore.
  index.restore(beforeBoundary);
  addRepeatedVotes(index, 4, 0x04u,
                   onlyAt({{BREAD, parameters::FCI_BASELINE_BREAD * 2}}));
  index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER - 1,
                   BLOCK_MAJOR_VERSION_12, 10);

  tallied = index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                             BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_TRUE(tallied.referenceUpdated);
}

TEST(FuegoCostIndexTest, SevenItemVoteWireBytesArePinned) {
  const Basket prices = {196, 411, 403, 227, 463, 246, 3072};
  const std::vector<uint8_t> expected = {
      0x38, 0x7f, 0xc4, 0x01, 0x9b, 0x03, 0x93, 0x03,
      0xe3, 0x01, 0xcf, 0x03, 0xf6, 0x01, 0x80, 0x18};
  EXPECT_EQ(expected, makeVote(ALL, prices));
}

namespace {

FuegoCostIndex::EpochTally closeQuarterAt(const Basket& prices,
                                          uint64_t startingReference) {
  FuegoCostIndex index;
  auto state = index.snapshot();
  state.medianPrices = prices;
  state.lastQuorumEpochs.fill(parameters::FCI_EPOCHS_PER_QUARTER);
  state.hearthstoneCents = startingReference;
  index.restore(state);
  return index.closeEpoch(parameters::FCI_EPOCHS_PER_QUARTER,
                          BLOCK_MAJOR_VERSION_12, 10);
}

Basket withPrice(size_t category, uint32_t price) {
  Basket prices = baselinePrices();
  prices[category] = price;
  return prices;
}

}  // namespace

TEST(FuegoCostIndexTest, RoundsTheIndexAndTheTargetToNearest) {
  const auto par = closeQuarterAt(baselinePrices(), 158);
  EXPECT_EQ(100u, par.indexCents);
  EXPECT_EQ(158u, par.hearthstoneCents);

  const auto oneUnitLow = closeQuarterAt(withPrice(POWER, 193), 158);
  EXPECT_EQ(100u, oneUnitLow.indexCents);
  EXPECT_EQ(158u, oneUnitLow.hearthstoneCents);

  const auto onePercentUp =
      closeQuarterAt({196, 423, 417, 232, 415, 248, 3103}, 158);
  EXPECT_EQ(100u, parameters::FCI_INDEX_SCALE);
  EXPECT_EQ(101u, onePercentUp.indexCents);
  EXPECT_EQ(160u, onePercentUp.hearthstoneCents);
}

TEST(FuegoCostIndexTest, TargetComesFromTheExactValueNotTheRoundedIndex) {
  const auto tally = closeQuarterAt(withPrice(POWER, 197), 158);
  EXPECT_EQ(100u, tally.indexCents);
  EXPECT_EQ(159u, tally.hearthstoneCents);
}

TEST(FuegoCostIndexTest, ATieRoundsUp) {
  EXPECT_EQ(88u, closeQuarterAt(withPrice(RICE, 41), 158).indexCents);
}

TEST(FuegoCostIndexTest, LargestPricesDoNotOverflow) {
  Basket prices{};
  prices.fill(UINT32_MAX);
  FuegoCostIndex index;
  auto state = index.snapshot();
  state.medianPrices = prices;
  index.restore(state);
  const auto tally = index.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10);

  using boost::multiprecision::cpp_rational;
  const Basket baselines = baselinePrices();
  const std::array<uint32_t, 7> weights = {30, 10, 10, 5, 25, 15, 5};
  cpp_rational exact = 0;
  for (size_t i = 0; i < prices.size(); ++i)
    exact += cpp_rational(prices[i]) * weights[i] / baselines[i];
  const cpp_rational error = cpp_rational(tally.indexCents) - exact;
  EXPECT_LE(error, cpp_rational(1, 2));
  EXPECT_GE(error, cpp_rational(-1, 2));
}

TEST(FuegoCostIndexTest, MatchesExactArithmeticWithinHalfAUnitWithoutBias) {
  using boost::multiprecision::cpp_rational;
  const Basket baselines = baselinePrices();
  const std::array<uint32_t, 7> weights = {30, 10, 10, 5, 25, 15, 5};
  const cpp_rational half(1, 2);
  std::mt19937 random(20261225);
  double indexError = 0, targetError = 0;
  int misses = 0;
  constexpr int BASKETS = 100000;

  for (int n = 0; n < BASKETS; ++n) {
    Basket prices{};
    cpp_rational exact = 0;
    for (size_t i = 0; i < prices.size(); ++i) {
      const uint32_t spread = baselines[i] * 3 / 10;
      prices[i] = baselines[i] - spread + random() % (2 * spread + 1);
      exact += cpp_rational(prices[i]) * weights[i] / baselines[i];
    }
    const cpp_rational exactTarget = exact * 158 / 100;
    const uint64_t nearReference = static_cast<uint64_t>(
        boost::multiprecision::numerator(exactTarget) /
        boost::multiprecision::denominator(exactTarget));
    const auto tally = closeQuarterAt(prices, nearReference);

    const cpp_rational indexOff = cpp_rational(tally.indexCents) - exact;
    const cpp_rational targetOff =
        cpp_rational(tally.hearthstoneCents) - exactTarget;
    if (indexOff > half || indexOff < -half || targetOff > half ||
        targetOff < -half)
      ++misses;
    indexError += indexOff.convert_to<double>();
    targetError += targetOff.convert_to<double>();
  }

  EXPECT_EQ(0, misses);
  EXPECT_NEAR(0.0, indexError / BASKETS, 0.01);
  EXPECT_NEAR(0.0, targetError / BASKETS, 0.01);
}

namespace {

Basket acceptedAfterVote(FuegoCostIndex& index, uint8_t mask, const Basket& prices) {
  addRepeatedVotes(index, 4, mask, prices);
  return index.closeEpoch(1, BLOCK_MAJOR_VERSION_11, 10).medianPrices;
}

Basket allAt(uint32_t price) {
  Basket prices{};
  prices.fill(price);
  return prices;
}

boost::multiprecision::cpp_rational exactValue(const Basket& prices) {
  const Basket baselines = baselinePrices();
  const std::array<uint32_t, 7> weights = {30, 10, 10, 5, 25, 15, 5};
  boost::multiprecision::cpp_rational value = 0;
  for (size_t i = 0; i < prices.size(); ++i)
    value += boost::multiprecision::cpp_rational(prices[i]) * weights[i] / baselines[i];
  return value;
}

void expectReversibleStep(uint32_t price) {
  const uint32_t up = FuegoCostIndex::highestNextPrice(price);
  const uint32_t down = FuegoCostIndex::lowestNextPrice(price);
  ASSERT_GE(down, 1u) << price;
  if (price < UINT32_MAX) ASSERT_GT(up, price) << price;
  if (price > 1) ASSERT_LT(down, price) << price;
  ASSERT_LE(uint64_t(up - price), std::max<uint64_t>(1, price / 10)) << price;
  ASSERT_LE(uint64_t(price - down), std::max<uint64_t>(1, price / 10)) << price;
  for (uint32_t moved : {up, down}) {
    ASSERT_LE(FuegoCostIndex::lowestNextPrice(moved), price) << price << " via " << moved;
    ASSERT_GE(FuegoCostIndex::highestNextPrice(moved), price) << price << " via " << moved;
  }
}

}  // namespace

TEST(FuegoCostIndexTest, EveryOneEpochMoveCanBeUndoneInOneEpoch) {
  for (uint32_t price = 1; price <= 5000; ++price) expectReversibleStep(price);
  for (uint32_t below = 0; below <= 100; ++below) expectReversibleStep(UINT32_MAX - below);
  EXPECT_EQ(1u, FuegoCostIndex::lowestNextPrice(1));
  EXPECT_EQ(UINT32_MAX, FuegoCostIndex::highestNextPrice(UINT32_MAX));
}

TEST(FuegoCostIndexTest, AnAbsurdEpochIsOneStepAndTheNextHonestOneUndoesIt) {
  for (uint32_t absurd : {UINT32_MAX, 1u}) {
    FuegoCostIndex index;
    const Basket moved = acceptedAfterVote(index, ALL, allAt(absurd));
    for (size_t i = 0; i < moved.size(); ++i) {
      const uint32_t baseline = baselinePrices()[i];
      EXPECT_EQ(absurd == 1u ? FuegoCostIndex::lowestNextPrice(baseline)
                             : FuegoCostIndex::highestNextPrice(baseline), moved[i]) << i;
    }
    EXPECT_EQ(baselinePrices(), acceptedAfterVote(index, ALL, baselinePrices()));
  }
}

TEST(FuegoCostIndexTest, OneAbsurdEpochHasABoundedEffectOnTheIndex) {
  using boost::multiprecision::cpp_rational;
  const struct { uint8_t mask; cpp_rational most; } cases[] = {
      {bits({BEEF}), cpp_rational(1, 4)}, {bits({POWER}), cpp_rational(3, 2)}, {ALL, 5}};
  for (const auto& c : cases) {
    FuegoCostIndex index;
    const cpp_rational rise =
        exactValue(acceptedAfterVote(index, c.mask, allAt(UINT32_MAX))) - 100;
    EXPECT_GT(rise, 0);
    EXPECT_LE(rise, c.most);
  }
}

TEST(FuegoCostIndexTest, ATrueDoublingIsReachedInFifteenEpochsAndStays) {
  FuegoCostIndex index;
  for (int epoch = 1; epoch < 15; ++epoch) {
    const Basket accepted = acceptedAfterVote(index, ALL, doubledPrices());
    for (size_t i = 0; i < accepted.size(); ++i)
      EXPECT_LT(accepted[i], doubledPrices()[i]) << epoch << " " << i;
  }
  EXPECT_EQ(doubledPrices(), acceptedAfterVote(index, ALL, doubledPrices()));
  EXPECT_EQ(doubledPrices(), acceptedAfterVote(index, ALL, doubledPrices()));
}

TEST(FuegoCostIndexTest, EpochsWithoutQuorumSaveUpNoAllowance) {
  FuegoCostIndex index;
  for (int epoch = 1; epoch <= 10; ++epoch) {
    addRepeatedVotes(index, 3, ALL, doubledPrices());
    EXPECT_EQ(baselinePrices(),
              index.closeEpoch(epoch, BLOCK_MAJOR_VERSION_11, 10).medianPrices);
  }
  EXPECT_EQ(FuegoCostIndex::highestNextPrice(parameters::FCI_BASELINE_BEEF),
            acceptedAfterVote(index, ALL, doubledPrices())[BEEF]);
}

TEST(FuegoCostIndexTest, RollbackAcrossALimitedEpochEqualsReplay) {
  FuegoCostIndex index;
  acceptedAfterVote(index, ALL, doubledPrices());
  const auto before = index.snapshot();
  addRepeatedVotes(index, 4, allAt(UINT32_MAX));
  index.closeEpoch(2, BLOCK_MAJOR_VERSION_11, 10);
  const auto first = index.snapshot();

  index.restore(before);
  EXPECT_EQ(before.medianPrices, index.snapshot().medianPrices);
  addRepeatedVotes(index, 4, allAt(UINT32_MAX));
  index.closeEpoch(2, BLOCK_MAJOR_VERSION_11, 10);
  const auto replayed = index.snapshot();
  EXPECT_EQ(first.medianPrices, replayed.medianPrices);
  EXPECT_EQ(first.lastQuorumEpochs, replayed.lastQuorumEpochs);
  EXPECT_EQ(first.indexCents, replayed.indexCents);
  EXPECT_EQ(first.hearthstoneCents, replayed.hearthstoneCents);
  EXPECT_EQ(2u, replayed.lastQuorumEpochs[POWER]);
}

namespace {

using boost::multiprecision::cpp_int;
using boost::multiprecision::cpp_rational;

constexpr uint64_t QUARTER = parameters::FCI_EPOCHS_PER_QUARTER;

FuegoCostIndex::EpochTally voteAndClose(FuegoCostIndex& index, uint64_t epoch,
                                        const Basket& prices, uint8_t version,
                                        uint8_t mask = ALL) {
  addRepeatedVotes(index, 4, mask, prices);
  return index.closeEpoch(epoch, version, 10);
}

uint64_t roundedCents(const cpp_rational& value) {
  const cpp_rational shifted = value + cpp_rational(1, 2);
  return static_cast<uint64_t>(boost::multiprecision::numerator(shifted) /
                               boost::multiprecision::denominator(shifted));
}

// The reference model: averages the basket value of each epoch's accepted
// prices, without the index's sums.
struct QuarterModel {
  std::vector<cpp_rational> values;
  uint64_t reference = 158;

  void close(uint64_t epoch, const Basket& accepted) {
    values.push_back(exactValue(accepted));
    if (epoch % QUARTER != 0) return;
    cpp_rational total = 0;
    for (const auto& value : values) total += value;
    const uint64_t target = roundedCents(total / values.size() * 158 / 100);
    const uint64_t step = reference * 504 / 10000;
    reference = std::max(reference - step, std::min(reference + step, target));
    values.clear();
  }
};

Basket raised(uint32_t permille) {
  Basket prices = baselinePrices();
  for (auto& price : prices) price = (uint64_t(price) * (1000 + permille) + 500) / 1000;
  return prices;
}

FuegoCostIndex startingAt(const Basket& prices, uint64_t reference = 158) {
  FuegoCostIndex index;
  auto state = index.snapshot();
  state.medianPrices = prices;
  state.hearthstoneCents = reference;
  index.restore(state);
  return index;
}

void expectNoSums(const FuegoCostIndex& index) {
  EXPECT_EQ(FuegoCostIndex::PriceSums{}, index.snapshot().quarterPriceSums);
  EXPECT_EQ(0u, index.snapshot().quarterEpochs);
}

}  // namespace

TEST(FuegoCostIndexQuarterTest, OneFalseEpochMovesTheTargetByUnderOnePercent) {
  for (uint64_t falseEpoch : {uint64_t(1), QUARTER}) {
    FuegoCostIndex index;
    for (uint64_t epoch = 1; epoch <= QUARTER; ++epoch) {
      voteAndClose(index, epoch, epoch == falseEpoch ? allAt(UINT32_MAX) : baselinePrices(),
                   BLOCK_MAJOR_VERSION_12);
    }
    EXPECT_EQ(158u, index.hearthstoneCents()) << falseEpoch;
  }
}

TEST(FuegoCostIndexQuarterTest, ASteadyRiseGivesHalfThenTheFullLevel) {
  FuegoCostIndex index;
  QuarterModel model;
  for (uint64_t epoch = 1; epoch <= 2 * QUARTER; ++epoch) {
    const uint32_t permille = static_cast<uint32_t>(std::min(epoch, QUARTER) * 30 / QUARTER);
    model.close(epoch, voteAndClose(index, epoch, raised(permille),
                                    BLOCK_MAJOR_VERSION_12).medianPrices);
    EXPECT_EQ(model.reference, index.hearthstoneCents()) << epoch;
    if (epoch == QUARTER) EXPECT_EQ(160u, index.hearthstoneCents());
  }
  EXPECT_EQ(163u, index.hearthstoneCents());
}

TEST(FuegoCostIndexQuarterTest, MatchesTheReferenceModelOverRandomQuarters) {
  std::mt19937 random(20261228);
  FuegoCostIndex index;
  QuarterModel model;
  for (uint64_t epoch = 1; epoch <= 40 * QUARTER; ++epoch) {
    Basket prices = baselinePrices();
    for (auto& price : prices) price = price / 2 + random() % (price * 2);
    model.close(epoch, voteAndClose(index, epoch, prices, BLOCK_MAJOR_VERSION_12).medianPrices);
    ASSERT_EQ(model.reference, index.hearthstoneCents()) << epoch;
  }
}

TEST(FuegoCostIndexQuarterTest, AnItemWithoutQuorumCountsItsLastPriceEveryEpoch) {
  Basket start = baselinePrices();
  start[BEEF] *= 2;
  FuegoCostIndex index = startingAt(start, 166);
  for (uint64_t epoch = 1; epoch < QUARTER; ++epoch)
    voteAndClose(index, epoch, baselinePrices(), BLOCK_MAJOR_VERSION_12, bits({GAS, MILK}));
  EXPECT_EQ((QUARTER - 1) * start[BEEF], index.snapshot().quarterPriceSums[BEEF]);
  voteAndClose(index, QUARTER, baselinePrices(), BLOCK_MAJOR_VERSION_12, bits({GAS, MILK}));
  EXPECT_EQ(166u, index.hearthstoneCents());
}

TEST(FuegoCostIndexQuarterTest, AShortFirstQuarterDividesByTheEpochsItHas) {
  FuegoCostIndex index = startingAt(raised(30));
  for (uint64_t epoch = 2 * QUARTER - 9; epoch <= 2 * QUARTER - 7; ++epoch)
    index.closeEpoch(epoch, BLOCK_MAJOR_VERSION_10, 10);
  expectNoSums(index);
  for (uint64_t epoch = 2 * QUARTER - 6; epoch <= 2 * QUARTER; ++epoch)
    voteAndClose(index, epoch, raised(30), BLOCK_MAJOR_VERSION_12);
  EXPECT_EQ(163u, index.hearthstoneCents());
}

TEST(FuegoCostIndexQuarterTest, AQuarterThatMovesNothingStillStartsAfresh) {
  FuegoCostIndex shut = startingAt(raised(100));
  for (uint64_t epoch = 1; epoch <= QUARTER; ++epoch)
    voteAndClose(shut, epoch, raised(100), BLOCK_MAJOR_VERSION_12, bits({POWER, GAS}));
  EXPECT_EQ(158u, shut.hearthstoneCents());
  expectNoSums(shut);

  FuegoCostIndex v11 = startingAt(raised(100));
  for (uint64_t epoch = 1; epoch <= QUARTER; ++epoch)
    voteAndClose(v11, epoch, raised(100), BLOCK_MAJOR_VERSION_11);
  EXPECT_EQ(158u, v11.hearthstoneCents());
  expectNoSums(v11);
  for (uint64_t epoch = QUARTER + 1; epoch <= 2 * QUARTER; ++epoch)
    voteAndClose(v11, epoch, baselinePrices(), BLOCK_MAJOR_VERSION_12);
  EXPECT_EQ(158u, v11.hearthstoneCents());
}

TEST(FuegoCostIndexQuarterTest, AV12StartInMidQuarterAveragesTheWholeQuarter) {
  FuegoCostIndex index;
  for (uint64_t epoch = 1; epoch <= QUARTER; ++epoch) {
    const bool later = epoch > QUARTER / 2;
    voteAndClose(index, epoch, later ? raised(30) : baselinePrices(),
                 later ? BLOCK_MAJOR_VERSION_12 : BLOCK_MAJOR_VERSION_11);
  }
  EXPECT_EQ(160u, index.hearthstoneCents());
}

TEST(FuegoCostIndexQuarterTest, RestoreInMidQuarterThenReplayGivesTheSameState) {
  FuegoCostIndex index;
  for (uint64_t epoch = 1; epoch <= 5; ++epoch)
    voteAndClose(index, epoch, raised(30), BLOCK_MAJOR_VERSION_12);
  const auto before = index.snapshot();
  const auto run = [&] {
    for (uint64_t epoch = 6; epoch <= QUARTER + 3; ++epoch)
      voteAndClose(index, epoch, raised(30), BLOCK_MAJOR_VERSION_12);
    return index.snapshot();
  };
  const auto first = run();
  index.restore(before);
  EXPECT_EQ(before.quarterPriceSums, index.snapshot().quarterPriceSums);
  const auto replayed = run();
  EXPECT_EQ(first.quarterPriceSums, replayed.quarterPriceSums);
  EXPECT_EQ(3u, replayed.quarterEpochs);
  EXPECT_EQ(first.hearthstoneCents, replayed.hearthstoneCents);
}

TEST(FuegoCostIndexQuarterTest, AFullQuarterOfLargestPricesDoesNotOverflow) {
  const cpp_rational exact = exactValue(allAt(UINT32_MAX)) * 158 / 100;
  const uint64_t target = roundedCents(exact);
  FuegoCostIndex index = startingAt(allAt(UINT32_MAX), target - 1);
  auto state = index.snapshot();
  state.quarterPriceSums.fill((QUARTER - 1) * uint64_t(UINT32_MAX));
  state.quarterEpochs = QUARTER - 1;
  state.lastQuorumEpochs.fill(QUARTER);
  index.restore(state);
  index.closeEpoch(QUARTER, BLOCK_MAJOR_VERSION_12, 10);
  EXPECT_EQ(target, index.hearthstoneCents());
}
