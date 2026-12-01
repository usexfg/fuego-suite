#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>
#include <functional>
#include <deque>
#include <tuple>
#include <chrono>
#include <type_traits>
#include <sstream>
#include <vector>
#include <set>
#include <memory>
#include <algorithm>
#include <iomanip>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <mutex>
#include <condition_variable>
#include <array>
#include <list>
#include <deque>

#include "CryptoNoteCore/SwapOfferRelay.h"

#include "crypto/crypto.h"
#include "crypto/hash.h"
#include "SwapDaemon/SwapPairCatalog.h"

namespace CryptoNote {
struct SwapOfferRelayTestAccess {
  static std::string generateOrderId(const SwapOfferRelay& relay, const SwapOrder& order) { return relay.generateOrderId(order); }
  static void insertOrderIntoBook(SwapOfferRelay& relay, SwapOrder order) { relay.insertOrderIntoBook(std::move(order)); }
  static auto& orderBooks(SwapOfferRelay& relay) { return relay.m_orderBooks; }
  static auto& allOrders(SwapOfferRelay& relay) { return relay.m_allOrders; }
};
}

using namespace CryptoNote;

static int g_pass = 0;
static int g_fail = 0;
#define CHECK(cond, msg) do { \
  if (cond) { ++g_pass; std::cout << "  PASS: " << msg << "\n"; } \
  else { ++g_fail; std::cerr << "  FAIL: " << msg << "\n"; } \
} while (0)

namespace {

alignas(16) unsigned char g_unusedCoreStorage[16];
alignas(16) unsigned char g_unusedNodeServerStorage[16];

SwapOfferRelay makeRelayWithoutNetwork() {
  return SwapOfferRelay(*reinterpret_cast<core*>(g_unusedCoreStorage),
                        *reinterpret_cast<NodeServer*>(g_unusedNodeServerStorage),
                        nullptr);
}

uint8_t firstPairWhere(bool executable) {
  for (uint8_t pair = 0; pair <= SwapOfferRelay::MAX_PAIR_INDEX; ++pair) {
    if (XfgSwap::isExecutableSwapPair(pair) == executable) return pair;
  }
  return 0xFF;
}

SwapOrder makeOrder(SwapOrder::Side side, uint8_t pair, uint64_t price, uint64_t amount,
                    uint64_t nonce, const Crypto::PublicKey& pub, const Crypto::SecretKey& sec,
                    const SwapOfferRelay& relay) {
  SwapOrder order;
  order.side = side;
  order.pair = pair;
  order.price = price;
  order.amount = amount;
  order.nonce = nonce;
  order.makerPubKey = pub;
  order.ttlBlocks = 100;
  order.orderId = SwapOfferRelayTestAccess::generateOrderId(relay, order);
  Crypto::Hash idHash;
  Common::podFromHex(order.orderId, idHash);
  Crypto::generate_signature(idHash, pub, sec, order.signature);
  return order;
}

COMMAND_ORDER_OPEN::request toOpenMessage(const SwapOrder& order) {
  COMMAND_ORDER_OPEN::request msg;
  msg.orderId = order.orderId;
  msg.side = static_cast<uint8_t>(order.side);
  msg.pair = order.pair;
  msg.price = order.price;
  msg.amount = order.amount;
  msg.makerPubKey = order.makerPubKey;
  msg.signature = order.signature;
  msg.nonce = order.nonce;
  msg.timestamp = order.timestamp;
  msg.ttlBlocks = order.ttlBlocks;
  msg.postedHeight = order.postedHeight;
  return msg;
}

bool bookIsEmpty(SwapOfferRelay& relay, uint8_t pair) {
  return SwapOfferRelayTestAccess::orderBooks(relay)[pair].asks.empty() && SwapOfferRelayTestAccess::orderBooks(relay)[pair].bids.empty();
}

}

