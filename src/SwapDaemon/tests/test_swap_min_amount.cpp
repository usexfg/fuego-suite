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

// The minimum swap is enforced wherever the daemon accepts a swap amount: the RPC,
// SwapDaemon::initiate, SwapDaemon::accept, and managed offers.

#include "SwapDaemon/OfferManager.h"
#include "SwapDaemon/RpcServer.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/SwapTypes.h"
#include "Common/JsonValue.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/SwapOfferRelay.h"
#include "Logging/StreamLogger.h"
#include "Logging/ConsoleLogger.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <sstream>
#include <string>

namespace XfgSwap {
struct RpcServerTestAccess {
  static std::string dispatch(RpcServer& server, const std::string& request) { return server.dispatch(request); }
};
}  // namespace XfgSwap

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n", label.c_str());
  }
}

static const uint64_t kBelow = MINIMUM_SWAP_XFG_AMOUNT - 1;
static const uint64_t kAt = MINIMUM_SWAP_XFG_AMOUNT;
static const uint64_t kAbove = MINIMUM_SWAP_XFG_AMOUNT + SWAP_AMOUNT_GRANULARITY;
static const uint64_t kDusty = MINIMUM_SWAP_XFG_AMOUNT + 1;
static const char* kDustRefusal = "would leave dust";
static const char* kRefusal = "below the minimum swap amount";

static std::filesystem::path freshDir(const std::string& tag) {
  return std::filesystem::temp_directory_path() /
         ("xfg-min-swap-" + tag + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
}

static void testConstantAndPredicate() {
  check(MINIMUM_SWAP_XFG_AMOUNT == CryptoNote::parameters::COIN / 10, "minimum swap is 0.1 XFG");
  check(MINIMUM_SWAP_XFG_AMOUNT == 1000000, "minimum swap is 1,000,000 atoms");
  check(!isSwapAmountAtLeastMinimum(999999), "999,999 is below the minimum");
  check(isSwapAmountAtLeastMinimum(1000000), "1,000,000 is accepted");
  check(isSwapAmountAtLeastMinimum(1000001), "1,000,001 is at least the minimum");
  const uint64_t feeShare = CryptoNote::swapSideFee(MINIMUM_SWAP_XFG_AMOUNT, true);
  check(feeShare == 10000, "each side's consensus fee on the minimum swap is 10,000 atoms");
  check(feeShare >= CryptoNote::parameters::MINIMUM_FEE + CryptoNote::parameters::DEFAULT_DUST_THRESHOLD + 1,
        "that fee covers the claim network fee and leaves more than dust");
  check(CryptoNote::swapEscrowAmountPaysClaim(MINIMUM_SWAP_XFG_AMOUNT, true, CryptoNote::parameters::MINIMUM_FEE),
        "the minimum swap is above the consensus escrow floor");
  check(CryptoNote::swapEscrowAmountPaysClaim(900100, true, CryptoNote::parameters::MINIMUM_FEE) &&
        !CryptoNote::swapEscrowAmountPaysClaim(900099, true, CryptoNote::parameters::MINIMUM_FEE),
        "the consensus escrow floor is 900,100 atoms");
}

static std::string rpcInitiateMessage(RpcServer& server, uint64_t amount) {
  const std::string request =
      R"({"jsonrpc":"2.0","id":5,"method":"initiate_swap","params":{"pair":"bch","xfg_amount":")" +
      std::to_string(amount) + R"(","ctr_amount":"100000","peer":"203.0.113.7:18888","role":"alice"}})";
  const Common::JsonValue response = Common::JsonValue::fromString(RpcServerTestAccess::dispatch(server, request));
  return response.contains("error") ? response("error")("message").getString() : std::string("no error");
}

static void testRpcInitiate() {
  Logging::ConsoleLogger logger(Logging::ERROR);
  const auto dir = freshDir("rpc");
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    RpcServer server(daemon, logger, std::string(64, 'a'));
    check(rpcInitiateMessage(server, kBelow).find(kRefusal) != std::string::npos, "RPC initiate refuses 999,999");
    check(rpcInitiateMessage(server, kAt).find(kRefusal) == std::string::npos, "RPC initiate gets past the amount rule at 1,000,000");
    check(rpcInitiateMessage(server, kAbove).find(kRefusal) == std::string::npos &&
              rpcInitiateMessage(server, kAbove).find(kDustRefusal) == std::string::npos,
          "RPC initiate gets past the amount rules at 1,100,000");
    check(rpcInitiateMessage(server, kDusty).find(kDustRefusal) != std::string::npos, "RPC initiate refuses 1,000,001 as dust-leaving");
  }
  std::filesystem::remove_all(dir);
}

