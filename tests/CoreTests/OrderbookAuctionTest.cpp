// Copyright (c) 2026 Fuego Developers
//
// Unit tests for the per-block call auction (OrderbookAuction).

#include "CryptoNoteCore/OrderbookAuction.h"
#include "CryptoNoteCore/OrderbookCacheState.h"
#include "CryptoNoteConfig.h"
#include "Common/Int128.h"
#include "Common/MemoryInputStream.h"
#include "Common/VectorOutputStream.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Serialization/SerializationOverloads.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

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

static Crypto::Hash makeHash(uint8_t v) {
  Crypto::Hash h;
  memset(h.data, v, sizeof(h.data));
  return h;
}

static AuctionOrder bid(uint8_t id, uint64_t price, uint64_t vol, uint32_t height, uint8_t hashByte = 0) {
  AuctionOrder o;
  o.orderId = makeHash(id);
  o.price = price;
  o.volumeXfg = vol;
  o.createdHeight = height;
  o.addressHash = makeHash(hashByte);
  return o;
}

static AuctionOrder ask(uint8_t id, uint64_t price, uint64_t vol, uint32_t height, uint8_t hashByte = 0) {
  return bid(id, price, vol, height, hashByte);
}

static uint64_t P = parameters::COIN; // price unit (1 HEAT per XFG × COIN)

// The taker-fee split is versioned. These tests pin v11 unless they say
// otherwise; testFeeSplitFlipsAtV12 covers the v12 side.
static AuctionResult runAuctionV11(const std::vector<AuctionOrder>& bids,
                                   const std::vector<AuctionOrder>& asks,
                                   uint64_t prevPclear) {
  return runAuction(bids, asks, prevPclear, BLOCK_MAJOR_VERSION_11);
}

void testNoCrossing() {
  std::vector<AuctionOrder> bids = { bid(1, 2 * P, 100, 10, 1) };
  std::vector<AuctionOrder> asks = { ask(2, 3 * P, 100, 10, 2) };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(!r.crossed);
  TEST(r.matchedVolume == 0);
}

void testBasicCrossingMaxVolume() {
  // Bids: 3.0×100, 2.0×100 ; Asks: 1.0×100, 2.5×50
  // bidVol(p): 1P→200, 2P→200, 2.5P→100, 3P→100
  // askVol(p): 1P→100, 2P→100, 2.5P→150, 3P→150
  // vol(p):    100,      100,      100,        100  (all tied)
  // imbalance: 100,      100,       50,         50  → 2.5P or 3P
  // prevPclear = 1P → closest is 2.5P.
  std::vector<AuctionOrder> bids = { bid(1, 3 * P, 100, 10, 1), bid(2, 2 * P, 100, 10, 2) };
  std::vector<AuctionOrder> asks = { ask(3, 1 * P, 100, 10, 3), ask(4, (uint64_t)(2.5 * P), 50, 10, 4) };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  TEST(r.clearingPrice == (uint64_t)(2.5 * P));
  TEST(r.matchedVolume == 100);
  // Bid@3.0 fills 100 (only bid ≥ p*); ask@1.0 fills 100 (< p*), ask@2.5 unrationed (0).
  uint64_t bidFill = 0, askFill = 0;
  for (const auto& f : r.fills) {
    if (f.side == 0) bidFill += f.fillXfg; else askFill += f.fillXfg;
  }
  TEST(bidFill == 100);
  TEST(askFill == 100);
}

void testTimePriorityRationing() {
  // One price level on both sides; asks larger — bids fill fully, asks ration by time.
  std::vector<AuctionOrder> bids = { bid(1, 2 * P, 100, 10, 1) };
  std::vector<AuctionOrder> asks = { ask(2, 2 * P, 60, 20, 2), ask(3, 2 * P, 60, 30, 3) };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  TEST(r.matchedVolume == 100);
  uint64_t earlyFill = 0, lateFill = 0;
  for (const auto& f : r.fills) {
    if (f.side != 1) continue;
    if (memcmp(f.orderId.data, makeHash(2).data, 32) == 0) earlyFill += f.fillXfg;
    else lateFill += f.fillXfg;
  }
  TEST(earlyFill == 60);   // older order (height 20) fills fully first
  TEST(lateFill == 40);    // remainder from the younger order
}

