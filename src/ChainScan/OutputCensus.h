// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <iosfwd>
#include <map>

#include "CryptoNoteCore/Currency.h"

namespace CryptoNote {

struct NoteCount {
  uint64_t total = 0;
  uint64_t mature = 0;
  uint64_t offCurve = 0;
  uint64_t timeLocked = 0;
  uint64_t heightLocked = 0;
  uint64_t immature = 0;
};

// Counts the KeyOutputs of every XFG note amount and how many a ring of the block after
// tipHeight could use: the exclusions of the v11 ring minimum. Holds one entry per amount.
class OutputCensus {
public:
  static constexpr uint64_t WANTED_MATURE_OUTPUTS = 64;

  OutputCensus(const Currency& currency, uint32_t tipHeight);

  void add(const Transaction& tx, uint32_t height);
  void print(std::ostream& out) const;

  const std::map<uint64_t, NoteCount>& notes() const { return m_notes; }
  uint64_t notANote() const { return m_notANote; }

private:
  const Currency& m_currency;
  uint32_t m_tipHeight;
  std::map<uint64_t, NoteCount> m_notes;
  uint64_t m_notANote = 0;
};

} // namespace CryptoNote
