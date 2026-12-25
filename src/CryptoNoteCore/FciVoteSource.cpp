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

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <locale>
#include <set>
#include <sstream>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "Common/JsonValue.h"
#include "CryptoNoteConfig.h"

using namespace Logging;

namespace CryptoNote {
namespace {

constexpr std::time_t DAY_SECONDS = 24 * 60 * 60;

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

// Days since 1970-01-01 of a calendar date (Howard Hinnant's days_from_civil).
int64_t daysFromCivil(int64_t year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int64_t era = year / 400;
  const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
  const unsigned dayOfYear = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
  const unsigned dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return era * 146097 + static_cast<int64_t>(dayOfEra) - 719468;
}

// Never parses, so the price it belongs to stays unvoted until entered again.
const char UNUSABLE_DATE[] = "\"invalid\"";

std::string formatDate(std::time_t time) {
  std::tm utc{};
#ifdef _WIN32
  if (gmtime_s(&utc, &time) != 0) return std::string();
#else
  if (!gmtime_r(&time, &utc)) return std::string();
#endif
  char text[16];
  std::strftime(text, sizeof(text), "%Y-%m-%d", &utc);
  return text;
}

bool parseDate(const std::string& text, std::time_t& time) {
  unsigned year = 0, month = 0, day = 0;
  if (text.size() != 10 || std::sscanf(text.c_str(), "%4u-%2u-%2u", &year, &month, &day) != 3 ||
      year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
    return false;
  }
  time = static_cast<std::time_t>(daysFromCivil(year, month, day)) * DAY_SECONDS;
  return formatDate(time) == text;
}

std::time_t toTime(std::filesystem::file_time_type time) {
  return std::time(nullptr) + std::chrono::duration_cast<std::chrono::seconds>(
      time - std::filesystem::file_time_type::clock::now()).count();
}

std::string formatNumber(double value) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::fixed << std::setprecision(12) << value;
  std::string text = out.str();
  text.erase(text.find_last_not_of('0') + 1);
  if (text.back() == '.') text.pop_back();
  return text;
}

bool parseNumber(const std::string& text, double& value) {
  std::istringstream in(text);
  in.imbue(std::locale::classic());
  return (in >> value) && in.eof() && isPositive(value);
}

}

FciVoteSource::FciVoteSource(const MinerConfig& config, ILogger& log,
                             const std::string& defaultPath, Clock clock)
    : logger(log, "fci"), m_clock(std::move(clock)),
      m_path(config.fciOraclePath.empty() ? defaultPath : config.fciOraclePath),
      m_defaultPath(config.fciOraclePath.empty()), m_staleDays(config.fciStaleDays),
      m_started(m_clock()) {
  const FciPriceInputs& inputs = config.fciCommandLine;
  m_foreignCurrency = upperCase(config.fciCurrency) != "USD";
  m_localCommandLine = m_foreignCurrency || inputs.usdRate || inputs.usdRateStart;
  m_commandLine = evaluate(inputs, m_localCommandLine, "--fci-");
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (!m_commandLine.problems[i].empty()) {
      logger(WARNING) << "[FCI] " << ITEMS[i].key << " not voted from the command line: "
          << m_commandLine.problems[i];
    }
  }
  if (vote().present_mask == 0) {
    logger(INFO) << "[FCI] No basket prices yet. Enter yours with the console command set_fci, "
        "for example: set_fci power=<USD per kWh> milk=<USD per gallon>";
  }
}

// A local price is voted as its change since November 2026, in USD, applied to
// the starting price. A USD price without a start price is voted as entered.
FciVoteSource::Evaluation FciVoteSource::evaluate(const FciPriceInputs& inputs, bool localCurrency,
                                                  const std::string& flag) const {
  const auto name = [&](std::string key) {
    if (!flag.empty()) {
      for (char& c : key) if (c == '_') c = '-';
    }
    return flag + key;
  };

  Evaluation result;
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
      result.problems[i] = "missing" + missing;
      continue;
    }

    double units = *now * ITEMS[i].scale;
    if (start) {
      const double change = localCurrency
          ? (*now * *inputs.usdRate) / (*start * *inputs.usdRateStart)
          : *now / *start;
      units = ITEMS[i].baseline * change;
    }
    const double rounded = std::round(units);
    if (!isPositive(units) || rounded * MAX_BASELINE_RATIO < ITEMS[i].baseline ||
        rounded > static_cast<double>(ITEMS[i].baseline) * MAX_BASELINE_RATIO) {
      std::ostringstream problem;
      problem << "Refused " << item << " price " << units / ITEMS[i].scale << " " << ITEMS[i].unit
          << ": more than " << MAX_BASELINE_RATIO << " times from the starting price";
      result.problems[i] = problem.str();
      result.outOfRange[i] = true;
      continue;
    }
    result.votes[i] = static_cast<uint32_t>(rounded);
  }
  return result;
}

