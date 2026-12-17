// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. See file labeled LICENSE for more details.

#include "WalletOutputs.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "CryptoNoteConfig.h"
#include "CryptoNoteFormatUtils.h"
#include "Currency.h"
#include "NoteDenominations.h"
#include "TransactionExtra.h"

namespace CryptoNote {

namespace {

bool notesApply(uint8_t version) {
  return version >= BLOCK_MAJOR_VERSION_11;
}

std::vector<uint64_t> digitSplit(uint64_t amount, uint64_t dustThreshold) {
  std::vector<uint64_t> amounts;
  decompose_amount_into_digits(
      amount, dustThreshold,
      [&](uint64_t chunk) { amounts.push_back(chunk); },
      [&](uint64_t dust) { amounts.push_back(dust); });
  return amounts;
}

uint64_t greedyNoteCount(uint64_t amount, const std::vector<uint64_t>& denominations) {
  uint64_t count = 0;
  for (uint64_t note : denominations) {
    count += amount / note;
    amount %= note;
  }
  return count;
}

bool splitIsBounded(uint64_t amount, const std::vector<uint64_t>& denominations) {
  if (amount / denominations.front() > kMaxNotesPerSplit) return false;
  return greedyNoteCount(amount, denominations) <= kMaxNotesPerSplit;
}

void requireBoundedSplit(uint64_t amount, const std::vector<uint64_t>& denominations) {
  if (!splitIsBounded(amount, denominations)) {
    throw std::invalid_argument("amount " + std::to_string(amount) + " would split into more than " +
                                std::to_string(kMaxNotesPerSplit) + " outputs");
  }
}

std::vector<uint64_t> heatBillSplit(uint64_t amount) {
  requireBoundedSplit(amount, parameters::HEAT_BILL_DENOMINATIONS);
  std::vector<uint64_t> bills;
  uint64_t rest = amount;
  for (uint64_t bill : parameters::HEAT_BILL_DENOMINATIONS) {
    while (rest >= bill) {
      bills.push_back(bill);
      rest -= bill;
    }
  }
  if (bills.empty()) {
    if (amount > 0) bills.push_back(amount);
  } else {
    bills.front() += rest;
  }
  return bills;
}

std::vector<uint64_t> noteSplit(AssetType asset, uint64_t amount, uint64_t& unpaid) {
  requireBoundedSplit(amount, noteDenominations(asset));
  std::vector<uint64_t> notes;
  unpaid = splitIntoNotes(asset, amount, notes);
  return notes;
}

std::vector<uint64_t> payoutAmounts(AssetType asset, uint64_t amount, uint8_t version, uint64_t& unpaid) {
  if (notesApply(version)) return noteSplit(asset, amount, unpaid);
  unpaid = 0;
  return amount == 0 ? std::vector<uint64_t>() : std::vector<uint64_t>{amount};
}

uint64_t saturatingAdd(uint64_t a, uint64_t b) {
  return a > std::numeric_limits<uint64_t>::max() - b ? std::numeric_limits<uint64_t>::max() : a + b;
}

} // namespace

uint64_t xfgSelectionDustThreshold(const Currency& currency, uint8_t version) {
  return notesApply(version) ? smallestNote(AssetType::XFG) - 1 : currency.defaultDustThreshold();
}

uint8_t walletRulesVersion(const Currency& currency, uint32_t nextHeight) {
  const uint64_t poolLifeBlocks = currency.mempoolTxLiveTime() / std::max<uint64_t>(1, currency.difficultyTarget());
  const uint64_t lastPoolHeight = std::min<uint64_t>(uint64_t(nextHeight) + kPoolLifetimesBeforeTheFork * poolLifeBlocks,
                                                     std::numeric_limits<uint32_t>::max());
  return currency.blockMajorVersionAtHeight(static_cast<uint32_t>(lastPoolHeight));
}

bool v11OnlyFormsNotYetValid(const Currency& currency, uint32_t nextHeight) {
  return walletRulesVersion(currency, nextHeight) >= BLOCK_MAJOR_VERSION_11 &&
         currency.blockMajorVersionAtHeight(nextHeight) < BLOCK_MAJOR_VERSION_11;
}

std::string v11OnlyFormRefusal(const Currency& currency, const std::string& form) {
  return form + " is valid only from block height " +
         std::to_string(currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1) + ", when the network upgrades to v11";
}

std::vector<uint64_t> xfgOutputAmounts(const Currency& currency, uint64_t amount, uint8_t version, uint64_t& unpaid) {
  if (amount > currency.moneySupply()) {
    throw std::invalid_argument("amount " + std::to_string(amount) + " exceeds the money supply");
  }
  if (notesApply(version)) return noteSplit(AssetType::XFG, amount, unpaid);
  unpaid = 0;
  return digitSplit(amount, currency.defaultDustThreshold());
}

std::vector<uint64_t> heatOutputAmounts(uint64_t amount, uint8_t version, uint64_t& unpaid) {
  if (notesApply(version)) return noteSplit(AssetType::HEAT, amount, unpaid);
  unpaid = 0;
  return heatBillSplit(amount);
}

std::vector<uint64_t> heatPayoutAmounts(uint64_t amount, uint8_t version, uint64_t& unpaid) {
  return payoutAmounts(AssetType::HEAT, amount, version, unpaid);
}

std::vector<uint64_t> xfgPayoutAmounts(uint64_t amount, uint8_t version, uint64_t& unpaid) {
  return payoutAmounts(AssetType::XFG, amount, version, unpaid);
}

std::vector<PaymentOrChangeNote> paymentAndChangeInOutputOrder(const std::vector<uint64_t>& paymentNotes,
                                                               const std::vector<uint64_t>& changeNotes) {
  std::vector<PaymentOrChangeNote> notes;
  for (uint64_t amount : paymentNotes) notes.push_back({amount, false});
  for (uint64_t amount : changeNotes) notes.push_back({amount, true});
  shuffleThenSortByAmount(notes, [](const PaymentOrChangeNote& note) { return note.amount; });
  return notes;
}

uint64_t withheldXfg(const std::string& extra) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(std::vector<uint8_t>(extra.begin(), extra.end()), fields)) return 0;
  uint64_t withheld = 0;
  for (const auto& field : fields) {
    if (field.type() == typeid(TransactionExtraRemintBurn)) {
      withheld = saturatingAdd(withheld, boost::get<TransactionExtraRemintBurn>(field).amountXfg);
    } else if (field.type() == typeid(TransactionExtraCdCreationFee)) {
      withheld = saturatingAdd(withheld, boost::get<TransactionExtraCdCreationFee>(field).amountXfg);
    }
  }
  return withheld;
}

