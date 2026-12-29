// Copyright (c) 2017-2026 Fuego Developers

#include "SwapDaemon/SwapPairCatalog.h"
#include "SwapDaemon/SwapTypes.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/PriceOracle.h"
#include "SwapDaemon/Ethereum/EthRpcClient.h"
#include "CryptoNoteConfig.h"

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <set>
#include <string>

using namespace XfgSwap;

static void testLegacyIdsAreStable() {
  assert(static_cast<uint8_t>(SwapPair::SOL) == 0);
  assert(static_cast<uint8_t>(SwapPair::ETH) == 1);
  assert(static_cast<uint8_t>(SwapPair::POLYGON) == 11);
  assert(static_cast<uint8_t>(SwapPair::PULSECHAIN) == 23);
  assert(static_cast<uint8_t>(SwapPair::DOT) == 28);
}

static void testCatalogIsContiguousAndUnique() {
  assert(SWAP_PAIR_COUNT == 46);
  assert(MAX_SWAP_PAIR_INDEX == 45);
  std::set<std::string> keys;
  std::set<std::string> symbols;
  std::set<uint64_t> evmChainIds;
  size_t evmCount = 0;
  size_t adapterCount = 0;
  size_t stagedCount = 0;
  size_t gatedCount = 0;
  for (size_t i = 0; i < SWAP_PAIR_COUNT; ++i) {
    const auto& descriptor = SWAP_PAIR_CATALOG[i];
    assert(descriptor.id == i);
    assert(static_cast<uint8_t>(descriptor.pair) == i);
    assert(descriptor.minBlockTimeMs > 0);
    assert(descriptor.maxBlockTimeMs >= descriptor.minBlockTimeMs);
    assert(keys.insert(descriptor.key).second);
    assert(symbols.insert(descriptor.symbol).second);
    if (descriptor.family == SwapChainFamily::EVM) {
      ++evmCount;
      assert(descriptor.chainId != 0);
      assert(descriptor.decimals == 18);
      assert(evmChainIds.insert(descriptor.chainId).second);
    }
    if (descriptor.support == SwapPairSupport::ADAPTER) ++adapterCount;
    if (descriptor.support == SwapPairSupport::STAGED) ++stagedCount;
    if (descriptor.support == SwapPairSupport::GATED) {
      ++gatedCount;
      assert(isProtocolSwapPair(static_cast<uint8_t>(i)));
      assert(!isExecutableSwapPair(static_cast<uint8_t>(i)));
    }
    if (descriptor.support == SwapPairSupport::ACTIVE || descriptor.support == SwapPairSupport::ADAPTER)
      assert(isExecutableSwapPair(static_cast<uint8_t>(i)));
  }
  assert(evmCount == 32);
  assert(adapterCount == 0);
  assert(stagedCount == 4);
  assert(gatedCount == 40);
  std::set<std::string> open;
  for (const auto& descriptor : SWAP_PAIR_CATALOG)
    if (isExecutableSwapPair(descriptor.id)) open.insert(descriptor.key);
  // Ethereum is closed until a live test on Sepolia passes (owner, 2026-12-29).
  assert((open == std::set<std::string>{"btc", "ltc"}));
}

static void testActivationAndNames() {
  assert(!isProtocolSwapPair(static_cast<uint8_t>(SwapPair::SIA)));
  assert(!isProtocolSwapPair(static_cast<uint8_t>(SwapPair::ZANO)));
  assert(!isProtocolSwapPair(static_cast<uint8_t>(SwapPair::TON)));
  assert(!isProtocolSwapPair(static_cast<uint8_t>(SwapPair::DOT)));
  assert(isProtocolSwapPair(static_cast<uint8_t>(SwapPair::BEAM)));
  assert(static_cast<uint8_t>(SwapPair::BEAM) == 42);
  assert(swapPairDescriptor(SwapPair::BEAM)->family == SwapChainFamily::EVM);
  assert(swapPairDescriptor(SwapPair::ZANO)->family == SwapChainFamily::CRYPTONOTE);
  assert(swapPairDescriptor(SwapPair::BTC)->family == SwapChainFamily::UTXO);

  SwapPair pair{};
  assert(swapPairFromString("peaq", pair) && pair == SwapPair::PEAQ);
  assert(swapPairFromString("beam", pair) && pair == SwapPair::BEAM);
  assert(swapPairFromString("BSC", pair) && pair == SwapPair::BNB);
  assert(swapPairFromString("SC", pair) && pair == SwapPair::SIA);
  assert(!swapPairFromString("TEMPO", pair));
  assert(std::strcmp(swapPairToString(SwapPair::DOMA), "DOMA") == 0);
}