void testOverFillRegression() {
  // Regression for the rationing underflow: the winning price is an ASK price
  // with bid volume above it exceeding matchedVolume. Bids must ration.
  std::vector<AuctionOrder> bids = { bid(1, 100 * P, 90, 10, 1) };
  std::vector<AuctionOrder> asks = { ask(2, 40 * P, 50, 10, 2) };
  AuctionResult r = runAuctionV11(bids, asks, 0);
  TEST(r.crossed);
  TEST(r.matchedVolume == 50);
  uint64_t bidFill = 0, askFill = 0;
  for (const auto& f : r.fills) {
    if (f.side == 0) bidFill += f.fillXfg; else askFill += f.fillXfg;
  }
  TEST(bidFill == 50);
  TEST(askFill == 50);

  // Mirror: winning price is a BID price, asks above it exceed matchedVolume.
  std::vector<AuctionOrder> bids2 = { bid(3, 200 * P, 50, 10, 3) };
  std::vector<AuctionOrder> asks2 = { ask(4, 100 * P, 90, 10, 4) };
  AuctionResult r2 = runAuctionV11(bids2, asks2, 200 * P);
  TEST(r2.crossed);
  TEST(r2.matchedVolume == 50);
  uint64_t bidFill2 = 0, askFill2 = 0;
  for (const auto& f : r2.fills) {
    if (f.side == 0) bidFill2 += f.fillXfg; else askFill2 += f.fillXfg;
  }
  TEST(bidFill2 == 50);
  TEST(askFill2 == 50);
}

void testMaxVolumeSelection() {
  // Bids 3P×100, 2.5P×100 ; Asks 1P×100, 2P×200.
  // vol(p): 1P→100, 2P→200, 2.5P→200, 3P→100 → max 200 at {2P, 2.5P}
  // imbalance: 2P→100, 2.5P→100 → prevPclear=2P → 2P wins (dist 0).
  std::vector<AuctionOrder> bids = { bid(1, 3 * P, 100, 10, 1), bid(2, (uint64_t)(2.5 * P), 100, 10, 2) };
  std::vector<AuctionOrder> asks = { ask(3, 1 * P, 100, 10, 3), ask(4, 2 * P, 200, 10, 4) };
  AuctionResult r = runAuctionV11(bids, asks, 2 * P);
  TEST(r.crossed);
  TEST(r.clearingPrice == 2 * P);
  TEST(r.matchedVolume == 200);
  uint64_t bidFill = 0, askFill = 0;
  for (const auto& f : r.fills) {
    if (f.side == 0) bidFill += f.fillXfg; else askFill += f.fillXfg;
  }
  TEST(bidFill == 200);
  TEST(askFill == 200);
}

void testTieBreakImbalanceThenPrice() {
  // Two candidate prices with equal volume; the less-imbalanced one wins.
  std::vector<AuctionOrder> bids = { bid(1, 2 * P, 100, 10, 1), bid(2, 3 * P, 100, 10, 2) };
  std::vector<AuctionOrder> asks = { ask(3, 1 * P, 100, 10, 3) };
  // p=1: bidVol=200, askVol=100 → vol 100, imb 100
  // p=2: bidVol=200, askVol=100 → vol 100, imb 100
  // p=3: bidVol=100, askVol=100 → vol 100, imb 0 ← wins
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  TEST(r.clearingPrice == 3 * P);
  TEST(r.matchedVolume == 100);
}

