#include "FuegoCostIndex.h"

#include <algorithm>
#include <limits>
#include <typeinfo>

#include "Common/Int128.h"
#include "CryptoNoteConfig.h"
#include "TransactionExtra.h"

namespace CryptoNote {
namespace {

constexpr std::array<uint32_t, FuegoCostIndex::COMMODITY_COUNT> BASELINES = {
    parameters::FCI_BASELINE_POWER,
    parameters::FCI_BASELINE_MILK,
    parameters::FCI_BASELINE_BREAD,
    parameters::FCI_BASELINE_EGGS,
    parameters::FCI_BASELINE_GAS,
    parameters::FCI_BASELINE_RICE,
    parameters::FCI_BASELINE_BEEF};

constexpr std::array<uint32_t, FuegoCostIndex::COMMODITY_COUNT> WEIGHTS = {
    parameters::FCI_WEIGHT_POWER,
    parameters::FCI_WEIGHT_MILK,
    parameters::FCI_WEIGHT_BREAD,
    parameters::FCI_WEIGHT_EGGS,
    parameters::FCI_WEIGHT_GAS,
    parameters::FCI_WEIGHT_RICE,
    parameters::FCI_WEIGHT_BEEF};

constexpr bool baselinesFitTwelveBits() {
  for (size_t i = 0; i < BASELINES.size(); ++i)
    if (BASELINES[i] == 0 || BASELINES[i] >= (1u << 12)) return false;
  return true;
}

// Seven 12-bit baselines: denominator < 2^84, denominator / baseline < 2^72.
// Weights total 100 < 2^7 and a quarter has < 2^5 epochs, so the numerator is
// < 2^116 for summed UINT32_MAX prices, < 2^124 times the reference; the
// doubled remainder of the quarter's division stays < 2^97.
static_assert(FuegoCostIndex::COMMODITY_COUNT == 7 && baselinesFitTwelveBits() &&
                  parameters::FCI_HEARTHSTONE_INITIAL_CENTS < (1u << 8) &&
                  parameters::FCI_INDEX_SCALE < (1u << 7) &&
                  parameters::FCI_EPOCHS_PER_QUARTER < (1u << 5),
              "FCI exact arithmetic must fit 128 bits");

uint64_t roundHalfUp(uint128_t numerator, uint128_t denominator) {
  const uint128_t quotient = numerator / denominator;
  const uint128_t remainder = numerator - quotient * denominator;
  return static_cast<uint64_t>(quotient) + (remainder * 2 >= denominator ? 1 : 0);
}

constexpr uint8_t ALL_COMMODITIES_MASK =
    (1u << FuegoCostIndex::COMMODITY_COUNT) - 1u;

static_assert(parameters::FCI_WEIGHT_POWER + parameters::FCI_WEIGHT_GAS +
                  parameters::FCI_WEIGHT_RICE + parameters::FCI_WEIGHT_MILK +
                  parameters::FCI_WEIGHT_BREAD + parameters::FCI_WEIGHT_EGGS +
                  parameters::FCI_WEIGHT_BEEF == 100,
              "FCI weights must total 100");
static_assert(parameters::FCI_INDEX_SCALE == 100,
              "FCI index par must equal the weight total");
static_assert(parameters::FCI_EPOCHS_PER_QUARTER > 0,
              "FCI quarter must include at least one epoch");
static_assert(parameters::FCI_MAX_EPOCH_PRICE_MOVE_BPS > 0 &&
                  parameters::FCI_MAX_EPOCH_PRICE_MOVE_BPS < 10000,
              "FCI epoch price move must be between 0 and 100%");
constexpr uint64_t BPS = 10000;
constexpr uint8_t ENERGY_MASK = (1u << 0) | (1u << 4);
constexpr uint8_t FOOD_MASK = ALL_COMMODITIES_MASK & ~ENERGY_MASK;

}

FuegoCostIndex::FuegoCostIndex() {
  reset();
}

void FuegoCostIndex::reset() {
  m_medianPrices = BASELINES;
  m_lastQuorumEpochs.fill(0);
  m_indexCents = parameters::FCI_INDEX_SCALE;
  m_hearthstoneCents = parameters::FCI_HEARTHSTONE_INITIAL_CENTS;
  m_quarterPriceSums.fill(0);
  m_quarterEpochs = 0;
  clearEpochVotes();
}

FuegoCostIndex::Snapshot FuegoCostIndex::snapshot() const {
  return {m_medianPrices, m_lastQuorumEpochs, m_indexCents, m_hearthstoneCents,
          m_quarterPriceSums, m_quarterEpochs};
}

void FuegoCostIndex::restore(const Snapshot& state) {
  m_medianPrices = state.medianPrices;
  m_lastQuorumEpochs = state.lastQuorumEpochs;
  m_indexCents = state.indexCents;
  m_hearthstoneCents = state.hearthstoneCents;
  m_quarterPriceSums = state.quarterPriceSums;
  m_quarterEpochs = state.quarterEpochs;
  clearEpochVotes();
}

bool FuegoCostIndex::decodeVote(const std::vector<uint8_t>& extra,
                                uint8_t& presentMask, BasketValues& values) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(extra, fields)) return false;

  const TransactionExtraMinerBasketVote* basket = nullptr;
  for (const auto& field : fields) {
    if (field.type() != typeid(TransactionExtraMinerBasketVote)) continue;
    if (basket != nullptr) return false;
    basket = &boost::get<TransactionExtraMinerBasketVote>(field);
  }
  if (basket == nullptr || basket->present_mask == 0 ||
      (basket->present_mask & ~ALL_COMMODITIES_MASK) != 0) {
    return false;
  }

  presentMask = basket->present_mask;
  values = {basket->power, basket->milk, basket->bread, basket->eggs,
            basket->gas, basket->rice, basket->beef};
  for (size_t i = 0; i < COMMODITY_COUNT; ++i) {
    if ((presentMask & (1u << i)) != 0 && values[i] == 0) return false;
  }
  return true;
}

