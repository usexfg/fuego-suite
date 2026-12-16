// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include "CryptoNote.h"

namespace CryptoNote {
namespace Released_1_10_13 {

bool transactionRefused(const Transaction& tx);
bool coinbaseIsPlain(const Transaction& coinbase);

}  // namespace Released_1_10_13
}  // namespace CryptoNote