int main() {
  const uint8_t executablePair = firstPairWhere(true);
  const uint8_t nonExecutablePair = firstPairWhere(false);
  CHECK(executablePair != 0xFF && nonExecutablePair != 0xFF, "catalog has executable and non-executable pairs");

  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);

  std::cout << "gossiped ORDER_OPEN\n";
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder order = makeOrder(SwapOrder::Side::ASK, executablePair, 1000, 500, 1, pub, sec, relay);
    relay.handleOrderOpen(toOpenMessage(order));
    CHECK(!bookIsEmpty(relay, executablePair) && SwapOfferRelayTestAccess::allOrders(relay).size() == 1,
          "executable pair order enters the book");
  }
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder order = makeOrder(SwapOrder::Side::ASK, nonExecutablePair, 1000, 500, 1, pub, sec, relay);
    relay.handleOrderOpen(toOpenMessage(order));
    CHECK(bookIsEmpty(relay, nonExecutablePair) && SwapOfferRelayTestAccess::allOrders(relay).empty(),
          "non-executable pair order leaves the book unchanged");
  }

  std::cout << "book internals\n";
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder order = makeOrder(SwapOrder::Side::ASK, nonExecutablePair, 1000, 500, 1, pub, sec, relay);
    SwapOfferRelayTestAccess::insertOrderIntoBook(relay, order);
    CHECK(bookIsEmpty(relay, nonExecutablePair), "insertOrderIntoBook refuses a non-executable pair");
  }
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder resting = makeOrder(SwapOrder::Side::BID, nonExecutablePair, 1000, 500, 1, pub, sec, relay);
    SwapOfferRelayTestAccess::orderBooks(relay)[nonExecutablePair].bids[resting.price].orders.push_back(resting);
    SwapOfferRelayTestAccess::allOrders(relay)[resting.orderId] = resting;
    auto fills = relay.matchOrder(SwapOrder::Side::ASK, nonExecutablePair, 900, 200);
    CHECK(fills.empty(), "matchOrder produces no fills on a non-executable pair");
  }
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder resting = makeOrder(SwapOrder::Side::BID, executablePair, 1000, 500, 1, pub, sec, relay);
    SwapOfferRelayTestAccess::orderBooks(relay)[executablePair].bids[resting.price].orders.push_back(resting);
    resting.filled = 0;
    SwapOfferRelayTestAccess::allOrders(relay)[resting.orderId] = resting;
    auto fills = relay.matchOrder(SwapOrder::Side::ASK, executablePair, 900, 200);
    CHECK(fills.size() == 1, "matchOrder still fills on an executable pair");
  }

  std::cout << "taker ASK fully fills the best bid\n";
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder best = makeOrder(SwapOrder::Side::BID, executablePair, 1000, 500, 1, pub, sec, relay);
    SwapOrder lower = makeOrder(SwapOrder::Side::BID, executablePair, 900, 500, 2, pub, sec, relay);
    for (const SwapOrder& bid : {best, lower}) {
      SwapOfferRelayTestAccess::orderBooks(relay)[executablePair].bids[bid.price].orders.push_back(bid);
      SwapOfferRelayTestAccess::allOrders(relay)[bid.orderId] = bid;
    }
    auto fills = relay.matchOrder(SwapOrder::Side::ASK, executablePair, 900, 500);
    const auto& bids = SwapOfferRelayTestAccess::orderBooks(relay)[executablePair].bids;
    CHECK(fills.size() == 1 && fills[0].makerOrderId == best.orderId, "best bid is the one filled");
    CHECK(bids.size() == 1 && bids.count(lower.price) == 1, "only the filled price level is removed");
  }
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder bid = makeOrder(SwapOrder::Side::BID, executablePair, 1000, 500, 1, pub, sec, relay);
    SwapOrder ask = makeOrder(SwapOrder::Side::ASK, executablePair, 900, 500, 2, pub, sec, relay);
    relay.handleOrderOpen(toOpenMessage(bid));
    relay.handleOrderOpen(toOpenMessage(ask));
    CHECK(bookIsEmpty(relay, executablePair), "gossiped crossing ASK fully fills the gossiped BID");
  }
  {
    SwapOfferRelay relay = makeRelayWithoutNetwork();
    SwapOrder ask = makeOrder(SwapOrder::Side::ASK, executablePair, 1000, 500, 1, pub, sec, relay);
    SwapOrder bid = makeOrder(SwapOrder::Side::BID, executablePair, 1100, 500, 2, pub, sec, relay);
    relay.handleOrderOpen(toOpenMessage(ask));
    relay.handleOrderOpen(toOpenMessage(bid));
    CHECK(bookIsEmpty(relay, executablePair), "gossiped crossing BID fully fills the gossiped ASK");
  }

  std::cout << "\n" << g_pass << " passed, " << g_fail << " failed\n";
  return g_fail == 0 ? 0 : 1;
}
