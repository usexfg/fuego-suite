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

#include "FciVoteSource.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include "CryptoNoteConfig.h"

using namespace Logging;

namespace CryptoNote {
namespace {

struct Item {
  const char* key;
  const char* unit;
  double scale;
  uint32_t baseline;
};

// Mask bit order. Power votes are milli-USD, the others cents.
constexpr std::array<Item, FuegoCostIndex::COMMODITY_COUNT> ITEMS = {{
    {"power", "USD/kWh", 1000.0, parameters::FCI_BASELINE_POWER},
    {"milk", "USD/gal", 100.0, parameters::FCI_BASELINE_MILK},
    {"bread", "USD/kg", 100.0, parameters::FCI_BASELINE_BREAD},
    {"eggs", "USD/dozen", 100.0, parameters::FCI_BASELINE_EGGS},
    {"gas", "USD/gal", 100.0, parameters::FCI_BASELINE_GAS},
    {"rice", "USD/kg", 100.0, parameters::FCI_BASELINE_RICE},
    {"beef", "USD/kg", 100.0, parameters::FCI_BASELINE_BEEF}}};

bool isPositive(double value) {
  return std::isfinite(value) && value > 0.0;
}

bool isUsable(const std::optional<double>& value) {
  return value && isPositive(*value);
}

void takeFirstUsable(std::optional<double>& slot, double value) {
  if (!isUsable(slot)) slot = value;
}

std::string upperCase(std::string code) {
  for (char& c : code) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return code;
}

bool isCompleteObject(const std::string& content) {
  const size_t first = content.find_first_not_of(" \t\r\n");
  const size_t last = content.find_last_not_of(" \t\r\n");
  if (first == std::string::npos || content[first] != '{' || content[last] != '}')
    return false;
  int depth = 0;
  bool quoted = false;
  for (size_t i = first; i <= last; ++i) {
    const char c = content[i];
    if (quoted) {
      if (c == '\\') ++i;
      else if (c == '"') quoted = false;
    } else if (c == '"') {
      quoted = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}' && --depth == 0 && i != last) {
      return false;
    }
  }
  return depth == 0 && !quoted;
}

}

FciVoteSource::FciVoteSource(const MinerConfig& config, ILogger& log)
    : logger(log, "fci"), m_path(config.fciOraclePath), m_staleDays(config.fciStaleDays) {
  const FciPriceInputs& inputs = config.fciCommandLine;
  const bool localCurrency =
      upperCase(config.fciCurrency) != "USD" || inputs.usdRate || inputs.usdRateStart;
  m_commandLine = votesFrom(inputs, localCurrency, " from the command line", "--fci-");
  if (vote().present_mask == 0) {
    logger(INFO) << "[FCI] No basket prices configured. Use --fci-power/milk/gas/bread/eggs/rice/beef or --fci-oracle to participate.";
  }
}

// A local price is voted as its change since November 2026, in USD, applied to
// the starting price. A USD price without a start price is voted as entered.
FciVoteSource::Prices FciVoteSource::votesFrom(const FciPriceInputs& inputs, bool localCurrency,
                                               const std::string& place, const std::string& flag) {
  const bool fromFile = flag.empty();
  const auto name = [&](std::string key) {
    if (!fromFile) {
      for (char& c : key) if (c == '_') c = '-';
    }
    return flag + key;
  };

  Prices votes{};
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    const std::optional<double>& now = inputs.now[i];
    const std::optional<double>& start = inputs.start[i];
    if (!now && !start) continue;

    const std::string item = ITEMS[i].key;
    std::string missing;
    const auto require = [&](const std::optional<double>& value, const std::string& key) {
      if (!isUsable(value)) missing += " " + name(key);
    };
    require(now, item);
    if (start || localCurrency) require(start, item + "_start");
    if (localCurrency) {
      require(inputs.usdRate, "usd_rate");
      require(inputs.usdRateStart, "usd_rate_start");
    }
    if (!missing.empty()) {
      logger(WARNING) << "[FCI] " << (fromFile ? place + ": " : std::string()) << item
          << " not voted" << (fromFile ? std::string() : place) << ": missing" << missing;
      continue;
    }

    if (!start) {
      votes[i] = acceptedPrice(i, *now * ITEMS[i].scale);
      continue;
    }
    const double change = localCurrency
        ? (*now * *inputs.usdRate) / (*start * *inputs.usdRateStart)
        : *now / *start;
    votes[i] = acceptedPrice(i, ITEMS[i].baseline * change);
  }
  return votes;
}

// Takes an unrounded value in vote units. Zero means not voted.
uint32_t FciVoteSource::acceptedPrice(size_t item, double units) {
  if (!isPositive(units)) return 0;
  const Item& basket = ITEMS[item];
  const double rounded = std::round(units);
  if (rounded * MAX_BASELINE_RATIO < basket.baseline ||
      rounded > static_cast<double>(basket.baseline) * MAX_BASELINE_RATIO) {
    logger(WARNING) << "[FCI] Refused " << basket.key << " price " << units / basket.scale << " "
        << basket.unit << ": more than " << MAX_BASELINE_RATIO
        << " times from the starting price of " << basket.baseline / basket.scale
        << " " << basket.unit;
    return 0;
  }
  return static_cast<uint32_t>(rounded);
}

