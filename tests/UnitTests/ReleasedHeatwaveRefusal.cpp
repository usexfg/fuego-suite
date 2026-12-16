// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// The 1.10.13 predicate, compiled alone under distinct symbol names so it cannot be merged with this tree's.

#define HeatwaveRefusalDetail Released_1_10_13_Detail
#define heatwaveTransactionRefusedBeforeV11 released_1_10_13_transactionRefused
#define coinbaseIsPlainBeforeV11 released_1_10_13_coinbaseIsPlain
#include "fixtures/HeatwaveRefusal_1_10_13.h"
#undef HeatwaveRefusalDetail
#undef heatwaveTransactionRefusedBeforeV11
#undef coinbaseIsPlainBeforeV11

#include "ReleasedHeatwaveRefusal.h"

namespace CryptoNote {
namespace Released_1_10_13 {

bool transactionRefused(const Transaction& tx) { return released_1_10_13_transactionRefused(tx); }
bool coinbaseIsPlain(const Transaction& coinbase) { return released_1_10_13_coinbaseIsPlain(coinbase); }

}  // namespace Released_1_10_13
}  // namespace CryptoNote
