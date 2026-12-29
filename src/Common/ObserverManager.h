// Copyright (c) 2017-2022 Fuego Developers
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2012-2018 The CryptoNote developers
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

#pragma once

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace Tools {

// The manager must outlive every notify that is running.
template<typename T>
class ObserverManager {
public:
  bool add(T* observer) {
    std::unique_lock<std::mutex> lock(m_observersMutex);
    auto it = std::find(m_observers.begin(), m_observers.end(), observer);
    if (m_observers.end() == it) {
      m_observers.push_back(observer);
      return true;
    } else {
      return false;
    }
  }

  bool remove(T* observer) {
    std::unique_lock<std::mutex> lock(m_observersMutex);

    auto it = std::find(m_observers.begin(), m_observers.end(), observer);
    if (m_observers.end() == it) {
      return false;
    } else {
      m_observers.erase(it);
      return true;
    }
  }

  // Once this returns, the observer may be destroyed. The caller must not hold a
  // lock that the observer's callbacks take, and two observers must not remove
  // each other from their own callbacks: both would wait forever.
  void removeAndWait(T* observer) {
    std::unique_lock<std::mutex> lock(m_observersMutex);
    m_observers.erase(std::remove(m_observers.begin(), m_observers.end(), observer), m_observers.end());
    m_callFinished.wait(lock, [&] { return !isCalledByAnotherThread(observer); });
  }

  void clear() {
    std::unique_lock<std::mutex> lock(m_observersMutex);
    m_observers.clear();
  }

  template<typename F, typename... Args>
  void notify(F notification, Args... args) {
    std::vector<T*> observersCopy;
    {
      std::unique_lock<std::mutex> lock(m_observersMutex);
      observersCopy = m_observers;
    }

    for (T* observer : observersCopy) {
      RunningCall call(*this, observer);
      if (call.isAllowed()) {
        (observer->*notification)(args...);
      }
    }
  }

private:
  using CallerAndObserver = std::pair<std::thread::id, T*>;

  class RunningCall {
  public:
    RunningCall(ObserverManager& manager, T* observer)
        : m_manager(manager), m_entry(std::this_thread::get_id(), observer) {
      std::unique_lock<std::mutex> lock(m_manager.m_observersMutex);
      const auto& registered = m_manager.m_observers;
      m_isAllowed = std::find(registered.begin(), registered.end(), observer) != registered.end();
      if (m_isAllowed) {
        m_manager.m_runningCalls.push_back(m_entry);
      }
    }

    ~RunningCall() {
      if (!m_isAllowed) return;
      std::unique_lock<std::mutex> lock(m_manager.m_observersMutex);
      auto& running = m_manager.m_runningCalls;
      running.erase(std::find(running.begin(), running.end(), m_entry));
      m_manager.m_callFinished.notify_all();
    }

    RunningCall(const RunningCall&) = delete;
    RunningCall& operator=(const RunningCall&) = delete;

    bool isAllowed() const { return m_isAllowed; }

  private:
    ObserverManager& m_manager;
    const CallerAndObserver m_entry;
    bool m_isAllowed;
  };

  bool isCalledByAnotherThread(T* observer) const {
    const auto self = std::this_thread::get_id();
    return std::any_of(m_runningCalls.begin(), m_runningCalls.end(), [&](const CallerAndObserver& call) {
      return call.second == observer && call.first != self;
    });
  }

  std::vector<T*> m_observers;
  std::vector<CallerAndObserver> m_runningCalls;
  std::condition_variable m_callFinished;
  std::mutex m_observersMutex;
};

}