bool FciVoteSource::parseFile(const std::string& content, PriceFile& file) {
  if (!isCompleteObject(content)) return false;
  try {
    const Common::JsonValue json = Common::JsonValue::fromString(content);
    for (const auto& member : json.getObject()) {
      const std::string& key = member.first;
      const Common::JsonValue& value = member.second;
      for (size_t i = 0; i < ITEMS.size(); ++i) {
        if (key == std::string(ITEMS[i].key) + "_date") {
          file.dates[i] = value.isString() ? value.getString() : std::string("not a date");
        }
      }
      if (key == "usd_rate_date") {
        file.rateDate = value.isString() ? value.getString() : std::string("not a date");
      }
      if (!value.isInteger() && !value.isReal()) continue;
      const double number = value.isReal() ? value.getReal()
                                           : static_cast<double>(value.getInteger());
      if (key == "usd_rate") file.inputs.usdRate = number;
      if (key == "usd_rate_start") file.inputs.usdRateStart = number;
      for (size_t i = 0; i < ITEMS.size(); ++i) {
        if (key == ITEMS[i].key) file.inputs.now[i] = number;
        if (key == std::string(ITEMS[i].key) + "_start") file.inputs.start[i] = number;
      }
    }
  } catch (const std::exception&) {
    return false;
  }
  return true;
}

bool FciVoteSource::hasOneRate(const FciPriceInputs& inputs) {
  return inputs.usdRate.has_value() != inputs.usdRateStart.has_value();
}

// Without usd_rate and usd_rate_start the file is in USD, which only a node
// whose own currency is USD accepts.
FciVoteSource::Loaded FciVoteSource::load(const PriceFile& file, std::time_t modified) const {
  Loaded result;
  if (hasOneRate(file.inputs)) {
    for (size_t i = 0; i < ITEMS.size(); ++i) {
      if (file.inputs.now[i]) {
        result.evaluation.problems[i] = "the price file has only one of usd_rate and usd_rate_start";
      }
    }
  } else if (m_foreignCurrency && !file.inputs.usdRate) {
    for (size_t i = 0; i < ITEMS.size(); ++i) {
      if (file.inputs.now[i]) {
        result.evaluation.problems[i] = "missing usd_rate usd_rate_start (--fci-currency is not USD)";
      }
    }
  } else {
    result.evaluation = evaluate(file.inputs, file.inputs.usdRate.has_value(), "");
  }
  result.usesRate = file.inputs.usdRate.has_value();
  result.rateDated = modified;
  if (file.rateDate && !parseDate(*file.rateDate, result.rateDated)) {
    result.badRateDate = "usd_rate_date is not a YYYY-MM-DD date";
  }
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    result.dated[i] = modified;
    if (file.dates[i] && !parseDate(*file.dates[i], result.dated[i])) {
      result.badDate[i] = std::string(ITEMS[i].key) + "_date is not a YYYY-MM-DD date";
    }
  }
  return result;
}

bool FciVoteSource::readContent(std::string& content, std::string& problem) const {
  content.assign(MAX_ORACLE_BYTES + 1, '\0');
  size_t length = 0;
#ifdef _WIN32
  std::error_code error;
  if (!std::filesystem::is_regular_file(m_path, error)) {
    problem = "is not a regular file";
    return false;
  }
  std::ifstream file(m_path, std::ios::binary);
  if (!file) {
    problem = "cannot be read";
    return false;
  }
  file.read(&content[0], content.size());
  length = static_cast<size_t>(file.gcount());
#else
  // Non-blocking, so that a FIFO cannot hold the lock that block templates need.
  const int descriptor = ::open(m_path.c_str(), O_RDONLY | O_NONBLOCK);
  if (descriptor < 0) {
    problem = "cannot be read";
    return false;
  }
  struct stat status;
  if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode)) {
    ::close(descriptor);
    problem = "is not a regular file";
    return false;
  }
  ssize_t got = 0;
  while (length < content.size() &&
         (got = ::read(descriptor, &content[length], content.size() - length)) > 0) {
    length += static_cast<size_t>(got);
  }
  ::close(descriptor);
  if (got < 0) {
    problem = "cannot be read";
    return false;
  }
