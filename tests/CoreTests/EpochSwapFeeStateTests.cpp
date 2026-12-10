// Epoch state must come from blocks only. The epoch swap-fee counters used to be
// written by a node-local RPC (/addswapfee) that no block carries, so a running node,
// a node that replays the chain and a node that loads the saved block cache could
// disagree. This test checks, across a pre-v11 and a v11 epoch boundary of a real
// testnet core, that the epoch state after the boundary is the same
//   - on the running node and after rebuildCache() (replay),
//   - on a node that loads the saved cache (a nonzero marker written into the counter
//     survives the load; a cache stamped with the previous archive version replays it away),
//   - on a node that popped the boundary block and returned to the pre-boundary height.
// Blocks are connected inside a checkpoint zone, which skips proof of work: testnet
// blocks from major version 4 carry a difficulty floor of 10000.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/utility/value_init.hpp>

// m_currentEpochSwapFees has no setter by design; the test writes it to prove the
// cache round-trips it. Must precede the first include of Blockchain.h.
#define private public
#include "CryptoNoteCore/Blockchain.h"
#undef private

#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/Checkpoints.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CoreConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/Miner.h"
#include "Logging/LoggerGroup.h"

#include <ctime>
#include <unistd.h>

using namespace CryptoNote;

static int tests_run = 0;
static int tests_passed = 0;

#define TEST(name) do { \
  tests_run++; \
  if (!(name)) { \
    fprintf(stderr, "FAIL: %s (%s:%d)\n", #name, __FILE__, __LINE__); \
  } else { \
    tests_passed++; \
  } \
} while(0)

namespace {

constexpr uint8_t PREVIOUS_CACHE_ARCHIVE_VERSION = 10;
constexpr uint8_t CURRENT_CACHE_ARCHIVE_VERSION = 11;
constexpr uint64_t CACHE_MARKER_FEES = 424242;
constexpr uint32_t CHECKPOINT_ZONE_HEIGHT = 100000;

template <typename T, typename = void>
struct HasAddSwapFee : std::false_type {};
template <typename T>
struct HasAddSwapFee<T, std::void_t<decltype(std::declval<T&>().addSwapFee(uint64_t{}))>> : std::true_type {};
static_assert(!HasAddSwapFee<Blockchain>::value,
              "no API may add swap fees to epoch state: no block carries them, so nodes would diverge");
static_assert(!HasAddSwapFee<core>::value,
              "no API may add swap fees to epoch state: no block carries them, so nodes would diverge");

struct EpochState {
  uint64_t epochFees, totalFeesCollected, heatSupply, feePool, cdYieldPool, totalCdLocked, treasury, swfBalance;
  uint64_t reserveXfg, reserveHeat;
  bool operator==(const EpochState& o) const {
    return epochFees == o.epochFees && totalFeesCollected == o.totalFeesCollected && heatSupply == o.heatSupply &&
           feePool == o.feePool && cdYieldPool == o.cdYieldPool && totalCdLocked == o.totalCdLocked &&
           treasury == o.treasury && swfBalance == o.swfBalance && reserveXfg == o.reserveXfg &&
           reserveHeat == o.reserveHeat;
  }
};

EpochState captureEpochState(const Blockchain& chain) {
  return {chain.getCurrentEpochSwapFees(), chain.m_totalSwapFeesCollected, chain.getHeatSupply(),
          chain.getFeePoolBalance(), chain.getCdYieldPool(), chain.getTotalCdLocked(),
          chain.getTreasuryBalance(), chain.getSwfBalance(), chain.getAmmPool().reserveXfg,
          chain.getAmmPool().reserveHeat};
}

AccountPublicAddress newMinerAddress() {
  AccountBase account;
  account.generate();
  return account.getAccountKeys().address;
}

std::string pastCheckpointHash() {
  return std::string(64, 'a');
}

struct TestNode {
  Logging::LoggerGroup log;
  Currency currency;
  std::filesystem::path dir;
  std::unique_ptr<core> daemonCore;
  uint64_t blockClock = static_cast<uint64_t>(std::time(nullptr)) - 24 * 60 * 60;
  bool ok = false;

  TestNode(const std::filesystem::path& directory, bool loadExisting)
      : currency(CurrencyBuilder(log).testnet(true).currency()), dir(directory) {
    std::filesystem::create_directories(dir);
    daemonCore.reset(new core(currency, nullptr, log, false, false));
    Checkpoints checkpoints(log, &currency);
    checkpoints.add_checkpoint(CHECKPOINT_ZONE_HEIGHT, pastCheckpointHash());
    daemonCore->set_checkpoints(std::move(checkpoints));
    CoreConfig coreConfig;
    coreConfig.configFolder = dir.string();
    MinerConfig minerConfig;
    ok = daemonCore->init(coreConfig, minerConfig, loadExisting);
  }

  ~TestNode() {
    if (daemonCore) {
      daemonCore->deinit();
    }
  }

  Blockchain& chain() { return daemonCore->get_blockchain_storage(); }

  bool mineNext(const AccountPublicAddress& miner) {
    Block block = boost::value_initialized<Block>();
    difficulty_type difficulty = 0;
    uint32_t height = 0;
    if (!daemonCore->get_block_template(block, miner, difficulty, height, BinaryArray())) return false;
    blockClock += CryptoNote::parameters::DIFFICULTY_TARGET_DRGL;
    block.timestamp = blockClock;
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    return daemonCore->handle_incoming_block_blob(toBinaryArray(block), bvc, false, false) &&
           bvc.m_added_to_main_chain && !bvc.m_verification_failed;
  }