static SwapParams sampleParams(uint64_t amount) {
  SwapParams params{};
  params.swapId = std::string(64, '1');
  params.pair = SwapPair::BCH;
  params.role = SwapRole::ALICE;
  params.xfgAmount = amount;
  params.ctrAmount = 100000;
  return params;
}

static void testDaemonInitiate() {
  std::ostringstream captured;
  Logging::StreamLogger logger(captured, Logging::ERROR);
  const auto dir = freshDir("initiate");
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    for (uint64_t amount : {kBelow, kAt, kAbove}) {
      captured.str("");
      SwapParams params = sampleParams(amount);
      daemon.initiate(params);
      const bool refused = captured.str().find(kRefusal) != std::string::npos;
      check(refused == (amount == kBelow), "SwapDaemon::initiate names the minimum only for " + std::to_string(kBelow) +
                                               " (amount " + std::to_string(amount) + ")");
    }
    captured.str("");
    SwapParams dusty = sampleParams(kDusty);
    daemon.initiate(dusty);
    check(captured.str().find(kDustRefusal) != std::string::npos, "SwapDaemon::initiate refuses a dust-leaving amount");
  }
  std::filesystem::remove_all(dir);
}

static void testDaemonAccept() {
  std::ostringstream captured;
  Logging::StreamLogger logger(captured, Logging::ERROR);
  const auto dir = freshDir("accept");
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    for (uint64_t amount : {kBelow, kAt, kAbove}) {
      SwapParams params = sampleParams(amount);
      params.swapId = std::string(56, '0') + std::to_string(amount);
      SwapStateMachine sm(params);
      check(sm.currentState() == SwapState::INITIATED, "a new swap record starts INITIATED");
      check(daemon.database().saveSwap(sm), "swap saved for accept test");
      const SwapDaemon::AcceptResult result = daemon.accept(params.swapId);
      const bool refused = result.warning.find(kRefusal) != std::string::npos;
      check(refused == (amount == kBelow), "SwapDaemon::accept names the minimum only for " + std::to_string(kBelow) +
                                               " (amount " + std::to_string(amount) + ")");
    }
    {
      SwapParams params = sampleParams(kDusty);
      params.swapId = std::string(56, '0') + "dusty";
      SwapStateMachine sm(params);
      daemon.database().saveSwap(sm);
      check(daemon.accept(params.swapId).warning.find(kDustRefusal) != std::string::npos,
            "SwapDaemon::accept refuses a dust-leaving amount");
    }
  }
  std::filesystem::remove_all(dir);
}

static void testManagedOffers() {
  Logging::ConsoleLogger logger(Logging::FATAL);
  // loadConfigFromJson never touches the relay, which needs a running node to construct.
  alignas(CryptoNote::SwapOfferRelay) static unsigned char relayStorage[1];
  CryptoNote::SwapOfferRelay& relay = *reinterpret_cast<CryptoNote::SwapOfferRelay*>(relayStorage);
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  const auto managerLoading = [&](uint64_t amount) {
    OfferManager manager(relay, sec, pub, logger, [](uint8_t) { return true; }, [](uint8_t) { return uint64_t(1); });
    const std::string json = R"({"offers":[{"pair":3,"xfgAmount":)" + std::to_string(amount) + R"(,"slippagePct":5}]})";
    return manager.loadConfigFromJson(json) ? manager.activeOfferCount() : size_t(999);
  };
  check(managerLoading(kBelow) == 0, "a managed offer of 999,999 is not loaded");
  check(managerLoading(kAt) == 1, "a managed offer of 1,000,000 is loaded");
  check(managerLoading(kAbove) == 1, "a managed offer of 1,100,000 is loaded");
  check(managerLoading(kDusty) == 0, "a managed offer of 1,000,001 is not loaded");
}

int main() {
  testConstantAndPredicate();
  testRpcInitiate();
  testDaemonInitiate();
  testDaemonAccept();
  testManagedOffers();
  std::printf("test_swap_min_amount: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