#endif
  content.resize(length);
  if (content.size() > MAX_ORACLE_BYTES) {
    problem = "is larger than 64 KiB";
    return false;
  }
  return true;
}

void FciVoteSource::reloadChangedFile() {
  if (m_path.empty()) return;

  std::error_code timeError, sizeError;
  const auto time = std::filesystem::last_write_time(m_path, timeError);
  const auto size = std::filesystem::file_size(m_path, sizeError);
  if (timeError || sizeError) {
    std::error_code ignored;
    if (m_loaded || !m_defaultPath || std::filesystem::exists(m_path, ignored)) {
      reportUnusableFile("cannot be read");
    }
    return;
  }
  const Signature signature{time, size};
  if (m_seen == signature) return;

  std::string content, problem;
  if (!readContent(content, problem) && problem != "is larger than 64 KiB") {
    reportUnusableFile(problem);
    return;
  }
  m_seen = signature;
  m_unreadable = false;

  PriceFile file;
  if (problem.empty() && !parseFile(content, file)) problem = "is not a complete JSON object";
  if (!problem.empty()) {
    logger(WARNING) << "[FCI] " << m_path << " " << problem << "; keeping the last good prices";
    return;
  }
  m_file = load(file, toTime(time));
  m_loaded = true;
  if (hasOneRate(file.inputs)) {
    logger(WARNING) << "[FCI] " << m_path
        << " has only one of usd_rate and usd_rate_start; nothing is voted from the file";
    return;
  }
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    for (const std::string* text : {&m_file.evaluation.problems[i], &m_file.badDate[i]}) {
      if (!text->empty()) {
        logger(WARNING) << "[FCI] " << m_path << ": " << ITEMS[i].key << " not voted: " << *text;
      }
    }
  }
}

FciVoteSource::Prices FciVoteSource::currentPrices(Texts& status) {
  reloadChangedFile();
  const std::time_t now = m_clock();
  const std::time_t lifetime = static_cast<std::time_t>(m_staleDays) * DAY_SECONDS;
  const auto days = [&](std::time_t since) {
    return std::to_string(std::max<std::time_t>(0, now - since) / DAY_SECONDS) + " days old";
  };

  const std::string rate = rateProblem(m_file, now);
  if (rate != m_loggedRateProblem) {
    m_loggedRateProblem = rate;
    if (!rate.empty()) {
      logger(WARNING) << "[FCI] " << m_path << ": " << rate << "; prices that need it are not voted";
    }
  }

  Prices prices{};
  std::array<bool, ITEM_COUNT> expired{};
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    std::string commandLine = m_commandLine.problems[i];
    if (m_commandLine.votes[i] != 0) {
      if (now - m_started <= lifetime) {
        prices[i] = m_commandLine.votes[i];
        status[i] = "command line, " + days(m_started);
        continue;
      }
      expired[i] = true;
      commandLine = "expired, " + days(m_started);
    }

    std::string file = m_file.evaluation.problems[i];
    if (!m_file.badDate[i].empty()) {
      file = m_file.badDate[i];
    } else if (m_file.evaluation.votes[i] != 0) {
      if (m_file.dated[i] > now + DAY_SECONDS) {
        file = "its date is in the future";
      } else if (now - m_file.dated[i] > lifetime) {
        expired[i] = true;
        file = "expired, " + days(m_file.dated[i]);
      } else if (!rate.empty()) {
        file = rate;
      } else {
        prices[i] = m_file.evaluation.votes[i];
        expired[i] = false;
        status[i] = "price file, " + days(m_file.dated[i]);
        continue;
      }
    }

    if (!commandLine.empty()) status[i] = "command line: " + commandLine;
    if (!file.empty()) status[i] += (status[i].empty() ? "" : "; ") + ("price file: " + file);
    if (status[i].empty()) status[i] = "no price entered";
  }
  reportExpired(expired);
  return prices;
}

void FciVoteSource::reportExpired(const std::array<bool, ITEM_COUNT>& expired) {
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (expired[i] == m_expired[i]) continue;
    m_expired[i] = expired[i];
    if (expired[i]) {
      logger(WARNING) << "[FCI] " << ITEMS[i].key << " price is older than " << m_staleDays
          << " days; not voted until it is entered again";
    } else {
      logger(INFO) << "[FCI] " << ITEMS[i].key << " price is current again";
    }
  }
}

