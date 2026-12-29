#include "SwapLock.h"

#include <iostream>
#include <thread>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace XfgSwap {
namespace {

constexpr std::chrono::milliseconds RETRY{50};
constexpr std::chrono::seconds NOTICE_AFTER{2};

thread_local unsigned heldByRank[static_cast<size_t>(LockRank::DATABASE) + 1] = {};

#ifdef _WIN32
// Returns 1 when locked, 0 when another holds it.
int tryLock(void* file) {
  OVERLAPPED range = {};
  if (::LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range)) return 1;
  if (::GetLastError() == ERROR_LOCK_VIOLATION) return 0;
  return -1;
}
#else
int tryLock(int file) {
  if (::flock(file, LOCK_EX | LOCK_NB) == 0) return 1;
  return errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
}

// A lock on a file that was deleted or replaced under its name excludes nobody.
bool stillNamed(int file, const std::string& path) {
  struct stat held, named;
  return ::fstat(file, &held) == 0 && ::stat(path.c_str(), &named) == 0 && held.st_dev == named.st_dev &&
         held.st_ino == named.st_ino;
}
#endif

}  // namespace

void FileLock::open() {
#ifdef _WIN32
  // Without FILE_SHARE_DELETE the file cannot be replaced while it is open.
  m_file = ::CreateFileA(m_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (m_file == INVALID_HANDLE_VALUE) {
    m_file = nullptr;
    throw SwapLockError("cannot open the lock file " + m_path);
  }
#else
  m_file = ::open(m_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (m_file < 0) throw SwapLockError("cannot open the lock file " + m_path + ": " + std::strerror(errno));
#endif
}

void FileLock::lock(std::chrono::milliseconds patience, const std::function<void()>& stillWaiting) {
  open();
  const auto started = std::chrono::steady_clock::now();
  bool told = false;
  for (;;) {
    int locked = tryLock(m_file);
#ifndef _WIN32
    if (locked == 1 && !stillNamed(m_file, m_path)) {
      unlock();
      open();
      locked = 0;
    }
#endif
    if (locked == 1) return;
    const auto waited = std::chrono::steady_clock::now() - started;
    if (locked < 0 || waited >= patience) {
      unlock();
      throw SwapLockError(locked < 0 ? "cannot lock " + m_path
                                     : "another xfg-swapd process still holds " + m_path + "; nothing was changed");
    }
    if (!told && waited >= NOTICE_AFTER) {
      told = true;
      if (stillWaiting) stillWaiting();
    }
    std::this_thread::sleep_for(RETRY);
  }
}

void FileLock::unlock() {
#ifdef _WIN32
  if (m_file) ::CloseHandle(m_file);
  m_file = nullptr;
#else
  if (m_file >= 0) ::close(m_file);
  m_file = -1;
#endif
}

SwapLock::SwapLock(LockRank rank, const std::string& path) : m_rank(rank), m_shared(!path.empty()), m_file(path) {}

void SwapLock::lock() {
  m_mutex.lock();
  if (m_depth == 0) {
    try {
      for (size_t later = static_cast<size_t>(m_rank) + 1; later <= static_cast<size_t>(LockRank::DATABASE); ++later)
        if (heldByRank[later] != 0) throw std::logic_error("swap locks taken out of order");
      if (m_shared)
        m_file.lock(m_patience, [] {
          std::cerr << "Waiting for the running daemon or another xfg-swapd command to finish..." << std::endl;
        });
    } catch (...) {
      m_mutex.unlock();
      throw;
    }
    ++heldByRank[static_cast<size_t>(m_rank)];
  }
  ++m_depth;
}

void SwapLock::unlock() {
  if (--m_depth == 0) {
    --heldByRank[static_cast<size_t>(m_rank)];
    m_file.unlock();
  }
  m_mutex.unlock();
}

}  // namespace XfgSwap