void testOrdersMatchOnPriceTimePriority() {
  // Matching is price-time priority over the order set. Two orders carrying the
  // same claim key are simply two orders and clear like any other crossing pair.
  std::vector<AuctionOrder> bids = { bid(1, 2 * P, 100, 10, 7) };
  std::vector<AuctionOrder> asks = { ask(2, 1 * P, 100, 20, 7) };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  TEST(r.matchedVolume == 100);
  // p=1P and p=2P both give volume 100 and zero imbalance; prev-price proximity
  // (prevPclear = 1P) selects 1P.
  TEST(r.clearingPrice == P);
  uint64_t bidFill = 0, askFill = 0;
  for (const auto& f : r.fills) {
    if (f.side == 0) bidFill += f.fillXfg; else askFill += f.fillXfg;
  }
  TEST(bidFill == 100);
  TEST(askFill == 100);
}

void testUserOrdersWinSamePriceTies() {
  // Pool depth-band makers are recycled from reserves and carry
  // createdHeight=0. That marker must not read as time priority: at an equal
  // price a resting user order fills first. The tie is on the rationed (taker)
  // side, so the user fill pays the 1% taker fee the pool fill would have paid;
  // clearing price and matched volume are unchanged.
  const Crypto::Hash poolId = makeHash(POOL_ORDER_ID_PREFIX);
  const Crypto::Hash userBidId = makeHash(0x11);
  const Crypto::Hash userAskId = makeHash(0x22);

  auto fillFor = [](const AuctionResult& r, const Crypto::Hash& id) -> const AuctionFill* {
    for (const auto& f : r.fills) {
      if (memcmp(f.orderId.data, id.data, 32) == 0) return &f;
    }
    return nullptr;
  };
  auto fillOf = [&](const AuctionResult& r, const Crypto::Hash& id) -> uint64_t {
    const AuctionFill* f = fillFor(r, id);
    return f ? f->fillXfg : 0;
  };

  { // Bid side: bids aggregate 200, only 100 matches → the user bid fills.
    std::vector<AuctionOrder> bids = {
      bid(POOL_ORDER_ID_PREFIX, 2 * P, 100, 0),     // pool maker
      bid(0x11, 2 * P, 100, 50),                    // user deposit
    };
    std::vector<AuctionOrder> asks = { ask(0x22, 2 * P, 100, 60) };
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(r.matchedVolume == 100);
    TEST(fillOf(r, userBidId) == 100);
    TEST(fillOf(r, poolId) == 0);
    // 100 XFG at 2×COIN = 200 HEAT; the 1% taker fee is 2 HEAT.
    TEST(r.hasTaker && r.takerIsBid);
    const AuctionFill* f = fillFor(r, userBidId);
    TEST(f != nullptr && f->cdFeeHeat + f->rebateHeat == 2);
  }

  { // Ask side: asks aggregate 200, only 100 matches → the user ask fills.
    std::vector<AuctionOrder> bids = { bid(0x33, 2 * P, 100, 60) };
    std::vector<AuctionOrder> asks = {
      ask(POOL_ORDER_ID_PREFIX, 2 * P, 100, 0),     // pool maker
      ask(0x22, 2 * P, 100, 50),                    // user deposit
    };
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(r.matchedVolume == 100);
    TEST(fillOf(r, userAskId) == 100);
    TEST(fillOf(r, poolId) == 0);
    TEST(r.hasTaker && !r.takerIsBid);
    const AuctionFill* f = fillFor(r, userAskId);
    TEST(f != nullptr && f->cdFeeHeat + f->rebateHeat == 2);
  }

  { // Price priority still dominates when both orders are eligible: the pool
    // bid's better price earns it the fill before the user bid at p*.
    std::vector<AuctionOrder> bids = {
      bid(POOL_ORDER_ID_PREFIX, 3 * P, 100, 0),     // pool maker at a better price
      bid(0x11, 2 * P, 100, 50),                    // user deposit at p*
    };
    std::vector<AuctionOrder> asks = { ask(0x22, 2 * P, 150, 60) };
    // p=2P: bidVol 200, askVol 150 → vol 150; p=3P: bidVol 100, askVol 150 → vol 100.
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(r.clearingPrice == 2 * P);
    TEST(r.matchedVolume == 150);
    TEST(fillOf(r, poolId) == 100);
    TEST(fillOf(r, userBidId) == 50);
  }

  { // Mixed groups: every user bid at p* fills before any pool bid, and time
    // order still decides within each group.
    AuctionOrder poolA = bid(POOL_ORDER_ID_PREFIX, 2 * P, 40, 0);
    poolA.orderId.data[1] = 0x44;                   // pool, earlier hash
    AuctionOrder poolB = bid(POOL_ORDER_ID_PREFIX, 2 * P, 40, 0);
    poolB.orderId.data[1] = 0x45;                   // pool, later hash
    std::vector<AuctionOrder> bids = {
      poolA,
      bid(0x11, 2 * P, 40, 50),                     // user, earlier deposit
      bid(0x12, 2 * P, 40, 60),                     // user, later deposit
      poolB,
    };
    std::vector<AuctionOrder> asks = { ask(0x22, 2 * P, 100, 70) };
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(r.matchedVolume == 100);
    TEST(fillOf(r, makeHash(0x11)) == 40);
    TEST(fillOf(r, makeHash(0x12)) == 40);
    TEST(fillOf(r, poolA.orderId) == 20);
    TEST(fillOf(r, poolB.orderId) == 0);
  }

  { // Tie on the non-rationed (maker) side: both orders fill in full and no
    // fee is charged, because neither side is rationed.
    std::vector<AuctionOrder> bids = {
      bid(POOL_ORDER_ID_PREFIX, 2 * P, 50, 0),
      bid(0x11, 2 * P, 50, 50),
    };
    std::vector<AuctionOrder> asks = { ask(0x22, 2 * P, 100, 60) };
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(r.matchedVolume == 100);
    TEST(fillOf(r, poolId) == 50);
    TEST(fillOf(r, userBidId) == 50);
    TEST(!r.hasTaker);
    bool noFee = true;
    for (const auto& f : r.fills) noFee = noFee && f.cdFeeHeat == 0 && f.rebateHeat == 0;
    TEST(noFee);
  }

  { // Pool-only crossing book: the tie-break must not drop pool makers when no
    // user order is present.
    AuctionOrder poolBid = bid(POOL_ORDER_ID_PREFIX, 3 * P, 100, 0);
    AuctionOrder poolAsk = ask(POOL_ORDER_ID_PREFIX, 2 * P, 100, 0);
    poolAsk.orderId.data[1] = 0x01;
    AuctionResult r = runAuctionV11({poolBid}, {poolAsk}, P);
    TEST(r.crossed);
    TEST(r.matchedVolume == 100);
    TEST(r.fills.size() == 2);
  }
}