  bool mineUpTo(const AccountPublicAddress& miner, uint32_t nextHeight) {
    while (chain().getCurrentBlockchainHeight() < nextHeight) {
      if (!mineNext(miner)) return false;
    }
    return true;
  }

  uint8_t storedMajorVersion(uint32_t height) {
    Block stored{};
    return chain().getBlockByHash(chain().getBlockIdByHeight(height), stored) ? stored.majorVersion : 0;
  }
};

std::vector<char> readFileBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeFileBytes(const std::filesystem::path& path, const std::vector<char>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::filesystem::path scratchDirectory(const std::string& tag) {
  std::filesystem::path dir = std::filesystem::temp_directory_path() /
      ("fuego_epoch_fee_" + tag + "_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return dir;
}

void injectNodeLocalFeesIfMutated(TestNode& node) {
#ifdef EPOCH_TEST_INJECT_FEES
  node.chain().m_currentEpochSwapFees += 5000000;
  node.chain().m_totalSwapFeesCollected += 5000000;
#else
  (void)node;
#endif
}

void checkEpochStateAcrossBoundary(const std::string& tag, uint32_t boundary, bool expectV11) {
  const AccountPublicAddress miner = newMinerAddress();
  const uint64_t epochDuration = parameters::TESTNET_EPOCH_DURATION_BLOCKS;
  EpochState running{};
  std::vector<char> cacheBytes;
  const std::filesystem::path cacheDir = scratchDirectory(tag + "_cache");
  std::string cacheFileName;

  {
    TestNode node(cacheDir, false);
    TEST(node.ok);
    cacheFileName = node.currency.blocksCacheFileName();
    TEST(boundary % epochDuration == 0);
    TEST(node.mineUpTo(miner, boundary - 1));
    injectNodeLocalFeesIfMutated(node);
    TEST(node.mineUpTo(miner, boundary + 2));
    TEST(node.storedMajorVersion(boundary) != 0);
    TEST((node.storedMajorVersion(boundary) >= BLOCK_MAJOR_VERSION_11) == expectV11);
    running = captureEpochState(node.chain());
    TEST(running.epochFees == 0 && running.totalFeesCollected == 0);

    node.chain().rebuildCache();
    TEST(node.chain().getCurrentBlockchainHeight() == boundary + 2);
    const EpochState rebuilt = captureEpochState(node.chain());
    TEST(rebuilt.epochFees == 0 && rebuilt.totalFeesCollected == 0);
    TEST(running == rebuilt);

    node.chain().m_currentEpochSwapFees = CACHE_MARKER_FEES;
    TEST(node.chain().storeCache());
    cacheBytes = readFileBytes(cacheDir / cacheFileName);
  }
  const std::filesystem::path cacheFile = cacheDir / cacheFileName;
  TEST(!cacheBytes.empty());
  TEST(static_cast<uint8_t>(cacheBytes[0]) == CURRENT_CACHE_ARCHIVE_VERSION);

  {
    writeFileBytes(cacheFile, cacheBytes);
    TestNode loaded(cacheDir, true);
    TEST(loaded.ok);
    TEST(loaded.chain().getCurrentBlockchainHeight() == boundary + 2);
    TEST(loaded.chain().getCurrentEpochSwapFees() == CACHE_MARKER_FEES);
    EpochState viaCache = captureEpochState(loaded.chain());
    viaCache.epochFees = 0;
    TEST(viaCache == running);
  }

  {
    std::vector<char> previousVersionCache = cacheBytes;
    previousVersionCache[0] = static_cast<char>(PREVIOUS_CACHE_ARCHIVE_VERSION);
    writeFileBytes(cacheFile, previousVersionCache);
    TestNode replayed(cacheDir, true);
    TEST(replayed.ok);
    TEST(replayed.chain().getCurrentBlockchainHeight() == boundary + 2);
    TEST(replayed.chain().getCurrentEpochSwapFees() == 0);
    TEST(captureEpochState(replayed.chain()) == running);
  }
  std::error_code ec;
  std::filesystem::remove_all(cacheDir, ec);

  const std::filesystem::path popDir = scratchDirectory(tag + "_pop");
  {
    TestNode popped(popDir, false);
    TEST(popped.ok);
    TEST(popped.mineUpTo(miner, boundary - 1));
    injectNodeLocalFeesIfMutated(popped);
    const EpochState preBoundary = captureEpochState(popped.chain());
    TEST(popped.mineUpTo(miner, boundary + 2));
    TEST((popped.storedMajorVersion(boundary) >= BLOCK_MAJOR_VERSION_11) == expectV11);
    TEST(popped.storedMajorVersion(boundary) != 0);
    TEST(popped.chain().rollbackBlockchainTo(boundary - 2));
    TEST(popped.chain().getCurrentBlockchainHeight() == boundary - 1);
    TEST(captureEpochState(popped.chain()) == preBoundary);
  }
  std::filesystem::remove_all(popDir, ec);
}

void testEpochStateMatchesAcrossBoundaries() {
  Logging::LoggerGroup log;
  const uint32_t v11Height = CurrencyBuilder(log).testnet(true).currency().upgradeHeight(BLOCK_MAJOR_VERSION_11);
  const uint32_t epoch = static_cast<uint32_t>(parameters::TESTNET_EPOCH_DURATION_BLOCKS);
  const uint32_t preV11Boundary = epoch;
  const uint32_t v11Boundary = (v11Height / epoch + 1) * epoch;
  TEST(preV11Boundary <= v11Height);
  checkEpochStateAcrossBoundary("prev11", preV11Boundary, false);
  checkEpochStateAcrossBoundary("v11", v11Boundary, true);
}

}  // namespace

int main() {
  testEpochStateMatchesAcrossBoundaries();
  fprintf(stderr, "=== Epoch swap-fee state tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
