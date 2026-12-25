// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free & open source software distributed in the hope
// it will be useful, but WITHOUT ANY WARRANTY; without even an
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You may redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation.

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "FuegoCostIndex.h"
#include "Logging/LoggerRef.h"
#include "MinerConfig.h"
#include "TransactionExtra.h"

namespace CryptoNote {

// The miner's basket vote: command line prices, then an oracle file that is
// read again whenever it changes. Safe to call from several threads.
class FciVoteSource {
public:
  static constexpr size_t MAX_ORACLE_BYTES = 64 * 1024;
  static constexpr uint32_t MAX_BASELINE_RATIO = 20;

  FciVoteSource(const MinerConfig& config, Logging::ILogger& log);

  TransactionExtraMinerBasketVote vote();

private:
  using Prices = std::array<uint32_t, FuegoCostIndex::COMMODITY_COUNT>;
  using Signature = std::pair<std::filesystem::file_time_type, uintmax_t>;

  Prices votesFrom(const FciPriceInputs& inputs, bool localCurrency,
                   const std::string& place, const std::string& flag);
  uint32_t acceptedPrice(size_t item, double units);
  void reloadChangedFile();
  bool parseOracle(const std::string& content, Prices& prices);
  bool fileExpired();
  void reportUnusableFile(const std::string& reason);
  void reportChangedVote(const TransactionExtraMinerBasketVote& vote);

  std::mutex m_mutex;
  Logging::LoggerRef logger;
  const std::string m_path;
  const uint32_t m_staleDays;
  Prices m_commandLine{};
  Prices m_file{};
  std::filesystem::file_time_type m_fileTime{};
  std::optional<Signature> m_seen;
  bool m_unreadable = false;
  bool m_expired = false;
  uint8_t m_loggedMask = 0;
  Prices m_loggedPrices{};
};

}
