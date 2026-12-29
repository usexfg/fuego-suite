// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free & open source software distributed in the hope
// it will be useful, but WITHOUT ANY WARRANTY; without even an
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You may redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>

#include "Common/ObserverManager.h"

namespace {

struct Listener {
  virtual ~Listener() = default;
  virtual void called(int value) { onCall(value); }
  std::function<void(int)> onCall = [](int) {};
};

using Listeners = Tools::ObserverManager<Listener>;

constexpr auto LONG_ENOUGH_TO_NOTICE = std::chrono::milliseconds(200);

}  // namespace

TEST(ObserverManagerTest, RemovalWaitsForTheCallThatIsRunning) {
  Listeners listeners;
  Listener slow;
  std::promise<void> entered;
  std::promise<void> release;
  std::atomic<bool> finished{false};
  slow.onCall = [&](int) {
    entered.set_value();
    release.get_future().wait();
    finished = true;
  };
  listeners.add(&slow);

  std::thread notifier([&] { listeners.notify(&Listener::called, 1); });
  entered.get_future().wait();
  auto removal = std::async(std::launch::async, [&] {
    listeners.removeAndWait(&slow);
    return finished.load();
  });
  EXPECT_EQ(std::future_status::timeout, removal.wait_for(LONG_ENOUGH_TO_NOTICE));
  release.set_value();
  EXPECT_TRUE(removal.get());
  notifier.join();
}

TEST(ObserverManagerTest, RemovalDoesNotWaitForAnotherListenersCall) {
  Listeners listeners;
  Listener slow;
  Listener idle;
  std::promise<void> entered;
  std::promise<void> release;
  slow.onCall = [&](int) {
    entered.set_value();
    release.get_future().wait();
  };
  listeners.add(&slow);
  listeners.add(&idle);

  std::thread notifier([&] { listeners.notify(&Listener::called, 1); });
  entered.get_future().wait();
  listeners.removeAndWait(&idle);
  release.set_value();
  notifier.join();
}

TEST(ObserverManagerTest, AListenerCanRemoveItselfInsideItsOwnCall) {
  Listeners listeners;
  Listener once;
  int calls = 0;
  once.onCall = [&](int) {
    ++calls;
    listeners.removeAndWait(&once);
  };
  listeners.add(&once);
  listeners.notify(&Listener::called, 1);
  listeners.notify(&Listener::called, 1);
  EXPECT_EQ(1, calls);
}

TEST(ObserverManagerTest, AListenerRemovedDuringARoundIsNotCalledInIt) {
  Listeners listeners;
  Listener first;
  Listener second;
  int secondCalls = 0;
  first.onCall = [&](int) { listeners.remove(&second); };
  second.onCall = [&](int) { ++secondCalls; };
  listeners.add(&first);
  listeners.add(&second);
  listeners.notify(&Listener::called, 1);
  EXPECT_EQ(0, secondCalls);
}

TEST(ObserverManagerTest, ACallThatThrowsDoesNotBlockRemoval) {
  Listeners listeners;
  Listener failing;
  failing.onCall = [](int) { throw std::runtime_error("listener failed"); };
  listeners.add(&failing);
  std::thread notifier([&] {
    EXPECT_THROW(listeners.notify(&Listener::called, 1), std::runtime_error);
  });
  notifier.join();
  listeners.removeAndWait(&failing);
}

TEST(ObserverManagerTest, AListenerMayBeDestroyedRightAfterRemoval) {
  Listeners listeners;
  std::atomic<bool> stop{false};
  std::thread notifier([&] {
    while (!stop) listeners.notify(&Listener::called, 7);
  });
  int wrongValues = 0;
  for (int i = 0; i < 20000; ++i) {
    auto shortLived = std::make_unique<Listener>();
    std::atomic<int> seen{7};
    shortLived->onCall = [&seen](int value) { seen = value; };
    listeners.add(shortLived.get());
    listeners.removeAndWait(shortLived.get());
    if (seen != 7) ++wrongValues;
  }
  stop = true;
  notifier.join();
  EXPECT_EQ(0, wrongValues);
}
