// Copyright (c) 2026 Fuego Developers
//
// Per-block call auction over tx-extra-backed limit deposits.
// Matches at a single clearing price that maximizes executed volume (exchange
// opening-auction rules), with deterministic tie-breaks and price-time
// priority. Pure integer math: price discovery comes from the crossing of
// committed orders, not from the AMM ratio. Pool depth-band makers participate
// as makers; the AMM curve is only the post-auction backstop.

#pragma once

#include <cstdint>
#include <vector>
#include "crypto/hash.h"

namespace CryptoNote {

// Reserved orderId prefix marking protocol market-maker orders. Defined here so
// both the auction and settlement validation agree on one value; a user deposit
// carrying this prefix would be dispatched to the pool-as-maker branch.
constexpr uint8_t POOL_ORDER_ID_PREFIX = 0xF0;

// Single source of truth for the reserved-prefix test. A deposit's orderId is
// attacker-supplied, so admission (validateSettlement), gossip
// (OrderbookMempool) and settlement dispatch must all agree on this predicate.
inline bool isPoolOrderId(const Crypto::Hash& orderId) {
  return orderId.data[0] == POOL_ORDER_ID_PREFIX;
}

struct AuctionOrder {
  Crypto::Hash orderId;
  uint64_t price;        // canonical: HEAT atomics per XFG atomic × COIN
  uint64_t volumeXfg;    // XFG atomics
  uint32_t createdHeight; // deposit height; 0 marks a pool-generated order
  Crypto::Hash addressHash;
};

struct AuctionFill {
  Crypto::Hash orderId;
  uint8_t side;      // 0 = bid (BUY_XFG), 1 = ask (SELL_XFG)
  uint64_t fillXfg;  // XFG atomics exchanged
  uint64_t heat;     // fillXfg × clearingPrice / COIN (price value of the fill)
  uint64_t cdFeeHeat = 0;   // taker fills: CD share of the 1% fee (HEAT)
  uint64_t rebateHeat = 0;  // maker fills: maker share of the 1% fee (HEAT)
};

struct AuctionResult {
  bool crossed = false;
  uint64_t clearingPrice = 0;
  uint64_t matchedVolume = 0;
  bool takerIsBid = false;   // which side was rationed (paid the fee); false on exact tie
  bool hasTaker = false;
  std::vector<AuctionFill> fills;
};


// Bids (BUY_XFG) sorted price-desc; asks (SELL_XFG) sorted price-asc.
// prevPclear: last block's clearing price, used only for tie-breaks.
// blockMajorVersion: selects the taker-fee split (parameters::hearthCdSharePct).
// Pool-generated orders (0xF0 id prefix) are matched like any other maker, but
// sort behind user orders at an equal price: the orchestrator regenerates the
// band from reserves on a trigger schedule, so createdHeight=0 is a marker, not
// an age, and must not read as permanent time priority.
AuctionResult runAuction(const std::vector<AuctionOrder>& bids,
                         const std::vector<AuctionOrder>& asks,
                         uint64_t prevPclear,
                         uint8_t blockMajorVersion);

} // namespace CryptoNote