TransactionExtraMinerBasketVote FciVoteSource::vote() {
  std::lock_guard<std::mutex> lock(m_mutex);
  reloadChangedFile();
  const bool expired = fileExpired();

  Prices prices = m_commandLine;
  uint8_t mask = 0;
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (prices[i] == 0 && !expired) prices[i] = m_file[i];
    if (prices[i] != 0) mask |= static_cast<uint8_t>(1u << i);
  }

  TransactionExtraMinerBasketVote result{mask, prices[0], prices[1], prices[2],
                                         prices[3], prices[4], prices[5], prices[6]};
  reportChangedVote(result);
  return result;
}

void FciVoteSource::reloadChangedFile() {
  if (m_path.empty()) return;

  std::error_code timeError, sizeError;
  const auto time = std::filesystem::last_write_time(m_path, timeError);
  const auto size = std::filesystem::file_size(m_path, sizeError);
  if (timeError || sizeError) {
    reportUnusableFile("cannot be read");
    return;
  }
  const Signature signature{time, size};
  if (m_seen == signature) return;

  std::ifstream file(m_path, std::ios::binary);
  if (!file) {
    reportUnusableFile("cannot be read");
    return;
  }
  std::string content(MAX_ORACLE_BYTES + 1, '\0');
  file.read(&content[0], content.size());
  content.resize(static_cast<size_t>(file.gcount()));
  m_seen = signature;
  m_unreadable = false;

  if (content.size() > MAX_ORACLE_BYTES) {
    logger(WARNING) << "[FCI] " << m_path << " is larger than 64 KiB; keeping the last good prices";
    return;
  }
  Prices prices{};
  if (!parseOracle(content, prices)) {
    logger(WARNING) << "[FCI] " << m_path << " is not a complete JSON object; keeping the last good prices";
    return;
  }
  m_file = prices;
  m_fileTime = time;
}

// A flat "key": number scanner, not a JSON parser. Without usd_rate and
// usd_rate_start the file is in USD. The first usable value of a repeated key wins.
bool FciVoteSource::parseOracle(const std::string& content, Prices& prices) {
  if (!isCompleteObject(content)) return false;
  FciPriceInputs inputs;
  const char* p = content.c_str();
  while (*p) {
    const char* keyStart = std::strchr(p, '"');
    if (!keyStart) break;
    const char* keyEnd = std::strchr(keyStart + 1, '"');
    if (!keyEnd) break;
    const std::string key(keyStart + 1, keyEnd);

    const char* colon = std::strchr(keyEnd + 1, ':');
    if (!colon) break;
    char* end = nullptr;
    const double value = std::strtod(colon + 1, &end);
    if (end == colon + 1) {
      p = keyEnd + 1;
      continue;
    }
    if (key == "usd_rate") takeFirstUsable(inputs.usdRate, value);
    if (key == "usd_rate_start") takeFirstUsable(inputs.usdRateStart, value);
    for (size_t i = 0; i < ITEMS.size(); ++i) {
      if (key == ITEMS[i].key) takeFirstUsable(inputs.now[i], value);
      if (key == std::string(ITEMS[i].key) + "_start") takeFirstUsable(inputs.start[i], value);
    }
    p = end;
  }
  if (inputs.usdRate.has_value() != inputs.usdRateStart.has_value()) {
    logger(WARNING) << "[FCI] " << m_path
        << " has only one of usd_rate and usd_rate_start; nothing is voted from the file";
    return true;
  }
  prices = votesFrom(inputs, inputs.usdRate.has_value(), m_path, "");
  return true;
}

bool FciVoteSource::fileExpired() {
  if (m_fileTime == std::filesystem::file_time_type{}) return false;
  const auto age = std::filesystem::file_time_type::clock::now() - m_fileTime;
  const bool expired = age > std::chrono::hours(24) * static_cast<int64_t>(m_staleDays);
  if (expired != m_expired) {
    m_expired = expired;
    if (expired) {
      logger(WARNING) << "[FCI] " << m_path << " is older than " << m_staleDays
          << " days; its prices are not voted until it is updated";
    } else {
      logger(INFO) << "[FCI] " << m_path << " is current again; voting its prices";
    }
  }
  return expired;
}

void FciVoteSource::reportUnusableFile(const std::string& reason) {
  if (m_unreadable) return;
  m_unreadable = true;
  m_seen.reset();
  logger(WARNING) << "[FCI] " << m_path << " " << reason << "; keeping the last good prices";
}

void FciVoteSource::reportChangedVote(const TransactionExtraMinerBasketVote& vote) {
  const Prices prices = {vote.power, vote.milk, vote.bread, vote.eggs,
                         vote.gas, vote.rice, vote.beef};
  if (vote.present_mask == m_loggedMask && prices == m_loggedPrices) return;
  m_loggedMask = vote.present_mask;
  m_loggedPrices = prices;
  if (vote.present_mask == 0) {
    logger(INFO) << "[FCI] Basket vote empty: no usable prices";
    return;
  }
  std::string list;
  for (size_t i = 0; i < ITEMS.size(); ++i)
    list += std::string(" ") + ITEMS[i].key + "=" + std::to_string(prices[i]);
  logger(INFO) << "[FCI] Basket vote active: mask=0x" << std::hex
      << static_cast<int>(vote.present_mask) << std::dec << list
      << " (power in milli-USD/kWh, rest in cents)";
}

}