void testFeeConservation() {
  // Taker side pays the full 1%: Σ fee = Σ cd (accumulator) + Σ reb (rebate
  // pool); the maker side receives exactly the pool. Conservation across sides.
  std::vector<AuctionOrder> bids = {
    bid(1, 2 * P, 100, 10, 1),
    bid(2, 2 * P, 200, 11, 2),   // bids aggregate 300
  };
  std::vector<AuctionOrder> asks = {
    ask(3, 2 * P, 100, 20, 3),   // asks aggregate 100 → asks are the maker side
  };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  TEST(r.matchedVolume == 100);
  TEST(r.hasTaker);
  TEST(r.takerIsBid == true);

  uint64_t cdSum = 0, rebTakerSum = 0, rebMakerSum = 0;
  for (const auto& f : r.fills) {
    cdSum += f.cdFeeHeat;
    if (f.side == 0) rebTakerSum += f.rebateHeat;   // taker bids pay the rebate
    else rebMakerSum += f.rebateHeat;               // maker asks receive it
  }
  // Conservation: taker paid rebates == maker received rebates.
  TEST(rebTakerSum == rebMakerSum);
  // Total fee charged ≈ 1% of matched notional (floor tolerance ± #fills).
  uint64_t expectedFee = static_cast<uint64_t>(
      ((uint128_t)r.matchedVolume * 2 * P * parameters::HEARTH_FEE_BPS)
        / (parameters::HEARTH_FEE_DIVISOR * parameters::COIN));
  uint64_t totalFee = cdSum + rebTakerSum;
  TEST(totalFee <= expectedFee);
  TEST(expectedFee - totalFee < 4);
  // v11 split: 30% CD / 70% maker.
  uint64_t expectCd = static_cast<uint64_t>(
      ((uint128_t)expectedFee * hearthCdSharePct(BLOCK_MAJOR_VERSION_11)) / 100);
  TEST(cdSum <= expectCd);
}