// The exchange rate now ages like a price; the November 2026 rate does not.
std::string FciVoteSource::rateProblem(const Loaded& loaded, std::time_t now) const {
  if (!loaded.usesRate) return std::string();
  if (!loaded.badRateDate.empty()) return loaded.badRateDate;
  if (loaded.rateDated > now + DAY_SECONDS) return "usd_rate_date is in the future";
  if (now - loaded.rateDated > static_cast<std::time_t>(m_staleDays) * DAY_SECONDS) {
    return "usd_rate is older than " + std::to_string(m_staleDays) + " days";
  }
  return std::string();
}

TransactionExtraMinerBasketVote FciVoteSource::vote() {
  std::lock_guard<std::mutex> lock(m_mutex);
  return voteLocked();
}

TransactionExtraMinerBasketVote FciVoteSource::voteLocked() {
  Texts status;
  const Prices prices = currentPrices(status);
  uint8_t mask = 0;
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (prices[i] != 0) mask |= static_cast<uint8_t>(1u << i);
  }
  reportChangedVote(prices);
  return TransactionExtraMinerBasketVote{mask, prices[0], prices[1], prices[2],
                                         prices[3], prices[4], prices[5], prices[6]};
}

void FciVoteSource::remindIfEmpty(const TransactionExtraMinerBasketVote& vote) {
  if (vote.present_mask != 0) return;
  std::lock_guard<std::mutex> lock(m_mutex);
  const std::time_t now = m_clock();
  if (m_reminded && now - *m_reminded < REMINDER_SECONDS) return;
  m_reminded = now;
  logger(WARNING) << "[FCI] Your blocks carry no price vote. Enter the prices you pay with the "
      "console command set_fci (show_fci lists what is missing)";
}

bool FciVoteSource::writeFile(const PriceFile& file, std::string& problem) const {
  std::ostringstream out;
  out << "{";
  const char* separator = "\n";
  const auto member = [&](const std::string& key, const std::string& value) {
    out << separator << "  \"" << key << "\": " << value;
    separator = ",\n";
  };
  const auto number = [&](const std::string& key, const std::optional<double>& value) {
    if (isUsable(value)) member(key, formatNumber(*value));
  };
  number("usd_rate", file.inputs.usdRate);
  number("usd_rate_start", file.inputs.usdRateStart);
  const auto date = [&](const std::string& key, const std::string& text) {
    std::time_t parsed;
    member(key, parseDate(text, parsed) ? "\"" + text + "\"" : UNUSABLE_DATE);
  };
  if (file.rateDate) date("usd_rate_date", *file.rateDate);
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    const std::string item = ITEMS[i].key;
    number(item, file.inputs.now[i]);
    number(item + "_start", file.inputs.start[i]);
    if (file.dates[i]) date(item + "_date", *file.dates[i]);
  }
  out << "\n}\n";

  const std::string temporary = m_path + ".tmp";
  std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
  stream << out.str();
  stream.close();
  std::error_code error;
  if (stream) std::filesystem::rename(temporary, m_path, error);
  if (!stream || error) {
    std::filesystem::remove(temporary, error);
    problem = "could not write " + m_path;
    return false;
  }
  return true;
}

