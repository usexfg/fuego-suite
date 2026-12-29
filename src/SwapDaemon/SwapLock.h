#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>

namespace XfgSwap {

// A lock is only ever taken after those ranked before it: sale, swap, the
// Ethereum send slot, the database. Taking one out of order throws.
enum class LockRank { SALE, SWAP, SEND, DATABASE };

struct SwapLockError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// An exclusive lock that the system releases when its holder dies. It excludes
// other processes and other FileLock objects alike.
class FileLock {
public:
  explicit FileLock(std::string path) : m_path(std::move(path)) {}
  ~FileLock() { unlock(); }
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  // Throws SwapLockError if the file cannot be locked within `patience`.
  void lock(std::chrono::milliseconds patience, const std::function<void()>& stillWaiting = {});
  void unlock();

private:
  std::string m_path;
#ifdef _WIN32
  void* m_file = nullptr;
#else
  int m_file = -1;
#endif
};

// A recursive mutex that, given a path, also holds that file's lock from its
// first level to its last.
class SwapLock {
public:
  explicit SwapLock(LockRank rank, const std::string& path = std::string());

  void lock();
  void unlock();

  void setPatience(std::chrono::milliseconds patience) { m_patience = patience; }
  void onLongWait(std::function<void()> notice) { m_notice = std::move(notice); }

private:
  const LockRank m_rank;
  const bool m_shared;
  std::recursive_mutex m_mutex;
  FileLock m_file;
  unsigned m_depth = 0;
  std::chrono::milliseconds m_patience{std::chrono::minutes(2)};
  std::function<void()> m_notice;
};

}  // namespace XfgSwap