void testFeeAskTakerAndTie() {
  // Ask-taker case: asks aggregate exceeds bids → asks pay the fee, bids
  // (makers) receive the rebate pool.
  {
    std::vector<AuctionOrder> bids = { bid(1, 2 * P, 50, 10, 1) };
    std::vector<AuctionOrder> asks = { ask(2, 2 * P, 100, 20, 2), ask(3, 2 * P, 100, 21, 3) };
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(r.hasTaker);
    TEST(r.takerIsBid == false);
    uint64_t rebTaker = 0, rebMaker = 0;
    for (const auto& f : r.fills) {
      if (f.side == 1) rebTaker += f.rebateHeat;   // taker asks pay
      else rebMaker += f.rebateHeat;               // maker bids receive
    }
    TEST(rebTaker == rebMaker);
  }
  // Exact tie: no taker → no fee, no rebate.
  {
    std::vector<AuctionOrder> bids = { bid(4, 2 * P, 100, 10, 4) };
    std::vector<AuctionOrder> asks = { ask(5, 2 * P, 100, 20, 5) };
    AuctionResult r = runAuctionV11(bids, asks, P);
    TEST(r.crossed);
    TEST(!r.hasTaker);
    for (const auto& f : r.fills) {
      TEST(f.cdFeeHeat == 0);
      TEST(f.rebateHeat == 0);
    }
  }
}

void testHeatBalanceAcrossSides() {
  // Σ bid heat == Σ ask heat == floor(matchedVolume × p*/COIN) regardless of
  // how fills split into chunks (regression for cumulative-floor rounding).
  std::vector<AuctionOrder> bids = {
    bid(1, 2 * P, 33, 10, 1),
    bid(2, 2 * P, 33, 11, 2),
    bid(3, 2 * P, 34, 12, 3),
  };
  std::vector<AuctionOrder> asks = {
    ask(4, 2 * P, 50, 20, 4),
    ask(5, 2 * P, 50, 21, 5),
  };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  TEST(r.matchedVolume == 100);
  uint64_t bidHeat = 0, askHeat = 0;
  for (const auto& f : r.fills) {
    if (f.side == 0) bidHeat += f.heat; else askHeat += f.heat;
  }
  uint64_t expect = static_cast<uint64_t>((static_cast<uint128_t>(100) * 2 * P) / parameters::COIN);
  TEST(bidHeat == expect);
  TEST(askHeat == expect);
}

void testHeatConversionExact() {
  // fill.heat == floor(fillXfg × clearingPrice / COIN)
  std::vector<AuctionOrder> bids = { bid(1, 2 * P, 100, 10, 1) };
  std::vector<AuctionOrder> asks = { ask(2, 2 * P, 50, 10, 2) };
  AuctionResult r = runAuctionV11(bids, asks, P);
  TEST(r.crossed);
  for (const auto& f : r.fills) {
    uint64_t expect = static_cast<uint64_t>((static_cast<uint128_t>(f.fillXfg) * 2 * P) / parameters::COIN);
    TEST(f.heat == expect);
  }
}