bool FciVoteSource::setPrices(const std::vector<std::string>& args, std::string& message) {
  std::lock_guard<std::mutex> lock(m_mutex);
  const auto refuse = [&](const std::string& reason) {
    message = "Nothing changed: " + reason;
    return false;
  };
  if (m_path.empty()) return refuse("there is no data folder for the price file");
  if (args.empty()) return refuse("usage: set_fci item=price ...");

  PriceFile file;
  std::time_t modified = m_clock();
  std::error_code error;
  if (std::filesystem::exists(m_path, error)) {
    std::string content, problem;
    if (!readContent(content, problem)) return refuse(m_path + " " + problem);
    if (!parseFile(content, file)) {
      return refuse(m_path + " is not a complete JSON object; correct or remove it");
    }
    const auto time = std::filesystem::last_write_time(m_path, error);
    if (!error) modified = toTime(time);
  }
  // Rewriting the file renews its date, so keep the old one for prices without their own.
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (file.inputs.now[i] && !file.dates[i]) file.dates[i] = formatDate(modified);
  }
  if (file.inputs.usdRate && !file.rateDate) file.rateDate = formatDate(modified);
  const Loaded before = load(file, modified);

  std::set<std::string> seen;
  std::array<bool, ITEM_COUNT> named{};
  for (const std::string& arg : args) {
    const size_t equals = arg.find('=');
    const std::string key = arg.substr(0, equals);
    double value = 0;
    std::optional<double>* slot = nullptr;
    if (key == "usd_rate") {
      slot = &file.inputs.usdRate;
      file.rateDate = formatDate(m_clock());
    }
    if (key == "usd_rate_start") slot = &file.inputs.usdRateStart;
    for (size_t i = 0; i < ITEMS.size(); ++i) {
      if (key == ITEMS[i].key) {
        slot = &file.inputs.now[i];
        file.dates[i] = formatDate(m_clock());
        named[i] = true;
      } else if (key == std::string(ITEMS[i].key) + "_start") {
        slot = &file.inputs.start[i];
        named[i] = true;
      }
    }
    if (!slot) return refuse("unknown key " + key);
    if (!seen.insert(key).second) return refuse(key + " is given twice");
    if (equals == std::string::npos || !parseNumber(arg.substr(equals + 1), value)) {
      return refuse(arg + " is not a price above zero");
    }
    *slot = value;
  }

  if (hasOneRate(file.inputs)) return refuse("give both usd_rate and usd_rate_start");
  if (m_foreignCurrency && !file.inputs.usdRate) {
    return refuse("--fci-currency is not USD, so give usd_rate and usd_rate_start");
  }
  const Loaded after = load(file, modified);
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    const bool broken = after.evaluation.outOfRange[i] && !before.evaluation.outOfRange[i];
    if (broken || (named[i] && file.inputs.now[i] && after.evaluation.votes[i] == 0)) {
      return refuse(std::string(ITEMS[i].key) + ": " + after.evaluation.problems[i]);
    }
  }

  std::string problem;
  if (!writeFile(file, problem)) return refuse(problem);
  m_seen.reset();
  voteLocked();
  message = "Saved to " + m_path;
  const std::string rate = rateProblem(m_file, m_clock());
  if (!rate.empty()) message += "\n" + rate + "; give usd_rate again";
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (named[i] && m_commandLine.votes[i] != 0 &&
        m_clock() - m_started <= static_cast<std::time_t>(m_staleDays) * DAY_SECONDS) {
      message += std::string("\n") + ITEMS[i].key + ": the command line price is still the one voted";
    }
  }
  return true;
}

std::string FciVoteSource::describe() {
  std::lock_guard<std::mutex> lock(m_mutex);
  Texts status;
  const Prices prices = currentPrices(status);
  std::ostringstream out;
  out << "Price file: " << (m_path.empty() ? std::string("none") : m_path) << "\n";
  if (m_file.usesRate) {
    const std::time_t now = m_clock();
    const std::string problem = rateProblem(m_file, now);
    out << "usd_rate: " << std::max<std::time_t>(0, now - m_file.rateDated) / DAY_SECONDS
        << " days old" << (problem.empty() ? std::string() : " (" + problem + ")") << "\n";
  }
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    out << ITEMS[i].key << ": ";
    if (prices[i] != 0) {
      out << "voting " << prices[i] / ITEMS[i].scale << " " << ITEMS[i].unit;
    } else {
      out << "not voted";
    }
    out << " (" << status[i] << ")\n";
  }
  return out.str();
}

void FciVoteSource::reportUnusableFile(const std::string& reason) {
  if (m_unreadable) return;
  m_unreadable = true;
  m_seen.reset();
  logger(WARNING) << "[FCI] " << m_path << " " << reason << "; keeping the last good prices";
}

void FciVoteSource::reportChangedVote(const Prices& prices) {
  if (prices == m_loggedPrices) return;
  m_loggedPrices = prices;
  std::string list;
  uint8_t mask = 0;
  for (size_t i = 0; i < ITEMS.size(); ++i) {
    if (prices[i] != 0) mask |= static_cast<uint8_t>(1u << i);
    list += std::string(" ") + ITEMS[i].key + "=" + std::to_string(prices[i]);
  }
  if (mask == 0) {
    logger(INFO) << "[FCI] Basket vote empty: no usable prices";
    return;
  }
  logger(INFO) << "[FCI] Basket vote active: mask=0x" << std::hex << static_cast<int>(mask)
      << std::dec << list << " (power in milli-USD/kWh, rest in cents)";
}

}