bool FuegoCostIndex::addCoinbaseVote(const std::vector<uint8_t>& extra) {
  uint8_t presentMask = 0;
  BasketValues values{};
  if (!decodeVote(extra, presentMask, values)) return false;

  for (size_t i = 0; i < COMMODITY_COUNT; ++i) {
    if ((presentMask & (1u << i)) != 0) m_epochVotes[i].push_back(values[i]);
  }
  return true;
}

bool FuegoCostIndex::removeCoinbaseVote(const std::vector<uint8_t>& extra) {
  uint8_t presentMask = 0;
  BasketValues values{};
  if (!decodeVote(extra, presentMask, values)) return false;

  for (size_t i = 0; i < COMMODITY_COUNT; ++i) {
    if ((presentMask & (1u << i)) == 0) continue;
    if (m_epochVotes[i].empty() || m_epochVotes[i].back() != values[i])
      return false;
  }
  for (size_t i = 0; i < COMMODITY_COUNT; ++i) {
    if ((presentMask & (1u << i)) != 0) m_epochVotes[i].pop_back();
  }
  return true;
}

uint32_t FuegoCostIndex::trimmedMedian(std::vector<uint32_t> values) {
  std::sort(values.begin(), values.end());
  const size_t trimCount = values.size() * parameters::FCI_TRIM_PCT / 100;
  const size_t first = trimCount;
  const size_t last = values.size() - trimCount;
  const size_t count = last - first;
  const size_t middle = first + count / 2;
  if ((count & 1u) != 0) return values[middle];
  return values[middle - 1] + (values[middle] - values[middle - 1]) / 2;
}

uint32_t FuegoCostIndex::highestNextPrice(uint32_t price) {
  const uint64_t step = std::max<uint64_t>(
      1, uint64_t(price) * parameters::FCI_MAX_EPOCH_PRICE_MOVE_BPS / BPS);
  return static_cast<uint32_t>(std::min<uint64_t>(
      std::numeric_limits<uint32_t>::max(), price + step));
}

// Divides by 1 + limit, not multiplies by 1 - limit, so that every move can be
// undone in full by the next epoch.
uint32_t FuegoCostIndex::lowestNextPrice(uint32_t price) {
  if (price <= 1) return 1;
  const uint64_t divisor = BPS + parameters::FCI_MAX_EPOCH_PRICE_MOVE_BPS;
  const uint64_t divided = (uint64_t(price) * BPS + divisor - 1) / divisor;
  return static_cast<uint32_t>(std::max<uint64_t>(
      1, std::min<uint64_t>(price - 1, divided)));
}

FuegoCostIndex::PriceSums FuegoCostIndex::currentPrices() const {
  PriceSums prices{};
  std::copy(m_medianPrices.begin(), m_medianPrices.end(), prices.begin());
  return prices;
}

FuegoCostIndex::Fraction FuegoCostIndex::exactIndex(const PriceSums& prices) {
  // Each category contributes price/baseline, so the unit of a vote cancels
  // against the unit of its baseline. That is what lets power sit on a
  // milli-USD grid while the other six sit on a cent grid without the index
  // needing to know the difference.
  Fraction index{0, 1};
  for (size_t i = 0; i < COMMODITY_COUNT; ++i)
    index.denominator = index.denominator * BASELINES[i];
  for (size_t i = 0; i < COMMODITY_COUNT; ++i) {
    index.numerator += uint128_t(prices[i]) * WEIGHTS[i] *
                       (index.denominator / BASELINES[i]);
  }
  return index;
}