void testPrevPclearTieBreak() {
  // Equal volume and imbalance at two prices → closest to prevPclear wins.
  std::vector<AuctionOrder> bids = { bid(1, 2 * P, 100, 10, 1) };
  std::vector<AuctionOrder> asks = { ask(2, 2 * P, 100, 10, 2) };
  // Only one candidate price here (2P) — construct a second candidate via an extra ask.
  std::vector<AuctionOrder> asks2 = { ask(2, 2 * P, 100, 10, 2), ask(3, 3 * P, 100, 10, 3) };
  // p=2: bidVol=100, askVol=200 → 100; p=3: bidVol=0 → skip.
  // Single candidate — prevPclear irrelevant. Test tie via two distinct single prices:
  std::vector<AuctionOrder> bids3 = { bid(4, 2 * P, 100, 10, 4) };
  std::vector<AuctionOrder> asks3 = { ask(5, 1 * P, 100, 10, 5) };
  // p=1: bidVol 100, askVol 100 → 100, imb 0
  // p=2: bidVol 100, askVol 100 → 100, imb 0 — tie on volume+imbalance → prevPclear.
  AuctionResult r = runAuctionV11(bids3, asks3, 2 * P);
  TEST(r.crossed);
  TEST(r.clearingPrice == 2 * P);   // closest to prevPclear
  AuctionResult r2 = runAuctionV11(bids3, asks3, 1 * P);
  TEST(r2.clearingPrice == 1 * P);  // closest to prevPclear
}

void testFeeSplitFlipsAtV12() {
  // Same crossing, two block versions. v11 pays makers 70%; v12 pays the CD
  // pool 70%. Conservation must hold on both sides either way.
  std::vector<AuctionOrder> bids = {
    bid(1, 2 * P, 300, 10, 1),   // single taker order (300 XFG aggregate)
  };
  std::vector<AuctionOrder> asks = {
    // Makers; taker matched 250 XFG at 2xCOIN → taker fee = 5 HEAT, so both
    // version splits floor to strictly positive, distinguishable shares (a
    // smaller crossing floored the v11 CD share to 0 and left v12 with a 1/1 tie).
    ask(3, 2 * P, 250, 20, 3),
  };

  auto split = [&](uint8_t version, uint64_t& cd, uint64_t& rebTaker) {
    AuctionResult r = runAuction(bids, asks, P, version);
    cd = 0;
    rebTaker = 0;
    for (const auto& f : r.fills) {
      cd += f.cdFeeHeat;
      if (f.side == 0) rebTaker += f.rebateHeat;
    }
  };

  uint64_t cdV11 = 0, rebV11 = 0, cdV12 = 0, rebV12 = 0;
  split(BLOCK_MAJOR_VERSION_11, cdV11, rebV11);
  split(BLOCK_MAJOR_VERSION_12, cdV12, rebV12);

  TEST(cdV11 > 0 && rebV11 > 0 && cdV12 > 0 && rebV12 > 0);
  TEST(cdV11 + rebV11 == cdV12 + rebV12);   // same fee, different split
  TEST(rebV11 > cdV11);                     // v11: maker-heavy
  TEST(cdV12 > rebV12);                     // v12: CD-heavy
  // 30/70 at v11, 70/30 at v12 — allow one atom of floor rounding.
  TEST(rebV11 <= (rebV11 + cdV11) * 70 / 100 + 2);
  TEST(cdV12 <= (cdV12 + rebV12) * 70 / 100 + 2);
}

