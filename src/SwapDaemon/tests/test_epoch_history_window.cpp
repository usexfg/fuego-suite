// get_epoch_history window: epoch reports are numbered from 1 and the newest closed epoch is totalEpochs.
#include "../../Rpc/EpochHistoryWindow.h"

#include <cstdio>
#include <string>

using CryptoNote::epochHistoryWindow;

static int g_checks = 0;
static int g_failures = 0;
static void check(bool cond, const std::string& what) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    std::printf("FAIL: %s\n", what.c_str());
  }
}

static const auto everyEpochHasAReport = [](uint64_t) { return true; };

int main() {
  check(epochHistoryWindow(0, 10, everyEpochHasAReport).empty(), "no closed epoch gives an empty window");

  {
    const auto w = epochHistoryWindow(1, 10, everyEpochHasAReport);
    check(w.size() == 1 && w[0] == 1, "the first epoch is epoch 1, not 0");
  }
  {
    const auto w = epochHistoryWindow(7, 10, everyEpochHasAReport);
    check(w.size() == 7 && w.front() == 7 && w.back() == 1, "fewer closed epochs than the count: 7 down to 1");
  }
  {
    const auto w = epochHistoryWindow(50, 10, everyEpochHasAReport);
    check(w.size() == 10, "a 10 report window holds 10 epochs");
    check(!w.empty() && w.front() == 50, "the newest closed epoch (totalEpochs) leads the window");
    check(!w.empty() && w.back() == 41, "the oldest epoch of a 10 window is totalEpochs - 9");
    bool descending = true;
    for (size_t i = 1; i < w.size(); ++i) descending = descending && w[i] == w[i - 1] - 1;
    check(descending, "epochs are listed newest first with no gaps");
  }
  {
    const auto w = epochHistoryWindow(50, 10, everyEpochHasAReport);
    check(epochHistoryWindow(50, 0, everyEpochHasAReport) == w, "a count of 0 means the default of 10");
  }
  {
    const auto w = epochHistoryWindow(500, 1000, everyEpochHasAReport);
    check(w.size() == 100 && w.front() == 500 && w.back() == 401, "a count above the maximum is clamped to 100");
  }
  {
    const auto w = epochHistoryWindow(10, 10, everyEpochHasAReport);
    check(w.size() == 10 && w.back() == 1, "a count equal to the total reaches epoch 1");
  }
  {
    const auto w = epochHistoryWindow(10, 3, [](uint64_t n) { return n != 9; });
    check(w.size() == 2 && w[0] == 10 && w[1] == 8, "an epoch without a stored report is skipped and the window does not widen");
  }

  std::printf("test_epoch_history_window: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
