#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

namespace CryptoNote {

// Epoch reports are numbered from 1; the newest closed epoch is numbered totalEpochs.
// (get_fee_pool_info's current_epoch_number is different: it is height / epochDuration, the 0-based
// epoch still in progress, so it equals the newest closed epoch's number only by coincidence.)
constexpr uint32_t EPOCH_HISTORY_DEFAULT_COUNT = 10;
constexpr uint32_t EPOCH_HISTORY_MAX_COUNT = 100;
constexpr uint64_t EPOCH_HISTORY_FIRST_EPOCH_NUMBER = 1;

// The epoch numbers get_epoch_history returns, newest first. A count of 0 means the default; a count
// above the maximum is clamped. Epochs without a stored report are skipped, so fewer than `count`
// numbers can come back.
inline std::vector<uint64_t> epochHistoryWindow(uint64_t totalEpochs, uint32_t requestedCount,
                                                const std::function<bool(uint64_t)>& hasReport) {
  std::vector<uint64_t> numbers;
  if (totalEpochs == 0) return numbers;

  const uint32_t count = requestedCount == 0 ? EPOCH_HISTORY_DEFAULT_COUNT : std::min(requestedCount, EPOCH_HISTORY_MAX_COUNT);
  const uint64_t oldestEpoch = totalEpochs >= count ? totalEpochs - count + EPOCH_HISTORY_FIRST_EPOCH_NUMBER
                                                    : EPOCH_HISTORY_FIRST_EPOCH_NUMBER;
  for (uint64_t n = totalEpochs; numbers.size() < count; --n) {
    if (hasReport(n)) numbers.push_back(n);
    if (n == oldestEpoch) break;
  }
  return numbers;
}

}  // namespace CryptoNote