void testPoolFillHeatFlow() {
  // Pool inventory settles on the same terms as a user order. These pin the
  // four maker/taker × bid/ask combinations the settlement branch must mirror.
  { PoolHeatFlow f = poolFillHeatFlow(1, false, 1000, 0, 7);
    TEST(f.intoPool && f.amount == 1007); }
  { PoolHeatFlow f = poolFillHeatFlow(0, false, 1000, 0, 7);
    TEST(!f.intoPool && f.amount == 993); }
  { PoolHeatFlow f = poolFillHeatFlow(1, true, 1000, 3, 7);
    TEST(f.intoPool && f.amount == 990); }
  { PoolHeatFlow f = poolFillHeatFlow(0, true, 1000, 3, 7);
    TEST(!f.intoPool && f.amount == 1010); }
  // Defensive clamps: a malformed fee/rebate larger than the fill must clamp,
  // never underflow or wrap the reserve leg.
  { PoolHeatFlow f = poolFillHeatFlow(1, true, 10, 30, 30);
    TEST(f.intoPool && f.amount == 0); }
  { PoolHeatFlow f = poolFillHeatFlow(0, false, 10, 0, 30);
    TEST(!f.intoPool && f.amount == 0); }

  // End-to-end conservation against runAuction's own fee assignment: the pool's
  // net HEAT change plus the user counterparty's must be exactly offset by the
  // CD accumulator. A pool fill that ignores its rebate (or its taker fee)
  // breaks this identity, which is what the settlement bug did.
  auto checkPair = [&](uint8_t version, bool poolIsBid, bool poolIsTaker, const char* label) {
    const uint64_t price = 2 * P;
    std::vector<AuctionOrder> bids, asks;
    // Two orders cross at the same price and 100 XFG matches. The side whose
    // order was larger than the match is rationed, so it is the taker; the
    // smaller order fills in full and is the maker.
    const uint64_t poolVol = poolIsTaker ? 200 : 100;
    const uint64_t userVol = poolIsTaker ? 100 : 200;
    if (poolIsBid) {
      bids.push_back(bid(POOL_ORDER_ID_PREFIX, price, poolVol, 0));
      asks.push_back(ask(0x22, price, userVol, 50, 22));
    } else {
      bids.push_back(bid(0x11, price, userVol, 50, 11));
      asks.push_back(ask(POOL_ORDER_ID_PREFIX, price, poolVol, 0));
    }
    AuctionResult r = runAuction(bids, asks, P, version);
    TEST(r.crossed);
    TEST(r.matchedVolume == 100);
    TEST(r.hasTaker);

    int64_t poolDelta = 0, userDelta = 0, cdDelta = 0;
    bool sawPool = false, sawUser = false;
    for (const auto& f : r.fills) {
      const bool taker = r.hasTaker && (f.side == (r.takerIsBid ? 0 : 1));
      const bool isPool = isPoolOrderId(f.orderId);
      if (isPool) {
        sawPool = true;
        PoolHeatFlow flow = poolFillHeatFlow(f.side, taker, f.heat, f.cdFeeHeat, f.rebateHeat);
        TEST(flow.intoPool == (f.side == 1));
        poolDelta += flow.intoPool ? (int64_t)flow.amount : -(int64_t)flow.amount;
      } else {
        sawUser = true;
        uint64_t amount;
        if (f.side == 1) {
          amount = taker ? (f.heat - f.cdFeeHeat - f.rebateHeat) : (f.heat + f.rebateHeat);
          userDelta += (int64_t)amount;
        } else {
          amount = taker ? (f.heat + f.cdFeeHeat + f.rebateHeat) : (f.heat - f.rebateHeat);
          userDelta -= (int64_t)amount;
        }
      }
      cdDelta += (int64_t)f.cdFeeHeat;
    }
    TEST(sawPool && sawUser);
    if (poolDelta + userDelta + cdDelta != 0) {
      fprintf(stderr, "FAIL: pool conservation [%s] pool=%lld user=%lld cd=%lld\n",
              label, (long long)poolDelta, (long long)userDelta, (long long)cdDelta);
      TEST(false);
    } else {
      TEST(true);
    }
  };

  checkPair(BLOCK_MAJOR_VERSION_11, true,  false, "v11 pool bid maker");
  checkPair(BLOCK_MAJOR_VERSION_11, true,  true,  "v11 pool bid taker");
  checkPair(BLOCK_MAJOR_VERSION_11, false, false, "v11 pool ask maker");
  checkPair(BLOCK_MAJOR_VERSION_11, false, true,  "v11 pool ask taker");
  checkPair(BLOCK_MAJOR_VERSION_12, true,  false, "v12 pool bid maker");
  checkPair(BLOCK_MAJOR_VERSION_12, true,  true,  "v12 pool bid taker");
  checkPair(BLOCK_MAJOR_VERSION_12, false, false, "v12 pool ask maker");
  checkPair(BLOCK_MAJOR_VERSION_12, false, true,  "v12 pool ask taker");
}

