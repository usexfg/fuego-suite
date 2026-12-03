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

// HEAT that one pool fill moves into (intoPool) or out of the reserve.
// Pool inventory is a maker/taker like any other order, so the auction's fee
// terms apply to it unchanged: a maker sell earns the price plus its rebate, a
// maker buy pays the price net of the rebate, and the rationed taker side pays
// the whole 1% fee on top (buy) or has it withheld from the proceeds (sell).
// cdFeeHeat is deliberately excluded: it settles into the CD accumulator, not
// the reserve. Blockchain settlement and popBlock reversal both use this, so
// the two cannot disagree about how much HEAT moved.
struct PoolHeatFlow {
  uint64_t amount = 0;    // HEAT atoms
  bool intoPool = false;  // true: reserveHeat += amount; false: reserveHeat -= amount
};

inline PoolHeatFlow poolFillHeatFlow(uint8_t side, bool isTaker,
                                     uint64_t heat,
                                     uint64_t cdFeeHeat, uint64_t rebateHeat) {
  PoolHeatFlow flow;
  const uint64_t fee = cdFeeHeat > UINT64_MAX - rebateHeat
      ? UINT64_MAX : cdFeeHeat + rebateHeat;
  if (side == 1) {
    // Pool ask: XFG leaves the pool, HEAT enters it.
    flow.intoPool = true;
    flow.amount = isTaker
        ? (heat > fee ? heat - fee : 0)
        : (heat > UINT64_MAX - rebateHeat ? UINT64_MAX : heat + rebateHeat);
  } else {
    // Pool bid: HEAT leaves the pool, XFG enters it.
    flow.amount = isTaker
        ? (heat > UINT64_MAX - fee ? UINT64_MAX : heat + fee)
        : (heat > rebateHeat ? heat - rebateHeat : 0);
  }
  return flow;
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
