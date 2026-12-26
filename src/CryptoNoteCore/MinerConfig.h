// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

#include <boost/program_options.hpp>

namespace CryptoNote {

// Basket prices as entered, in vote mask bit order: power, milk, bread, eggs,
// gas, rice, beef. "start" is the same item's price in November 2026; the rates
// are USD per unit of the local currency, now and in November 2026.
struct FciPriceInputs {
  std::array<std::optional<double>, 7> now;
  std::array<std::optional<double>, 7> start;
  std::optional<double> usdRate;
  std::optional<double> usdRateStart;
};

class MinerConfig {
public:
  MinerConfig();

  static void initOptions(boost::program_options::options_description& desc);
  void init(const boost::program_options::variables_map& options);

  // ── Core miner settings ──────────────────────────────────────────────────
  std::string extraMessages;
  std::string startMining;
  uint32_t    miningThreads;

  FciPriceInputs fciCommandLine;
  std::string fciCurrency;   // ISO-4217 code (default: "USD")

  std::string fciOraclePath;   // optional price file, read again when it changes
  uint32_t    fciStaleDays;    // days

  // ── Future DIGM Paradio vote ─────────────────────────────────────────────
  // Miner-supplied UTF-8 song title (max 128 bytes on wire).
  // Tag 0x39 — independent of FCI; both can coexist in one coinbase.
  // Empty string means no Paradio vote included this block.
  std::string paradioVote;
};

} // namespace CryptoNote
