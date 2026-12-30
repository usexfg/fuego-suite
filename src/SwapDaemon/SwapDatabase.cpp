// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#include "SwapDatabase.h"

#include <fstream>
#include <sstream>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
namespace fs = std::filesystem;
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif
#include <cstring>
#include <algorithm>
#include <stdexcept>

namespace XfgSwap {

SwapDatabase::SwapDatabase(const std::string& dataDir)
  : m_dataDir(dataDir)
  , m_swapsDir(dataDir + "/swaps")
  , m_archiveDir(dataDir + "/archive")
  , m_writeLock(LockRank::DATABASE, dataDir + "/db.lock") {
  ensureDirectory();
}

bool SwapDatabase::ensureDirectory() {
#ifdef _WIN32
  std::error_code ec;
  fs::create_directories(m_dataDir, ec);
  fs::create_directories(m_swapsDir, ec);
  fs::create_directories(m_archiveDir, ec);
  return true;
#else
  mkdir(m_dataDir.c_str(), 0700);
  mkdir(m_swapsDir.c_str(), 0700);
  int ret = mkdir(m_archiveDir.c_str(), 0700);
  return (ret == 0 || errno == EEXIST);
#endif
}

std::string SwapDatabase::swapFilePath(const std::string& swapId) const {
  return m_swapsDir + "/" + swapId + ".json";
}

std::string SwapDatabase::archiveFilePath(const std::string& swapId) const {
  return m_archiveDir + "/" + swapId + ".json";
}

#ifdef _WIN32
static bool flushToDisk(const std::string& path) {
  const HANDLE file = ::CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const bool flushed = ::FlushFileBuffers(file) != 0;
  ::CloseHandle(file);
  return flushed;
}

static bool replaceFile(const std::string& from, const std::string& to) {
  return ::MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

static bool flushDirectory(const std::string&) {
  return true;
}
#else
static bool flushToDisk(const std::string& path) {
  const int file = open(path.c_str(), O_RDONLY);
  if (file < 0) return false;
  const bool flushed = fsync(file) == 0;
  close(file);
  return flushed;
}

static bool replaceFile(const std::string& from, const std::string& to) {
  return std::rename(from.c_str(), to.c_str()) == 0;
}

static bool flushDirectory(const std::string& path) {
  return flushToDisk(path);
}
#endif

bool SwapDatabase::saveSwapLocked(const SwapStateMachine& sm) {
  try {
    if (!isValidSwapId(sm.params().swapId)) return false;
    // An archived terminal record wins over a stale active file left by a
    // crash between archive commit and active-file cleanup.
    if (!sm.isTerminal()) {
      std::ifstream archived(archiveFilePath(sm.params().swapId), std::ios::binary);
      if (archived.is_open()) return false;
    }
    // ── Optimistic concurrency: reject a stale write. ──
    // The tick thread loads a record, mutates it in memory, then saves. The
    // peer-message thread may persist a newer version of the same record in
    // between (updateSwap). Without this check the tick's save silently
    // clobbers the peer's update (lost update). Compare the in-memory record
    // version against the current on-disk record (active or archive).
    {
      auto currentOnDiskVersion = [&](const std::string& path) -> bool {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return true;  // no file: caller must have version 0
        std::ostringstream ss;
        ss << ifs.rdbuf();
        std::string json = ss.str();
        if (json.empty()) return false;
        SwapStateMachine disk = SwapStateMachine::deserialize(json);
        return disk.recordVersion() == sm.recordVersion();
      };
      // The archive comes first: an active file beside it is left over.
      const std::string activePath = swapFilePath(sm.params().swapId);
      const std::string archivedPath = archiveFilePath(sm.params().swapId);
      if (std::ifstream(archivedPath, std::ios::binary).is_open()) {
        if (!currentOnDiskVersion(archivedPath)) return false;  // conflict
      } else if (std::ifstream(activePath, std::ios::binary).is_open()) {
        if (!currentOnDiskVersion(activePath)) return false;  // conflict
      } else if (sm.recordVersion() != 0) {
        return false;  // record vanished underneath us
      }
    }

    auto& mutableSm = const_cast<SwapStateMachine&>(sm);
    // A save that wrote nothing leaves the version what the disk holds.
    const uint64_t before = sm.recordVersion();
    const auto notWritten = [&] {
      mutableSm.setRecordVersion(before);
      return false;
    };
    mutableSm.bumpRecordVersion();
    if (!m_encKey.empty()) mutableSm.setEncryptionKey(m_encKey);
    std::string json = mutableSm.serialize();
    // Refuse empty serialize (encryption key missing with live secrets, etc.)
    if (json.empty()) {
      return notWritten();
    }
    // Archive terminal swaps so the tick loop never loads them again.
    std::string path = sm.isTerminal()
        ? archiveFilePath(sm.params().swapId)
        : swapFilePath(sm.params().swapId);

    // Write to a temp file first, then rename for atomicity
    std::string tmpPath = path + ".tmp";
    std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return notWritten();
    }
    ofs << json;
    ofs.close();

    if (ofs.fail() || !flushToDisk(tmpPath)) {
      return notWritten();
    }

#ifndef _WIN32
    chmod(tmpPath.c_str(), S_IRUSR | S_IWUSR);
#endif

    // Atomic rename
    if (!replaceFile(tmpPath, path)) {
      // Fallback: try to remove tmp file
      std::remove(tmpPath.c_str());
      return notWritten();
    }

    if (!flushDirectory(sm.isTerminal() ? m_archiveDir : m_swapsDir)) return false;

    if (sm.isTerminal()) {
      // Archive was committed first. A failed unlink is harmless because
      // loadSwapLocked treats the archive as authoritative.
      std::remove(swapFilePath(sm.params().swapId).c_str());
    }

    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool SwapDatabase::loadSwapLocked(const std::string& swapId, SwapStateMachine& sm) {
  try {
    if (!isValidSwapId(swapId)) return false;
    std::ifstream archived(archiveFilePath(swapId), std::ios::binary);
    if (archived.is_open()) return false;
    std::string path = swapFilePath(swapId);
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
      return false;
    }

    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string json = ss.str();

    if (json.empty()) {
      return false;
    }

    sm = SwapStateMachine::deserialize(json);
    if (!m_encKey.empty()) {
      sm.setEncryptionKey(m_encKey);
      sm.decryptStoredSecret();
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool SwapDatabase::saveSwap(const SwapStateMachine& sm) {
  try {
    std::lock_guard<SwapLock> everyProcess(m_writeLock);
    std::lock_guard<std::mutex> lock(m_mutex);
    return saveSwapLocked(sm);
  } catch (const SwapLockError&) {
    return false;
  }
}

bool SwapDatabase::loadSwap(const std::string& swapId, SwapStateMachine& sm) {
  std::lock_guard<std::mutex> lock(m_mutex);
  return loadSwapLocked(swapId, sm);
}

bool SwapDatabase::isClosed(const std::string& swapId) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!isValidSwapId(swapId)) return false;
  if (std::ifstream(archiveFilePath(swapId), std::ios::binary).is_open()) return true;
  SwapStateMachine stored;
  return loadSwapLocked(swapId, stored) && stored.isTerminal();
}

std::string SwapDatabase::loadRefusal(const std::string& swapId) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!isValidSwapId(swapId)) return "";
  if (std::ifstream(archiveFilePath(swapId), std::ios::binary).is_open()) return "";
  std::ifstream stored(swapFilePath(swapId), std::ios::binary);
  if (!stored.is_open()) return "";
  std::ostringstream json;
  json << stored.rdbuf();
  try {
    SwapStateMachine::deserialize(json.str());
  } catch (const RetiredEscrowRecord& refusal) {
    return refusal.what();
  } catch (const std::exception&) {
    return "";
  }
  return "";
}

bool SwapDatabase::updateSwap(const std::string& swapId,
                              const std::function<bool(SwapStateMachine&)>& fn) {
  try {
    std::lock_guard<SwapLock> everyProcess(m_writeLock);
    std::lock_guard<std::mutex> lock(m_mutex);
    SwapStateMachine sm;
    if (!loadSwapLocked(swapId, sm)) return false;
    if (!fn(sm)) return false;
    return saveSwapLocked(sm);
  } catch (const SwapLockError&) {
    return false;
  }
}

std::vector<std::string> SwapDatabase::listSwaps() {
  std::lock_guard<std::mutex> lock(m_mutex);
  std::vector<std::string> swapIds;

#ifdef _WIN32
  if (!fs::exists(m_swapsDir)) return swapIds;
  for (const auto& entry : fs::directory_iterator(m_swapsDir)) {
    std::string name = entry.path().filename().string();
    if (name.size() > 5 && name.substr(name.size() - 5) == ".json") {
      const std::string swapId = name.substr(0, name.size() - 5);
      if (!fs::exists(archiveFilePath(swapId))) swapIds.push_back(swapId);
    }
  }
#else
  DIR* dir = opendir(m_swapsDir.c_str());
  if (!dir) {
    return swapIds;
  }

  struct dirent* entry;
  while ((entry = readdir(dir)) != nullptr) {
    std::string name = entry->d_name;
    // Filter for .json files
    if (name.size() > 5 && name.substr(name.size() - 5) == ".json") {
      // Strip .json extension to get swap ID
      const std::string swapId = name.substr(0, name.size() - 5);
      std::ifstream archived(archiveFilePath(swapId), std::ios::binary);
      if (!archived.is_open()) swapIds.push_back(swapId);
    }
  }

  closedir(dir);
#endif

  std::sort(swapIds.begin(), swapIds.end());
  return swapIds;
}

bool SwapDatabase::deleteSwap(const std::string& swapId) {
  if (!isValidSwapId(swapId)) return false;
  try {
    std::lock_guard<SwapLock> everyProcess(m_writeLock);
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string path = swapFilePath(swapId);
    return std::remove(path.c_str()) == 0;
  } catch (const SwapLockError&) {
    return false;
  }
}

const std::string& SwapDatabase::dataDir() const {
  return m_dataDir;
}

void SwapDatabase::setEncryptionKey(const std::string& key) {
  m_encKey = key;
}

namespace {

bool isBlank(const Common::JsonValue& value) {
  if (value.isString()) return value.getString().find_first_not_of('0') == std::string::npos;
  if (value.isInteger()) return value.getInteger() == 0;
  if (value.isBool()) return !value.getBool();
  if (value.isArray()) return value.size() == 0;
  return value.isNil();
}

bool namesMore(const Common::JsonValue& left, const Common::JsonValue& archived,
               std::initializer_list<const char*> fields) {
  for (const char* field : fields)
    if (left.contains(field) && !isBlank(left(field)) &&
        (!archived.contains(field) || archived(field).toString() != left(field).toString()))
      return true;
  return false;
}

// Whether `left` records a payment, a funding, a lock or an intent that `archived` does not.
bool recordsMoreThan(const Common::JsonValue& left, const Common::JsonValue& archived) {
  if (namesMore(left, archived, {"escrowTxHash", "ctrLockTxId", "ctrClaimTxId", "ctrClaimAttempted", "ctrClaimSlot",
                                 "ctrRefundAttempted", "ctrRefundSubmitted", "ctrRefundTxId", "ctrRefundSlot",
                                 "escrowRefundTxHex", "escrowRefundTxId", "escrowClaimTxHex", "escrowClaimTxId",
                                 "ringTxBroadcast", "afkClaimCtrLockTxId"}))
    return true;
  if (!left.contains("noteEscrow")) return false;
  const Common::JsonValue none(Common::JsonValue::OBJECT);
  const Common::JsonValue& notes = left("noteEscrow");
  const Common::JsonValue& closed = archived.contains("noteEscrow") ? archived("noteEscrow") : none;
  if (namesMore(notes, closed, {"fundingTxHash", "feeFundingTxHash", "fundingIntentHeight", "feeFundingIntentHeight",
                                "ctrLockIntended", "supersededRefundTxIds"}))
    return true;
  if (!notes.contains("notes")) return false;
  for (size_t i = 0; i < notes("notes").size(); ++i) {
    const bool there = closed.contains("notes") && i < closed("notes").size();
    if (namesMore(notes("notes")[i], there ? closed("notes")[i] : none, {"spendTxHex", "spendTxId"})) return true;
  }
  return false;
}

}  // namespace

std::string SwapDatabase::dropLeftover(const std::string& swapId) {
  const std::string left = swapFilePath(swapId);
  const auto parsed = [](const std::string& path) {
    std::ostringstream json;
    json << std::ifstream(path, std::ios::binary).rdbuf();
    return Common::JsonValue::fromString(json.str());
  };
  bool keep = true;
  try {
    keep = recordsMoreThan(parsed(left), parsed(archiveFilePath(swapId)));
  } catch (const std::exception&) {
    // What cannot be read cannot be shown to hold nothing.
  }
  if (!keep) {
    std::remove(left.c_str());
    return "";
  }
  unsigned number = 1;
  std::string aside;
  do aside = archiveFilePath(swapId) + ".leftover-" + std::to_string(number++);
  while (std::ifstream(aside, std::ios::binary).is_open());
  return std::rename(left.c_str(), aside.c_str()) == 0 ? aside : left;
}

std::vector<std::string> SwapDatabase::migrateTerminalSwaps() {
  std::vector<std::string> kept;
  std::unique_lock<SwapLock> everyProcess(m_writeLock, std::defer_lock);
  try {
    everyProcess.lock();
  } catch (const SwapLockError&) {
    return kept;
  }
  std::lock_guard<std::mutex> lock(m_mutex);
#ifdef _WIN32
  if (!fs::exists(m_swapsDir)) return kept;
  for (const auto& entry : fs::directory_iterator(m_swapsDir)) {
    std::string name = entry.path().filename().string();
    if (name.size() <= 5 || name.substr(name.size() - 5) != ".json") continue;
    std::string swapId = name.substr(0, name.size() - 5);
    if (fs::exists(archiveFilePath(swapId))) {
      const std::string aside = dropLeftover(swapId);
      if (!aside.empty()) kept.push_back(aside);
      continue;
    }
    SwapStateMachine sm;
    if (loadSwapLocked(swapId, sm) && sm.isTerminal()) {
      std::string src = swapFilePath(swapId);
      std::string dst = archiveFilePath(swapId);
      if (std::rename(src.c_str(), dst.c_str()) != 0) {
        // Fallback: delete from active dir
        std::remove(src.c_str());
      }
    }
  }
#else
  DIR* dir = opendir(m_swapsDir.c_str());
  if (!dir) return kept;
  struct dirent* entry;
  while ((entry = readdir(dir)) != nullptr) {
    std::string name = entry->d_name;
    if (name.size() <= 5 || name.substr(name.size() - 5) != ".json") continue;
    std::string swapId = name.substr(0, name.size() - 5);
    std::ifstream archived(archiveFilePath(swapId), std::ios::binary);
    if (archived.is_open()) {
      archived.close();
      const std::string aside = dropLeftover(swapId);
      if (!aside.empty()) kept.push_back(aside);
      continue;
    }
    SwapStateMachine sm;
    if (loadSwapLocked(swapId, sm) && sm.isTerminal()) {
      std::string src = swapFilePath(swapId);
      std::string dst = archiveFilePath(swapId);
      if (std::rename(src.c_str(), dst.c_str()) != 0) {
        std::remove(src.c_str());
      }
    }
  }
  closedir(dir);
#endif
  return kept;
}

} // namespace XfgSwap
