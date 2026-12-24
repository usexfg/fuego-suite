#include <chrono>
#include <cstdio>
#include <string>

#include "Rpc/ScanTurns.h"

using CryptoNote::ScanTurns;
using namespace std::chrono_literals;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("FAIL: %s\n", what.c_str());
  }
}

static std::string crowd(int i) { return "crowd" + std::to_string(i); }

// The worst order for the lone searcher: the moment a search ends, every other id
// of the crowd asks before it does.
static int turnsUntilServed(int crowdSize) {
  ScanTurns turns;
  ScanTurns::Clock::time_point now{};
  check(!turns.mustWait(crowd(0), now), "an idle address is served at once");
  turns.rest(now + 100ms);
  for (int i = 1; i <= static_cast<int>(ScanTurns::MAX_WAITING); ++i) turns.mustWait(crowd(i), now);
  int next = 1;
  for (int turn = 1; turn <= 2000; ++turn) {
    for (int step = 0; step < 3; ++step) {
      now += 25ms;
      for (int i = 0; i < crowdSize; ++i) turns.mustWait(crowd(i), now);
      if (!turns.mustWait("lone", now)) return turn;
    }
    now += 26ms;
    bool served = false;
    for (int k = 0; k < crowdSize && !served; ++k, ++next) served = !turns.mustWait(crowd(next % crowdSize), now);
    if (served) turns.rest(now + 100ms);
    for (int i = 0; i < crowdSize; ++i) turns.mustWait(crowd((next + i) % crowdSize), now);
  }
  return 0;
}

static void testALoneSearcherIsServedBesideAFullQueue() {
  for (int crowdSize : {17, 40, 200}) {
    const int turns = turnsUntilServed(crowdSize);
    check(turns > 0, "the lone searcher is served beside " + std::to_string(crowdSize) + " ids");
  }
}

static void testWaitingIdsAreServedInTheOrderTheyAsked() {
  ScanTurns turns;
  ScanTurns::Clock::time_point now{};
  check(!turns.mustWait("a", now), "the first is served");
  turns.rest(now + 100ms);
  check(turns.mustWait("b", now) && turns.mustWait("c", now), "others wait while it rests");
  now += 100ms;
  check(turns.mustWait("c", now), "a later one does not pass an earlier one");
  check(!turns.mustWait("b", now) && !turns.mustWait("c", now), "each in its turn");
}

static void testAnIdThatStopsAskingLosesItsPlace() {
  ScanTurns turns;
  ScanTurns::Clock::time_point now{};
  turns.mustWait("a", now);
  turns.rest(now + 100ms);
  turns.mustWait("b", now);
  turns.mustWait("c", now);
  turns.mustWait("c", now + 400ms);
  check(!turns.mustWait("c", now + 700ms), "half a second without a request after the rest gives up the place");
}

int main() {
  testALoneSearcherIsServedBesideAFullQueue();
  testWaitingIdsAreServedInTheOrderTheyAsked();
  testAnIdThatStopsAskingLosesItsPlace();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
