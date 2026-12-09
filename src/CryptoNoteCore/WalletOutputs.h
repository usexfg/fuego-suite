// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "crypto/crypto.h"

namespace CryptoNote {

class Currency;

// How wallets shape outputs and fees. From v12 (plan 2026-12-08 Phase 0) every
// output is a note, the part of an amount below the smallest note cannot be
// paid, and the minimum fee grows with the output count.

// A split into more notes than this is refused: std::invalid_argument from the
// output-amount functions, false from settleXfgChange.
constexpr uint64_t kMaxNotesPerSplit = 100000;

// Blocks arrive faster than the nominal target, so the nominal pool lifetime in
// blocks underestimates how long a pooled transaction can wait: wallets switch
// this many pool lifetimes before the fork.
constexpr uint64_t kPoolLifetimesBeforeTheFork = 2;

// The block version a transaction built for `nextHeight` may still be mined
// under while the pool keeps it, so wallets switch before the fork.
uint8_t walletRulesVersion(const Currency& currency, uint32_t nextHeight);

// True while wallets build v12-shaped transactions but the next block is still
// before v12: a form only v12 accepts (HEAT dust tag, note fusion) is valid in
// no block yet, where notes and fees are valid in both.
bool v12OnlyFormsNotYetValid(const Currency& currency, uint32_t nextHeight);

// The message refusing `form` in that window, naming the first v12 height.
std::string v12OnlyFormRefusal(const Currency& currency, const std::string& form);

// Selectors skip outputs not above this amount. From v12 the smallest note is
// selectable (consensus accepts it in a fusion) and the amounts below it stay
// unselected: they have no decoys, so one in a send fails the whole send.
uint64_t xfgSelectionDustThreshold(const Currency& currency, uint8_t version);

// XFG output amounts paying `amount`: notes from v12, with the part below the
// smallest note returned in `unpaid`; the digit split before, unpaid 0. Throws
// std::invalid_argument for an amount above the money supply.
std::vector<uint64_t> xfgOutputAmounts(const Currency& currency, uint64_t amount, uint8_t version, uint64_t& unpaid);

// HEAT output amounts paying `amount`: notes from v12, with the part below the
// smallest note returned in `unpaid`; bills before, remainder folded in.
std::vector<uint64_t> heatOutputAmounts(uint64_t amount, uint8_t version, uint64_t& unpaid);

// A payout or change of HEAT: one output before v12 as wallets paid it, notes
// from v12 with the part below the smallest note returned in `unpaid`.
std::vector<uint64_t> heatPayoutAmounts(uint64_t amount, uint8_t version, uint64_t& unpaid);
std::vector<uint64_t> xfgPayoutAmounts(uint64_t amount, uint8_t version, uint64_t& unpaid);

// Outputs go ascending by amount. Shuffling first puts equal amounts in random
// order, so a note's position never says whether it is change. Entries must
// carry more than the amount (an amount-only list shuffles to the same list):
// pass (amount, destination) pairs.
template <typename Entry, typename AmountOf>
void shuffleThenSortByAmount(std::vector<Entry>& entries, AmountOf amountOf) {
  std::shuffle(entries.begin(), entries.end(), Crypto::random_engine<uint64_t>{});
  std::sort(entries.begin(), entries.end(),
            [&amountOf](const Entry& left, const Entry& right) { return amountOf(left) < amountOf(right); });
}

// One output of a payment with change: its amount and whether it returns to
// the sender.
struct PaymentOrChangeNote {
  uint64_t amount;
  bool isChange;
};

// Payment and change notes in output order: shuffled together, then ascending by
// amount, so equal notes of the payment and of the change land in random order.
std::vector<PaymentOrChangeNote> paymentAndChangeInOutputOrder(const std::vector<uint64_t>& paymentNotes,
                                                               const std::vector<uint64_t>& changeNotes);

// XFG a transaction's extra withholds from the miner (re-mint burn, CD creation
// fee). The miner keeps the rest of the XFG surplus, and the v12 floor applies
// to that rest. Saturates at UINT64_MAX.
uint64_t withheldXfg(const std::string& extra);

// A declared payout the protocol caps (mint, AMM output, LP remove minimums):
// from v12 rounded down to whole notes, so its outputs leave nothing over.
uint64_t payableHeat(uint64_t amount, uint8_t version);
uint64_t payableXfg(uint64_t amount, uint8_t version);

// True when every amount is payable exactly by the outputs of `version`.
bool xfgAmountIsPayable(uint64_t amount, uint8_t version);
bool heatAmountIsPayable(uint64_t amount, uint8_t version);

struct XfgChange {
  std::vector<uint64_t> amounts;
  uint64_t fee = 0;  // the whole XFG fee: at least the minimum, plus any unpaid change
};

// The fee to select inputs for, so settleXfgChange always succeeds: any change
// below 1000 XFG splits into at most kMaxNotesBelowTopNote notes, and larger
// change covers any floor by itself.
uint64_t xfgFeeToReserve(const Currency& currency, size_t otherOutputs, uint64_t requestedFee, uint8_t version);

// Fee and change for a transaction whose inputs leave `available` XFG beyond
// what it pays out, with `otherOutputs` outputs besides the change. The fee is
// at least `requestedFee` and the version's minimum for the final output count.
// False when `available` cannot cover that fee.
bool settleXfgChange(const Currency& currency, uint64_t available, size_t otherOutputs, uint64_t requestedFee,
                     uint8_t version, XfgChange& change);

constexpr size_t kMaxNotesBelowTopNote = 28;

} // namespace CryptoNote
