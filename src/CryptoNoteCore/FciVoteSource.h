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
#include <ctime>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "FuegoCostIndex.h"
#include "Logging/LoggerRef.h"
#include "MinerConfig.h"
#include "TransactionExtra.h"

namespace CryptoNote {

// The miner's basket vote: command line prices, then a price file that is read
// again whenever it changes. Safe to call from several threads.
class FciVoteSource {
public:
  static constexpr size_t MAX_ORACLE_BYTES = 64 * 1024;
  static constexpr uint32_t MAX_BASELINE_RATIO = 20;
  static constexpr std::time_t REMINDER_SECONDS = 24 * 60 * 60;

  using Clock = std::function<std::time_t()>;

  // defaultPath is used when --fci-oracle is not given.
  FciVoteSource(const MinerConfig& config, Logging::ILogger& log,
                const std::string& defaultPath = std::string(),
                Clock clock = [] { return std::time(nullptr); });

  TransactionExtraMinerBasketVote vote();
  void remindIfEmpty(const TransactionExtraMinerBasketVote& vote);

  // key=value pairs merged into the price file. Nothing changes unless all are good.
  bool setPrices(const std::vector<std::string>& args, std::string& message);
  std::string describe();

private:
  static constexpr size_t ITEM_COUNT = FuegoCostIndex::COMMODITY_COUNT;
  using Prices = std::array<uint32_t, ITEM_COUNT>;
  using Texts = std::array<std::string, ITEM_COUNT>;
  using Signature = std::pair<std::filesystem::file_time_type, uintmax_t>;

  struct Evaluation {
    Prices votes{};
    Texts problems;
    std::array<bool, ITEM_COUNT> outOfRange{};
  };

  struct PriceFile {
    FciPriceInputs inputs;
    std::array<std::optional<std::string>, ITEM_COUNT> dates;
    std::optional<std::string> rateDate;
  };

  struct Loaded {
    Evaluation evaluation;
    std::array<std::time_t, ITEM_COUNT> dated{};
    Texts badDate;
    bool usesRate = false;
    std::time_t rateDated = 0;
    std::string badRateDate;
  };

  Evaluation evaluate(const FciPriceInputs& inputs, bool localCurrency, const std::string& flag) const;
  static bool parseFile(const std::string& content, PriceFile& file);
  static bool hasOneRate(const FciPriceInputs& inputs);
  Loaded load(const PriceFile& file, std::time_t modified) const;
  bool readContent(std::string& content, std::string& problem) const;
  void reloadChangedFile();
  Prices currentPrices(Texts& status);
  void reportExpired(const std::array<bool, ITEM_COUNT>& expired);
  void reportUnusableFile(const std::string& reason);
  void reportChangedVote(const Prices& prices);
  TransactionExtraMinerBasketVote voteLocked();
  bool writeFile(const PriceFile& file, std::string& problem) const;
  std::string rateProblem(const Loaded& loaded, std::time_t now) const;

  std::mutex m_mutex;
  Logging::LoggerRef logger;
  const Clock m_clock;
  const std::string m_path;
  const bool m_defaultPath;
  const uint32_t m_staleDays;
  const std::time_t m_started;
  bool m_localCommandLine = false;
  bool m_foreignCurrency = false;
  Evaluation m_commandLine;
  Loaded m_file;
  std::optional<Signature> m_seen;
  bool m_loaded = false;
  bool m_unreadable = false;
  std::array<bool, ITEM_COUNT> m_expired{};
  std::string m_loggedRateProblem;
  std::optional<std::time_t> m_reminded;
  Prices m_loggedPrices{};
};

}