static void testDerivedMetadata() {
  assert(minMsPerBlock(SwapPair::SEI) == 200);
  assert(maxMsPerBlock(SwapPair::SEI) == 1000);
  assert(minMsPerBlock(SwapPair::ROOTSTOCK) == 15000);
  assert(maxMsPerBlock(SwapPair::ROOTSTOCK) == 60000);
  assert(maxMsPerTick(SwapPair::PEAQ) == 1000);
  assert(claimRunwayTicks(SwapPair::SEI) == 7200);
  uint64_t minimumWindow = 0;
  assert(minimumCounterpartyWindowTicks(SwapPair::SEI, 6, minimumWindow));
  assert(minimumWindow == 10800);
  assert(timelockOrderingOk(SwapPair::SEI, 100, 280, 1000, 44200));
  assert(!timelockOrderingOk(SwapPair::SEI, 100, 280, 0,
                             std::numeric_limits<uint64_t>::max()));
  assert(std::fabs(PriceOracle::ctrDivisor(SwapPair::BEAM) - 1e18) < 1.0);
  const auto* monad = swapPairDescriptor(SwapPair::MONAD);
  assert(monad && monad->chainId == 143);
}

static void testRpcEndpointParsing() {
  EthRpcClient avalanche("https://api.avax.network/ext/bc/C/rpc", 0);
  assert(avalanche.usesTls());
  assert(avalanche.endpointUrl() == "https://api.avax.network:443");
  assert(avalanche.rpcPath() == "/ext/bc/C/rpc");

  EthRpcClient local("127.0.0.1", 8545);
  assert(!local.usesTls());
  assert(local.endpointUrl() == "http://127.0.0.1:8545");
  assert(local.rpcPath() == "/");

  EthRpcClient tlsByPort("rpc.example", 443);
  assert(tlsByPort.usesTls());

  for (const std::string& invalid : {
      "https://rpc.example:0", "https://rpc.example:65536",
      "https://rpc.example:not-a-port"}) {
    bool rejected = false;
    try {
      EthRpcClient client(invalid, 0);
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    assert(rejected);
  }
}

static void expect(bool held, const std::string& what) {
  if (held) return;
  std::cerr << "FAIL: " << what << "\n";
  std::exit(1);
}

static void testTheNoteLockMargin() {
  const uint64_t xfgNow = 1000, ctrNow = 500000, confirmations = 6;
  for (SwapPair pair : {SwapPair::BTC, SwapPair::LTC, SwapPair::ETH}) {
    const std::string name = swapPairToString(pair);
    uint64_t minimum = 0;
    expect(minimumCounterpartyWindowTicks(pair, confirmations, minimum), name + " has a claim window");
    const uint64_t counter = defaultCounterLockTicks(pair, NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS, minimum);
    const uint64_t blockMs = CryptoNote::parameters::DIFFICULTY_TARGET * 1000ULL;
    const uint64_t counterAsXfg = (counter * maxMsPerTick(pair) + blockMs - 1) / blockMs;
    const auto refusal = [&](uint64_t xfgBlocks, uint64_t counterBlocks, uint32_t lead) {
      return noteTimelockRefusal(pair, confirmations, xfgNow, xfgNow + xfgBlocks, ctrNow, ctrNow + counterBlocks, lead);
    };
    expect(refusal(counterAsXfg + 120, counter, 0).empty(), name + ": 120 blocks past the counter timeout is enough");
    expect(refusal(counterAsXfg + 119, counter, 0) == "not enough time is left for a lock",
           name + ": 119 blocks past the counter timeout is not");
    expect(refusal(counterAsXfg + 134, counter, 14).empty(), name + ": the funding lead comes on top");
    expect(!refusal(counterAsXfg + 133, counter, 14).empty(), name + ": the funding lead is not part of the margin");
    expect(refusal(NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS, counter, 0).empty(), name + ": the default offer can be taken");
    expect(refusal(NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS, counter, 14).empty(), name + ": the default offer can be funded");
  }
}

static void testDeadlineTicks() {
  const uint64_t now = 1800000000ULL;
  for (SwapPair pair : {SwapPair::ETH, SwapPair::ARB, SwapPair::PULSECHAIN}) {
    const std::string name = swapPairToString(pair);
    uint64_t window = 0, noteWindow = 0;
    expect(deadlineClock(pair) == DeadlineClock::UnixTime, name + " deadlines are unix time");
    expect(minMsPerTick(pair) == 1000 && maxMsPerTick(pair) == 1000, name + ": a tick is a second");
    expect(claimRunwayTicks(pair) == 7200, name + ": the runway is two hours");
    expect(minimumCounterpartyWindowTicks(pair, 6, window) && window == 10800, name + ": finality plus runway");
    expect(noteLockWindowTicks(pair, 6, noteWindow) && noteWindow == 14400, name + ": a lock needs four hours");
    expect(defaultCounterLockTicks(pair, NOTE_DEFAULT_XFG_TIMEOUT_BLOCKS, window) == 36000,
           name + ": the default lock is ten hours");
    expect(notePairRefusal(pair, 6).empty(), name + " fits the 12-hour limit");
    expect(noteTimelockRefusal(pair, 6, 1000, 1210, now, now + 36000, 14).empty(), name + ": the default offer");
    expect(!noteTimelockRefusal(pair, 6, 1000, 1210, now, 21000000, 0).empty(),
           name + ": a block height is no deadline");
    expect(!noteTimelockRefusal(pair, 6, 1000, 1210, now, (now + 36000) * 1000, 0).empty(),
           name + ": milliseconds are no deadline");
  }
  struct Golden {
    SwapPair pair;
    uint64_t defaultLock;
    bool ordersTwoHundred;
  };
  for (const Golden golden : {Golden{SwapPair::BTC, 60, false}, Golden{SwapPair::LTC, 240, true}}) {
    const std::string name = swapPairToString(golden.pair);
    uint64_t window = 0, noteWindow = 0;
    expect(deadlineClock(golden.pair) == DeadlineClock::ChainHeight, name + " deadlines are heights");
    expect(claimRunwayTicks(golden.pair) == 30, name + " runway");
    expect(minimumCounterpartyWindowTicks(golden.pair, 6, window) && window == 36, name + " window");
    expect(noteLockWindowTicks(golden.pair, 6, noteWindow) && noteWindow == 42, name + " note window");
    expect(defaultCounterLockTicks(golden.pair, 210, window) == golden.defaultLock, name + " default lock");
    expect(timelockOrderingOk(golden.pair, 100, 280, 1000, 1120, 3600), name + " orders 120 blocks");
    expect(timelockOrderingOk(golden.pair, 100, 280, 1000, 1200, 3600) == golden.ordersTwoHundred,
           name + " orders 200 blocks as before");
  }
}

static void testAStoredDeadline() {
  SwapStateMachine saved;
  saved.params().swapId = std::string(64, 'a');
  saved.params().pair = SwapPair::ETH;
  saved.params().ctrDeadline = 1800000000ULL;
  saved.params().ctrRefundAttemptedAt = 1800007200ULL;
  const std::string json = saved.serialize();
  const SwapStateMachine loaded = SwapStateMachine::deserialize(json);
  expect(loaded.params().ctrDeadline == 1800000000ULL && loaded.params().ctrRefundAttemptedAt == 1800007200ULL,
         "a stored deadline reads back");
  std::string renamed = json;
  const size_t at = renamed.find("\"ctrDeadline\"");
  expect(at != std::string::npos, "the record names ctrDeadline");
  renamed.replace(at, 13, "\"ctrTimeoutBlock\"");
  bool refused = false;
  try {
    SwapStateMachine::deserialize(renamed);
  } catch (const std::exception&) {
    refused = true;
  }
  expect(refused, "a record without ctrDeadline is refused");
  const size_t format = renamed.find("\"escrowFormat\"");
  expect(format != std::string::npos, "the record names its escrow format");
  renamed.replace(renamed.find_first_of("0123456789", format), 1, "1");
  std::string refusal;
  try {
    SwapStateMachine::deserialize(renamed);
  } catch (const std::exception& error) {
    refusal = error.what();
  }
  expect(refusal.find("retired direct XFG escrow") != std::string::npos,
         "a retired escrow record keeps its own refusal: " + refusal);
}

int main() {
  testDeadlineTicks();
  testAStoredDeadline();
  testTheNoteLockMargin();
  testLegacyIdsAreStable();
  testCatalogIsContiguousAndUnique();
  testActivationAndNames();
  testDerivedMetadata();
  testRpcEndpointParsing();
  std::cout << "All swap pair catalog tests passed.\n";
  return 0;
}