uint8_t FuegoCostIndex::freshMaskInQuarter(uint64_t completedEpochs) const {
  if (completedEpochs < parameters::FCI_EPOCHS_PER_QUARTER) return 0;
  const uint64_t windowFloor =
      completedEpochs - parameters::FCI_EPOCHS_PER_QUARTER;
  uint8_t fresh = 0;
  for (size_t i = 0; i < COMMODITY_COUNT; ++i)
    if (m_lastQuorumEpochs[i] > windowFloor) fresh |= static_cast<uint8_t>(1u << i);
  return fresh;
}

void FuegoCostIndex::clearEpochVotes() {
  for (auto& votes : m_epochVotes) votes.clear();
}

FuegoCostIndex::EpochTally FuegoCostIndex::closeEpoch(
    uint64_t completedEpochs, uint8_t blockMajorVersion,
    uint32_t epochBlocks) {
  EpochTally tally{};
  const uint32_t quorum = minimumQuorumForEpoch(epochBlocks);

  for (size_t i = 0; i < COMMODITY_COUNT; ++i) {
    const size_t count = m_epochVotes[i].size();
    tally.voteCounts[i] = count > std::numeric_limits<uint32_t>::max()
        ? std::numeric_limits<uint32_t>::max()
        : static_cast<uint32_t>(count);
    if (count >= quorum && quorum > 0) {
      const uint32_t accepted = m_medianPrices[i];
      m_medianPrices[i] = std::max(
          lowestNextPrice(accepted),
          std::min(highestNextPrice(accepted), trimmedMedian(m_epochVotes[i])));
      m_lastQuorumEpochs[i] = completedEpochs;
    }
  }

  const Fraction index = exactIndex(currentPrices());
  m_indexCents = roundHalfUp(index.numerator, index.denominator);
  tally.referenceUpdated = false;

  if (blockMajorVersion >= BLOCK_MAJOR_VERSION_11) {
    for (size_t i = 0; i < COMMODITY_COUNT; ++i)
      m_quarterPriceSums[i] += m_medianPrices[i];
    ++m_quarterEpochs;
  }

  const bool quarterEnds =
      completedEpochs % parameters::FCI_EPOCHS_PER_QUARTER == 0;
  const bool quarterBoundary = quarterEnds && completedEpochs > 0 &&
      blockMajorVersion >= BLOCK_MAJOR_VERSION_12;

  const uint8_t fresh = freshMaskInQuarter(completedEpochs);
  if (quarterBoundary && (fresh & ENERGY_MASK) != 0 && (fresh & FOOD_MASK) != 0) {
    const Fraction summed = exactIndex(m_quarterPriceSums);
    const uint64_t targetReference = roundHalfUp(
        uint128_t(parameters::FCI_HEARTHSTONE_INITIAL_CENTS) * summed.numerator,
        summed.denominator * parameters::FCI_INDEX_SCALE * m_quarterEpochs);
    const uint64_t maxChange = static_cast<uint64_t>(
        (uint128_t(m_hearthstoneCents) *
         parameters::FCI_MAX_QUARTERLY_DRIFT_BPS) /
        10000);
    if (targetReference > m_hearthstoneCents) {
      const uint64_t difference = targetReference - m_hearthstoneCents;
      if (difference > maxChange) {
        m_hearthstoneCents += maxChange;
        tally.referenceUpdated = maxChange > 0;
      } else {
        m_hearthstoneCents = targetReference;
        tally.referenceUpdated = difference > 0;
      }
    } else if (m_hearthstoneCents > targetReference) {
      const uint64_t difference = m_hearthstoneCents - targetReference;
      if (difference > maxChange) {
        m_hearthstoneCents -= maxChange;
        tally.referenceUpdated = maxChange > 0;
      } else {
        m_hearthstoneCents = targetReference;
        tally.referenceUpdated = difference > 0;
      }
    }
  }

  if (quarterEnds) {
    m_quarterPriceSums.fill(0);
    m_quarterEpochs = 0;
  }

  clearEpochVotes();
  tally.medianPrices = m_medianPrices;
  tally.indexCents = m_indexCents;
  tally.hearthstoneCents = m_hearthstoneCents;
  return tally;
}

uint64_t FuegoCostIndex::indexCents() const {
  return m_indexCents;
}

uint64_t FuegoCostIndex::hearthstoneCents() const {
  return m_hearthstoneCents;
}

uint32_t FuegoCostIndex::minimumQuorumForEpoch(uint32_t epochBlocks) {
  if (epochBlocks == 0) return 0;
  const uint64_t numerator = uint64_t(parameters::FCI_MIN_QUORUM) * epochBlocks;
  const uint64_t scaledQuorum =
      (numerator + parameters::FCI_EPOCH_BLOCKS - 1) /
      parameters::FCI_EPOCH_BLOCKS;
  return static_cast<uint32_t>(
      std::min<uint64_t>(epochBlocks, std::max<uint64_t>(1, scaledQuorum)));
}

}
