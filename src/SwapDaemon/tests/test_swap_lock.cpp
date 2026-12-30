// The swap database and its locks are shared between processes.
#include "SwapDaemon/SwapDatabase.h"
#include "SwapDaemon/SwapLock.h"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace XfgSwap;
using std::chrono::milliseconds;

static int failures = 0;
static int checks = 0;

static void check(bool ok, const std::string& what) {
  ++checks;
  if (ok) return;
  ++failures;
  std::cout << "FAIL: " << what << std::endl;
}

static std::string freshDirectory() {
  char name[] = "/tmp/xfg-swap-lock-XXXXXX";
  if (!::mkdtemp(name)) std::exit(2);
  return name;
}

static SwapStateMachine record(const std::string& id) {
  SwapParams params{};
  params.swapId = id;
  params.pair = SwapPair::BTC;
  return SwapStateMachine(params);
}

static bool refuses(SwapLock& lock) {
  try {
    lock.lock();
  } catch (const SwapLockError&) {
    return true;
  }
  lock.unlock();
  return false;
}

static void testTwoObjectsExcludeAndAKilledHolderLetsGo() {
  const std::string dir = freshDirectory();
  const std::string path = dir + "/swap.guard";
  SwapLock first(LockRank::SWAP, path), second(LockRank::SWAP, path);
  second.setPatience(milliseconds(200));
  first.lock();
  first.lock();
  first.unlock();
  bool refused = false;
  std::thread([&] { refused = refuses(second); }).join();
  check(refused, "a second object waits while the first holds any level");
  first.unlock();
  check(!refuses(second), "and gets it after the last");

  struct stat info {};
  check(::stat(path.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600, "the lock file is private and stays");

  int told[2];
  check(::pipe(told) == 0, "pipe");
  const pid_t child = ::fork();
  if (child == 0) {
    FileLock held(path);
    held.lock(milliseconds(1000));
    (void)!::write(told[1], "x", 1);
    for (;;) ::pause();
  }
  char byte = 0;
  check(::read(told[0], &byte, 1) == 1, "the other process has it");
  check(refuses(second), "another process is excluded");
  ::kill(child, SIGKILL);
  ::waitpid(child, nullptr, 0);
  check(!refuses(second), "a killed holder lets go");

  SwapLock nowhere(LockRank::SWAP, dir + "/missing/swap.guard");
  check(refuses(nowhere), "a lock that cannot be taken is refused");
}

// The waiter opened the file that was there before; its lock must be on the one there now.
static void testAReplacedLockFileIsNotTakenForTheLock() {
  const std::string path = freshDirectory() + "/replaced.guard";
  FileLock first(path);
  first.lock(milliseconds(100));
  bool got = false;
  std::thread waiter([&] {
    FileLock late(path);
    try {
      late.lock(milliseconds(1000));
      got = true;
    } catch (const SwapLockError&) {
    }
  });
  std::this_thread::sleep_for(milliseconds(300));
  ::unlink(path.c_str());
  FileLock second(path);
  second.lock(milliseconds(100));
  first.unlock();
  waiter.join();
  check(!got, "a lock on a replaced file excludes nobody");
}

static void testTheOrderIsKept() {
  const std::string dir = freshDirectory();
  SwapLock sale(LockRank::SALE, dir + "/sale.guard"), swap(LockRank::SWAP, dir + "/swap.guard");
  SwapLock send(LockRank::SEND), database(LockRank::DATABASE, dir + "/db.lock");
  {
    std::lock_guard<SwapLock> a(sale), b(swap), c(send), d(database), again(swap);
  }
  SwapLock* const order[] = {&sale, &swap, &send, &database};
  for (int later = 1; later < 4; ++later) {
    for (int earlier = 0; earlier < later; ++earlier) {
      std::lock_guard<SwapLock> held(*order[later]);
      bool thrown = false;
      try {
        order[earlier]->lock();
        order[earlier]->unlock();
      } catch (const std::logic_error&) {
        thrown = true;
      }
      check(thrown, "lock " + std::to_string(earlier) + " is not taken after lock " + std::to_string(later));
    }
  }
}

static void testTheDatabaseWaitsForAnotherProcess() {
  const std::string dir = freshDirectory();
  SwapDatabase database(dir);
  database.setLockPatience(milliseconds(200));
  SwapStateMachine sm = record("held");
  check(database.saveSwap(sm), "a record is saved");
  const uint64_t version = sm.recordVersion();
  {
    FileLock elsewhere(dir + "/db.lock");
    elsewhere.lock(milliseconds(1000));
    check(!database.saveSwap(sm), "no save while another holds the database");
    check(!database.updateSwap("held", [](SwapStateMachine&) { return true; }), "nor an update");
    check(!database.deleteSwap("held"), "nor a delete");
    SwapStateMachine read;
    check(database.loadSwap("held", read) && read.recordVersion() == version, "reading needs no lock");
  }
  check(database.saveSwap(sm), "and saved once it is free");
}

static void testASaveThatThrowsLeavesTheVersionTheDiskHolds() {
  const std::string dir = freshDirectory();
  SwapDatabase database(dir);
  SwapStateMachine sm = record("thrown");
  check(database.saveSwap(sm), "a record is saved");
  const uint64_t version = sm.recordVersion();
  database.setBeforeReplace([] { throw std::runtime_error("no room"); });
  check(!database.saveSwap(sm), "a save that throws before the record is in place fails");
  check(sm.recordVersion() == version, "and leaves the version the disk holds");
  database.setBeforeReplace(nullptr);
  check(database.saveSwap(sm) && sm.recordVersion() == version + 1, "so the next save goes through");
}

// A crash between writing the archive and removing the active file leaves both.
static void testAnActiveRecordBesideAnArchivedOneIsNeverActedOn() {
  const std::string dir = freshDirectory();
  SwapDatabase database(dir);
  SwapStateMachine stale = record("left");
  check(database.saveSwap(stale), "a record is saved");
  const std::string active = dir + "/swaps/left.json";
  std::ostringstream left;
  left << std::ifstream(active).rdbuf();
  SwapStateMachine closed = stale;
  check(closed.transition(SwapState::FAILED) && database.saveSwap(closed), "and closed");
  std::ofstream(active) << left.str();

  SwapStateMachine read;
  check(!database.loadSwap("left", read), "it is not loaded");
  check(database.listSwaps().empty(), "nor listed");
  check(!database.updateSwap("left", [](SwapStateMachine&) { return true; }), "nor updated");
  check(!database.saveSwap(stale), "nor saved as open");
  SwapStateMachine other = stale;
  check(other.transition(SwapState::FAILED) && !database.saveSwap(other), "nor closed over the archive");
  check(database.loadRefusal("left").empty(), "nor named as refused");
  // Whatever it records, the start-up pass moves it aside and deletes nothing.
  for (int number = 1; number <= 2; ++number) {
    const std::string aside = dir + "/archive/left.json.leftover-" + std::to_string(number);
    check(database.migrateTerminalSwaps() == std::vector<std::string>{aside}, "it is named once: " + aside);
    std::ostringstream kept;
    kept << std::ifstream(aside).rdbuf();
    check(!std::ifstream(active).is_open() && kept.str() == left.str(), "and kept in the archive as it was");
    check(database.migrateTerminalSwaps().empty(), "and not named again");
    std::ofstream(active) << left.str();
  }

  std::remove(active.c_str());

  // What cannot be moved stays, is not acted on and is named again: this name
  // fits a file system, and is too long once ".leftover-1" follows it.
  const std::string longName = std::string(240, 'x') + ".json";
  const std::string stuck = dir + "/swaps/" + longName;
  std::ofstream(stuck) << left.str();
  std::ofstream(dir + "/archive/" + longName) << left.str();
  check(database.migrateTerminalSwaps() == std::vector<std::string>{stuck} && database.listSwaps().empty() &&
            database.migrateTerminalSwaps().size() == 1 && std::ifstream(stuck).is_open(),
        "a move that fails leaves it, named each time");
}

// A closed record of an old build waits in place until the archive takes it.
static void testAClosedRecordThatCannotBeArchivedIsKept() {
  const std::string dir = freshDirectory();
  SwapDatabase database(dir);
  SwapStateMachine sm = record("old");
  check(database.saveSwap(sm) && sm.transition(SwapState::FAILED) && database.saveSwap(sm), "a swap is closed");
  const std::string active = dir + "/swaps/old.json";
  const std::string archive = dir + "/archive";
  std::filesystem::rename(archive + "/old.json", active);
  std::filesystem::remove(archive);
  check(database.migrateTerminalSwaps().empty() && std::ifstream(active).is_open(), "it stays without an archive");
  std::filesystem::create_directory(archive);
  check(database.migrateTerminalSwaps().empty() && !std::ifstream(active).is_open() &&
            std::ifstream(archive + "/old.json").is_open(),
        "and is archived by the next start");
}

// Every save that reports success must be in the record's version.
static void testTwoProcessesLoseNoSave() {
  const std::string dir = freshDirectory();
  {
    SwapDatabase database(dir);
    SwapStateMachine sm = record("shared");
    check(database.saveSwap(sm), "the shared record is saved");
  }
  constexpr int SAVES_EACH = 200;
  const auto save = [&dir] {
    SwapDatabase database(dir);
    for (int saved = 0; saved < SAVES_EACH;)
      if (database.updateSwap("shared", [](SwapStateMachine&) { return true; })) ++saved;
  };
  const pid_t child = ::fork();
  if (child == 0) {
    save();
    std::_Exit(0);
  }
  save();
  ::waitpid(child, nullptr, 0);
  SwapDatabase database(dir);
  SwapStateMachine sm;
  check(database.loadSwap("shared", sm) && sm.recordVersion() == 1 + 2 * SAVES_EACH,
        "no save is lost: version " + std::to_string(sm.recordVersion()));
}

int main() {
  testTwoObjectsExcludeAndAKilledHolderLetsGo();
  testAReplacedLockFileIsNotTakenForTheLock();
  testTheOrderIsKept();
  testTheDatabaseWaitsForAnotherProcess();
  testAnActiveRecordBesideAnArchivedOneIsNeverActedOn();
  testAClosedRecordThatCannotBeArchivedIsKept();
  testTwoProcessesLoseNoSave();
  testASaveThatThrowsLeavesTheVersionTheDiskHolds();
  std::cout << checks << " checks, " << failures << " failures" << std::endl;
  return failures == 0 ? 0 : 1;
}
