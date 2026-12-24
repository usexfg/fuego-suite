#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <utility>

#include "crypto/crypto.h"
#include "crypto/hash.h"

namespace CryptoNote {

// Turns at the payment search among the searcher ids of one address. Ids wait in
// the order they asked, and one that stops asking loses its place.
class ScanTurns {
public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds TURN{500};
  static constexpr size_t MAX_WAITING = 16;
  static constexpr size_t MAX_SEARCHER_BYTES = 64;

  bool mustWait(const std::string& searcher, Clock::time_point now) {
    m_waiting.erase(std::remove_if(m_waiting.begin(), m_waiting.end(),
                                   [&](const Waiting& entry) { return now - std::max(entry.second, m_restUntil) > TURN; }),
                    m_waiting.end());
    fill(now);
    const auto own = std::find_if(m_waiting.begin(), m_waiting.end(),
                                  [&](const Waiting& entry) { return entry.first == searcher; });
    const bool turn = m_waiting.empty() || own == m_waiting.begin();
    if (now >= m_restUntil && turn) {
      if (own != m_waiting.end()) m_waiting.erase(own);
      fill(now);
      return false;
    }
    if (own != m_waiting.end()) {
      own->second = now;
    } else if (searcher.size() <= MAX_SEARCHER_BYTES) {
      if (m_waiting.size() < MAX_WAITING)
        m_waiting.emplace_back(searcher, now);
      else
        enterDraw(searcher);
    }
    return true;
  }

  void rest(Clock::time_point until) { m_restUntil = until; }
  bool idle(Clock::time_point now) const { return m_restUntil + TURN <= now; }

private:
  using Waiting = std::pair<std::string, Clock::time_point>;

  // A place that falls free in a full queue goes to one of the ids turned away
  // since the last one did, each with one chance however often and fast it asks.
  void enterDraw(const std::string& searcher) {
    if (!m_drawn) m_salt = Crypto::rand<uint64_t>();
    const std::string salted = std::to_string(m_salt) + searcher;
    const Crypto::Hash hash = Crypto::cn_fast_hash(salted.data(), salted.size());
    uint64_t rank = 0;
    std::memcpy(&rank, &hash, sizeof(rank));
    if (m_drawn && rank >= m_rank) return;
    m_candidate = searcher;
    m_rank = rank;
    m_drawn = true;
  }

  void fill(Clock::time_point now) {
    if (!m_drawn || m_waiting.size() >= MAX_WAITING) return;
    m_waiting.emplace_back(m_candidate, now);
    m_drawn = false;
  }

  Clock::time_point m_restUntil;
  std::deque<Waiting> m_waiting;
  bool m_drawn = false;
  std::string m_candidate;
  uint64_t m_rank = 0;
  uint64_t m_salt = 0;
};

}