// The cache stores the orderbook's consensus state (P_clear seed, bootstrap
// flags, orchestrator history and the resting band). A round-trip that drops
// or reorders any of it makes a restarted node compute a different auction
// than a node that never stopped, so pin the whole structure.
void testOrderbookCacheStateRoundTrip() {
  CachedOrderbookState original;
  original.isInBootstrap = false;
  original.bootstrapBlocksRemaining = 7;
  original.lastClearingPrice = 158 * parameters::COIN;
  original.lastNumMatches = 3;
  original.blocksSinceLastPoolRegen = 5;
  original.priorPoolRegenPclear = 123456;
  original.priorPoolXfgReserve = 7000;
  original.priorPoolHeatReserve = 8000;
  original.poolBandFilledLastBlock = 11;
  original.priceHistory = {10, 20, 30, 40};
  original.lastRegenPclear = 99;
  for (uint8_t i = 0; i < 2; ++i) {
    CachedPoolOrder o;
    o.side = i;
    o.amount = 1000 + i;
    o.price = 500 + i;
    o.targetPrice = 500 + i;
    o.orderId = makeHash(static_cast<uint8_t>(POOL_ORDER_ID_PREFIX));
    o.orderId.data[1] = i;
    original.poolOrders.push_back(o);
  }

  std::vector<uint8_t> blob;
  {
    Common::VectorOutputStream out(blob);
    BinaryOutputStreamSerializer writer(out);
    writer(original, "orderbook_state");
  }

  CachedOrderbookState restored;
  {
    Common::MemoryInputStream in(blob.data(), blob.size());
    BinaryInputStreamSerializer reader(in);
    reader(restored, "orderbook_state");
  }

  TEST(restored.isInBootstrap == original.isInBootstrap);
  TEST(restored.bootstrapBlocksRemaining == original.bootstrapBlocksRemaining);
  TEST(restored.lastClearingPrice == original.lastClearingPrice);
  TEST(restored.lastNumMatches == original.lastNumMatches);
  TEST(restored.blocksSinceLastPoolRegen == original.blocksSinceLastPoolRegen);
  TEST(restored.priorPoolRegenPclear == original.priorPoolRegenPclear);
  TEST(restored.priorPoolXfgReserve == original.priorPoolXfgReserve);
  TEST(restored.priorPoolHeatReserve == original.priorPoolHeatReserve);
  TEST(restored.poolBandFilledLastBlock == original.poolBandFilledLastBlock);
  TEST(restored.priceHistory == original.priceHistory);
  TEST(restored.lastRegenPclear == original.lastRegenPclear);
  TEST(restored.poolOrders.size() == original.poolOrders.size());
  for (size_t i = 0; i < restored.poolOrders.size(); ++i) {
    TEST(restored.poolOrders[i].side == original.poolOrders[i].side);
    TEST(restored.poolOrders[i].amount == original.poolOrders[i].amount);
    TEST(restored.poolOrders[i].price == original.poolOrders[i].price);
    TEST(restored.poolOrders[i].targetPrice == original.poolOrders[i].targetPrice);
    TEST(memcmp(restored.poolOrders[i].orderId.data,
                original.poolOrders[i].orderId.data,
                sizeof(Crypto::Hash::data)) == 0);
  }
}

int main() {
  testNoCrossing();
  testBasicCrossingMaxVolume();
  testMaxVolumeSelection();
  testOverFillRegression();
  testTimePriorityRationing();
  testTieBreakImbalanceThenPrice();
  testOrdersMatchOnPriceTimePriority();
  testUserOrdersWinSamePriceTies();
  testHeatConversionExact();
  testHeatBalanceAcrossSides();
  testFeeConservation();
  testFeeAskTakerAndTie();
  testFeeSplitFlipsAtV12();
  testPrevPclearTieBreak();
  testPoolFillHeatFlow();
  testOrderbookCacheStateRoundTrip();
  fprintf(stderr, "=== Auction Tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