uint64_t payableHeat(uint64_t amount, uint8_t version) {
  return notesApply(version) ? roundDownToSmallestNote(AssetType::HEAT, amount) : amount;
}

uint64_t payableXfg(uint64_t amount, uint8_t version) {
  return notesApply(version) ? roundDownToSmallestNote(AssetType::XFG, amount) : amount;
}

bool xfgAmountIsPayable(uint64_t amount, uint8_t version) {
  return payableXfg(amount, version) == amount;
}

bool heatAmountIsPayable(uint64_t amount, uint8_t version) {
  return payableHeat(amount, version) == amount;
}

uint64_t xfgFeeToReserve(const Currency& currency, size_t otherOutputs, uint64_t requestedFee, uint8_t version) {
  if (!notesApply(version)) return requestedFee;
  return std::max(requestedFee, currency.minimumFee(version, otherOutputs + kMaxNotesBelowTopNote));
}

bool settleXfgChange(const Currency& currency, uint64_t available, size_t otherOutputs, uint64_t requestedFee,
                     uint8_t version, XfgChange& change) {
  if (!notesApply(version)) {
    if (available < requestedFee) return false;
    change.fee = requestedFee;
    change.amounts = digitSplit(available - requestedFee, currency.defaultDustThreshold());
    return true;
  }
  uint64_t fee = std::max(requestedFee, currency.minimumFee(version, otherOutputs));
  while (available >= fee) {
    if (!splitIsBounded(available - fee, noteDenominations(AssetType::XFG))) return false;
    uint64_t unpaid = 0;
    std::vector<uint64_t> notes = noteSplit(AssetType::XFG, available - fee, unpaid);
    const uint64_t floor = currency.minimumFee(version, otherOutputs + notes.size());
    if (fee + unpaid >= floor) {
      change.amounts = std::move(notes);
      change.fee = fee + unpaid;
      return true;
    }
    fee = floor;
  }
  return false;
}

} // namespace CryptoNote
