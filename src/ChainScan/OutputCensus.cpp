// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#include "OutputCensus.h"

#include <algorithm>
#include <ostream>

#include <boost/variant/get.hpp>

#include "CryptoNoteCore/NoteDenominations.h"
#include "crypto/crypto.h"

namespace CryptoNote {

OutputCensus::OutputCensus(const Currency& currency, uint32_t tipHeight) : m_currency(currency), m_tipHeight(tipHeight) {
  for (uint64_t amount : noteDenominations(AssetType::XFG)) {
    m_notes[amount];
  }
}

void OutputCensus::add(const Transaction& tx, uint32_t height) {
  const uint64_t nextHeight = static_cast<uint64_t>(m_tipHeight) + 1;
  const uint64_t atDepth = height + std::max<uint64_t>(m_currency.minedMoneyUnlockWindow(), 1);
  const bool timeLocked = tx.unlockTime >= m_currency.maxBlockHeight();
  const uint64_t delta = m_currency.lockedTxAllowedDeltaBlocks();
  const uint64_t unlocked = !timeLocked && tx.unlockTime + 1 > delta ? tx.unlockTime + 1 - delta : 0;

  for (const TransactionOutput& output : tx.outputs) {
    const KeyOutput* key = boost::get<KeyOutput>(&output.target);
    if (key == nullptr) {
      continue;
    }
    const auto entry = m_notes.find(output.amount);
    if (entry == m_notes.end()) {
      ++m_notANote;
      continue;
    }
    NoteCount& count = entry->second;
    ++count.total;
    if (!Crypto::check_key(key->key)) {
      ++count.offCurve;
    } else if (timeLocked) {
      ++count.timeLocked;
    } else if (unlocked > atDepth && unlocked > nextHeight) {
      ++count.heightLocked;
    } else if (atDepth > nextHeight) {
      ++count.immature;
    } else {
      ++count.mature;
    }
  }
}

void OutputCensus::print(std::ostream& out) const {
  out << "census tip_height=" << m_tipHeight << " not_a_note=" << m_notANote << "\n";
  for (const auto& entry : m_notes) {
    const NoteCount& count = entry.second;
    out << "census amount=" << entry.first << " total=" << count.total << " mature=" << count.mature
        << " off_curve=" << count.offCurve << " time_locked=" << count.timeLocked
        << " height_locked=" << count.heightLocked << " immature=" << count.immature << "\n";
  }
  for (const auto& entry : m_notes) {
    if (entry.second.mature < WANTED_MATURE_OUTPUTS) {
      out << "census-short amount=" << entry.first << " mature=" << entry.second.mature
          << " shortfall=" << WANTED_MATURE_OUTPUTS - entry.second.mature << "\n";
    }
  }
}

} // namespace CryptoNote
