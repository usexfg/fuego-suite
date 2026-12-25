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
#include <string>

#include <boost/program_options.hpp>

namespace CryptoNote {

class MinerConfig {
public:
  MinerConfig();

  static void initOptions(boost::program_options::options_description& desc);
  void init(const boost::program_options::variables_map& options);

  // ── Core miner settings ──────────────────────────────────────────────────
  std::string extraMessages;
  std::string startMining;
  uint32_t    miningThreads;

  // Command line basket prices in USD per natural unit, in vote mask bit
  // order: power, milk, bread, eggs, gas, rice, beef. Zero means not given.
  std::array<double, 7> fciPricesUsd{};

  // ── Currency helpers ─────────────────────────────────────────────────────
  // Miner may supply prices in any supported fiat; init() multiplies by
  // fciUsdRate to produce the integer stored above.
  std::string fciCurrency;   // ISO-4217 code (default: "USD")
  double      fciUsdRate;    // local-currency → USD rate (default: 1.0)

  std::string fciOraclePath;   // optional price file, read again when it changes
  uint32_t    fciStaleDays;    // days

  // ── Future DIGM Paradio vote ─────────────────────────────────────────────
  // Miner-supplied UTF-8 song title (max 128 bytes on wire).
  // Tag 0x39 — independent of FCI; both can coexist in one coinbase.
  // Empty string means no Paradio vote included this block.
  std::string paradioVote;
};

} // namespace CryptoNote
