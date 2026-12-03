// Copyright (c) 2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. You should have received a copy
// of the GNU General Public License along with Fuego. If not, see
// <https://www.gnu.org/licenses/>.

#pragma once

#include "Serialization/ISerializer.h"
#include "CryptoNoteSerialization.h"
#include "crypto/hash.h"

#include <cstdint>
#include <vector>

namespace CryptoNote {

// Resting pool depth-band orders are consensus state. They are generated from
// the pool at one height and then rest for up to MAX_BLOCKS_WITHOUT_REGEN
// blocks, during which trades shrink the reserves. Rebuilding them on restart
// quotes a different band (and different order ids) for the same block.
struct CachedPoolOrder {
  uint8_t side = 0;
  uint64_t amount = 0;
  uint64_t price = 0;
  uint64_t targetPrice = 0;
  Crypto::Hash orderId{};

  void serialize(ISerializer& s) {
    s(side, "side");
    s(amount, "amount");
    s(price, "price");
    s(targetPrice, "target_price");
    s(orderId, "order_id");
  }
};

// Orderbook state that lives outside Blockchain. It is still consensus state:
// P_clear seeds runAuction(), the bootstrap flag gates the auction and the
// backstop, and the pool orders are injected as real makers. Without
// persistence a restarted node re-entered bootstrap, seeded P_clear at 0 and
// quoted an empty band, so it computed a different auction and settled
// different reserves than a node that never stopped. The orchestrator fields
// decide when the band is regenerated and with which spread.
struct CachedOrderbookState {
  bool isInBootstrap = true;
  uint32_t bootstrapBlocksRemaining = 0;
  uint64_t lastClearingPrice = 0;
  uint32_t lastNumMatches = 0;
  uint32_t blocksSinceLastPoolRegen = 0;
  uint64_t priorPoolRegenPclear = 0;
  uint64_t priorPoolXfgReserve = 0;
  uint64_t priorPoolHeatReserve = 0;
  uint64_t poolBandFilledLastBlock = 0;
  std::vector<uint64_t> priceHistory;
  uint64_t lastRegenPclear = 0;
  std::vector<CachedPoolOrder> poolOrders;

  void serialize(ISerializer& s) {
    s(isInBootstrap, "is_in_bootstrap");
    s(bootstrapBlocksRemaining, "bootstrap_blocks_remaining");
    s(lastClearingPrice, "last_clearing_price");
    s(lastNumMatches, "last_num_matches");
    s(blocksSinceLastPoolRegen, "blocks_since_last_pool_regen");
    s(priorPoolRegenPclear, "prior_pool_regen_pclear");
    s(priorPoolXfgReserve, "prior_pool_xfg_reserve");
    s(priorPoolHeatReserve, "prior_pool_heat_reserve");
    s(poolBandFilledLastBlock, "pool_band_filled_last_block");
    s(priceHistory, "price_history");
    s(lastRegenPclear, "last_regen_pclear");
    s(poolOrders, "pool_orders");
  }
};

} // namespace CryptoNote
