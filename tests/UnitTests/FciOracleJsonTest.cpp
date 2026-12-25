// Daemon-side contract for the file produced by tools/fci-oracle.
//
// MinerConfig::tryLoadOracleJson is a flat "key": number scanner, not a JSON
// parser. That is deliberate — it keeps the daemon dependency-free — but it
// means the oracle's output shape and the daemon's expectations have to be
// pinned together by a test. These cases feed the scanner the exact document
// the oracle writes, including the quoted metadata and the nested provenance
// block, and assert every basket key still lands as an integer number of cents.

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iterator>
#include <memory>
#include <filesystem>
#include <future>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <fstream>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

#include "gtest/gtest.h"

#include <boost/program_options.hpp>

#include "CryptoNoteCore/FciVoteSource.h"
#include "CryptoNoteCore/MinerConfig.h"

using namespace CryptoNote;

namespace {

std::string writeOracle(const std::string& name, const std::string& body) {
  const std::string path = ::testing::TempDir() + name;
  std::ofstream out(path);
  out << body;
  out.close();
  return path;
}

class RecordingLogger : public Logging::ILogger {
public:
  void operator()(const std::string&, Logging::Level, boost::posix_time::ptime,
                  const std::string& body) override {
    lines.push_back(body);
  }

  size_t count(const std::string& part) const {
    return std::count_if(lines.begin(), lines.end(), [&](const std::string& line) {
      return line.find(part) != std::string::npos;
    });
  }

  std::vector<std::string> lines;
};

MinerConfig parseConfig(const std::vector<std::string>& args,
                        const std::string& oraclePath = "") {
  MinerConfig config;
  config.fciOraclePath = oraclePath;
  boost::program_options::options_description desc;
  MinerConfig::initOptions(desc);
  boost::program_options::variables_map options;
  boost::program_options::store(
      boost::program_options::command_line_parser(args).options(desc).run(),
      options);
  config.init(options);
  return config;
}

TransactionExtraMinerBasketVote loadConfig(const std::vector<std::string>& args,
                                           const std::string& oraclePath = "") {
  RecordingLogger log;
  return FciVoteSource(parseConfig(args, oraclePath), log).vote();
}

TransactionExtraMinerBasketVote loadOracle(const std::string& path) {
  return loadConfig({}, path);
}

constexpr uint8_t EGGS_BIT = 1 << 3;
constexpr uint8_t BEEF_BIT = 1 << 6;

}  // namespace

TEST(FciOracleJsonTest, ParsesEveryBasketKeyOntoItsVoteGrid) {
  const auto path = writeOracle("fci_all_seven.json", R"({
    "power": 0.196,
    "milk": 4.106,
    "bread": 4.0345,
    "eggs": 2.272,
    "beef": 30.7192,
    "gas": 4.631,
    "rice": 2.4648
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x7f, config.present_mask);
  EXPECT_EQ(196u, config.power);  // $0.196/kWh → milli-USD, not cents
  EXPECT_EQ(411u, config.milk);   // $4.106/gal → cents
  EXPECT_EQ(403u, config.bread);  // $4.0345/kg → cents
  EXPECT_EQ(227u, config.eggs);   // $2.272/dozen → cents
  EXPECT_EQ(3072u, config.beef);  // $30.7192/kg → cents
  EXPECT_EQ(463u, config.gas);    // $4.631/gal → cents
  EXPECT_EQ(246u, config.rice);   // $2.4648/kg → cents
}

// The oracle writes quoted metadata and a nested _provenance object alongside
// the numbers. A flat scanner must skip all of it, including provenance keys
// that start with a basket key ("bread_bls_value" must not be read as "bread").
TEST(FciOracleJsonTest, SkipsQuotedMetadataAndNestedProvenance) {
  const auto path = writeOracle("fci_oracle_shape.json", R"({
  "beef": 30.7192,
  "bread": 4.0345,
  "eggs": 2.2720,
  "gas": 4.6310,
  "milk": 4.1060,
  "power": 0.1960,
  "rice": 2.4648,
  "_latest_period": "2026-09",
  "_source": "BLS Public Data API v2",
  "_notes": {},
  "_provenance": {"beef_bls_value":13.934,"bread_bls_period":"2026-09","bread_bls_series":"APU0000702111","bread_bls_value":1.83,"bread_unit":"USD/kg","eggs_bls_value":9.9,"headline_cpi_index":336.94,"headline_cpi_series":"CUUR0000SA0","rice_bls_value":1.118,"rice_unit":"USD/kg"}
}
)");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x7f, config.present_mask);
  EXPECT_EQ(403u, config.bread);
  EXPECT_EQ(246u, config.rice);
  EXPECT_EQ(196u, config.power);
  EXPECT_EQ(227u, config.eggs);
  EXPECT_EQ(3072u, config.beef);
}

TEST(FciOracleJsonTest, LeavesAbsentKeysOutOfTheVote) {
  const auto path = writeOracle("fci_partial.json", R"({
    "power": 0.196,
    "gas": 4.631
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x11, config.present_mask);
  EXPECT_EQ(196u, config.power);
  EXPECT_EQ(463u, config.gas);
  EXPECT_EQ(0u, config.milk);
  EXPECT_EQ(0u, config.rice);
}

// Zero is the "absent" sentinel on the wire, so a price that cannot reach the
// smallest step on its grid must not set its mask bit. Power's step is a tenth
// of a cent, so it survives values that would vanish on the cent grid.
TEST(FciOracleJsonTest, RejectsPricesThatRoundToZero) {
  const auto path = writeOracle("fci_degenerate.json", R"({
    "power": 0.0004,
    "milk": 0,
    "bread": -2.50,
    "gas": 4.631
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x10, config.present_mask);
  EXPECT_EQ(0u, config.power);
  EXPECT_EQ(0u, config.milk);
  EXPECT_EQ(0u, config.bread);
  EXPECT_EQ(463u, config.gas);
}

TEST(FciOracleJsonTest, RoundsOntoEachVoteGrid) {
  const auto path = writeOracle("fci_rounding.json", R"({
    "power": 0.7886,
    "milk": 3.99,
    "bread": 3.999,
    "eggs": 2.004
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(789u, config.power);  // milli-USD: 788.6 rounds up
  EXPECT_EQ(399u, config.milk);   // 399 is $3.99
  EXPECT_EQ(400u, config.bread);  // 399.9 cents rounds up
  EXPECT_EQ(200u, config.eggs);   // 200.4 cents rounds down
}

TEST(FciOracleJsonTest, MissingFileLeavesTheBasketEmpty) {
  EXPECT_EQ(0, loadOracle(::testing::TempDir() + "fci_does_not_exist.json").present_mask);
}

TEST(FciOracleJsonTest, CommandLineBeefAndEggsBeatTheFile) {
  const auto config = loadConfig(
      {"--fci-beef=30.72", "--fci-eggs=2.30"},
      writeOracle("fci_beef_eggs.json", R"({"beef": 10, "eggs": 5})"));
  EXPECT_EQ(BEEF_BIT | EGGS_BIT, config.present_mask);
  EXPECT_EQ(3072u, config.beef);
  EXPECT_EQ(230u, config.eggs);
}

TEST(FciOracleJsonTest, OldTwoCutKeysAreIgnored) {
  const auto config = loadOracle(writeOracle(
      "fci_old_cuts.json", R"({"beef_ground": 15, "beef_sirloin": 30})"));
  EXPECT_EQ(0, config.present_mask);
}


namespace {

void age(const std::string& path, int hours) {
  std::filesystem::last_write_time(
      path, std::filesystem::file_time_type::clock::now() - std::chrono::hours(hours));
}

}  // namespace

TEST(FciVoteSourceTest, ReadsTheFileAgainWhenItChanges) {
  const auto path = writeOracle("fci_live.json", R"({"gas": 4.10})");
  RecordingLogger log;
  FciVoteSource source(parseConfig({}, path), log);
  EXPECT_EQ(410u, source.vote().gas);

  writeOracle("fci_live.json", R"({"gas": 4.500, "milk": 4.19})");
  EXPECT_EQ(450u, source.vote().gas);
  EXPECT_EQ(419u, source.vote().milk);

  writeOracle("fci_live.json", R"({"gas": 4.600, "milk": 4.19})");
  age(path, 1);
  EXPECT_EQ(460u, source.vote().gas) << "same size, new modification time";

  writeOracle("fci_live.json", R"({"milk": 4.29})");
  EXPECT_EQ(0x02, source.vote().present_mask) << "an item left out stops being voted";
}

TEST(FciVoteSourceTest, ABadFileKeepsTheLastGoodPricesAndSaysSoOnce) {
  const auto path = writeOracle("fci_bad.json", R"({"gas": 4.10})");
  RecordingLogger log;
  FciVoteSource source(parseConfig({}, path), log);
  ASSERT_EQ(410u, source.vote().gas);

  size_t complaints = 0;
  for (const char* body : {R"({"gas": 9.10, "milk": )", "", "not json",
                           R"({"gas": 9.10} trailing {)", R"({"gas": "9.1)"}) {
    writeOracle("fci_bad.json", body);
    EXPECT_EQ(410u, source.vote().gas) << body;
    EXPECT_EQ(410u, source.vote().gas) << body;
    EXPECT_EQ(++complaints, log.count("keeping the last good prices")) << body;
  }

  writeOracle("fci_bad.json", "{\"gas\": 9.10}" + std::string(FciVoteSource::MAX_ORACLE_BYTES, ' '));
  EXPECT_EQ(410u, source.vote().gas);
  EXPECT_EQ(1u, log.count("larger than 64 KiB"));

  std::filesystem::remove(path);
  EXPECT_EQ(410u, source.vote().gas);
  EXPECT_EQ(410u, source.vote().gas);
  EXPECT_EQ(1u, log.count("cannot be read"));

  writeOracle("fci_bad.json", R"({"gas": 4.20})");
  EXPECT_EQ(420u, source.vote().gas);
}

TEST(FciVoteSourceTest, FilePricesExpireAndCommandLinePricesDoNot) {
  const auto path = writeOracle("fci_old.json", R"({"gas": 4.10, "milk": 4.19})");
  age(path, 24 * 31);
  RecordingLogger log;
  FciVoteSource source(parseConfig({"--fci-milk=4.00"}, path), log);
  EXPECT_EQ(0x02, source.vote().present_mask);
  EXPECT_EQ(400u, source.vote().milk);
  EXPECT_EQ(1u, log.count("is older than 30 days"));

  age(path, 24 * 29);
  EXPECT_EQ(0x12, source.vote().present_mask);
  EXPECT_EQ(400u, source.vote().milk);
  source.vote();
  EXPECT_EQ(1u, log.count("is current again"));

  FciVoteSource strict(parseConfig({"--fci-stale-days=7"}, path), log);
  EXPECT_EQ(0, strict.vote().present_mask);
}

TEST(FciVoteSourceTest, ADeletedFileStillExpires) {
  const auto path = writeOracle("fci_gone.json", R"({"gas": 4.10})");
  age(path, 24 * 31);
  RecordingLogger log;
  FciVoteSource source(parseConfig({}, path), log);
  std::filesystem::remove(path);
  EXPECT_EQ(0, source.vote().present_mask);
}

TEST(FciVoteSourceTest, RefusesPricesMoreThanTwentyTimesFromTheStartingPrice) {
  RecordingLogger log;
  // Starting prices: rice 246 cents, eggs 230 cents.
  FciVoteSource edge(parseConfig({"--fci-rice=49.20", "--fci-eggs=0.115"}), log);
  EXPECT_EQ(4920u, edge.vote().rice);
  EXPECT_EQ(12u, edge.vote().eggs);

  FciVoteSource outside(parseConfig({"--fci-rice=49.21", "--fci-eggs=0.11",
                                     "--fci-gas=411", "--fci-power=19.4"}), log);
  EXPECT_EQ(0, outside.vote().present_mask);
  EXPECT_EQ(1u, log.count("Refused gas price 411 USD/gal"));
  EXPECT_EQ(1u, log.count("Refused power price 19.4 USD/kWh"));

  const auto path = writeOracle("fci_cents.json", R"({"milk": 419, "bread": 4.13})");
  FciVoteSource file(parseConfig({}, path), log);
  EXPECT_EQ(0x04, file.vote().present_mask);
  EXPECT_EQ(1u, log.count("Refused milk price 419 USD/gal"));
}

TEST(FciVoteSourceTest, ARefusedCommandLinePriceFallsBackToTheFile) {
  const auto path = writeOracle("fci_fallback.json", R"({"gas": 4.10})");
  EXPECT_EQ(410u, loadConfig({"--fci-gas=411"}, path).gas);
}

TEST(FciVoteSourceTest, VotesFromSeveralThreadsAreConsistent) {
  const auto path = writeOracle("fci_threads.json", R"({"gas": 4.10, "milk": 4.10})");
  RecordingLogger log;
  FciVoteSource source(parseConfig({}, path), log);
  std::atomic<int> torn{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&] {
      for (int i = 0; i < 2000; ++i) {
        const auto vote = source.vote();
        if (vote.gas != vote.milk) ++torn;
      }
    });
  }
  for (int i = 0; i < 200; ++i) {
    const std::string price = i % 2 ? "4.50" : "4.100";
    const auto next = writeOracle("fci_threads.next", "{\"gas\": " + price + ", \"milk\": " + price + "}");
    std::filesystem::rename(next, path);
  }
  for (auto& reader : readers) reader.join();
  EXPECT_EQ(0, torn.load());
}

namespace {

std::vector<std::string> yen(std::initializer_list<std::string> more) {
  std::vector<std::string> args = {"--fci-currency=JPY", "--fci-usd-rate=0.0066",
                                   "--fci-usd-rate-start=0.0066"};
  args.insert(args.end(), more);
  return args;
}

constexpr uint8_t GAS_BIT = 1 << 4;

}  // namespace

// Starting prices in vote units: gas 411, rice 246.
TEST(FciRelativePriceTest, AnUnchangedPriceAndRateGiveTheStartingPriceExactly) {
  const auto vote = loadConfig(yen({"--fci-gas=176.3", "--fci-gas-start=176.3",
                                    "--fci-rice=733", "--fci-rice-start=733"}));
  EXPECT_EQ(411u, vote.gas);
  EXPECT_EQ(246u, vote.rice);
}

TEST(FciRelativePriceTest, ALocalRiseAtASteadyRateIsTheSameRise) {
  const auto vote = loadConfig(yen({"--fci-rice=660", "--fci-rice-start=600"}));
  EXPECT_EQ(271u, vote.rice);
}

TEST(FciRelativePriceTest, ARiseThatOnlyOffsetsAFallingCurrencyIsNoChange) {
  const auto vote = loadConfig({"--fci-currency=XTS", "--fci-usd-rate-start=0.03",
                                "--fci-usd-rate=0.02", "--fci-gas=150", "--fci-gas-start=100"});
  EXPECT_EQ(411u, vote.gas);
}

TEST(FciRelativePriceTest, UsdWithAStartPriceVotesTheChange) {
  EXPECT_EQ(452u, loadConfig({"--fci-gas=5.5", "--fci-gas-start=5"}).gas);
  EXPECT_EQ(452u, loadOracle(writeOracle("fci_usd_start.json",
                                         R"({"gas": 5.5, "gas_start": 5})")).gas);
}

TEST(FciRelativePriceTest, EachMissingInputIsNamedAndNothingIsVoted) {
  const struct { std::vector<std::string> args; const char* missing; } cases[] = {
      {{"--fci-currency=JPY", "--fci-usd-rate-start=0.0066", "--fci-gas=170", "--fci-gas-start=170"},
       "missing --fci-usd-rate"},
      {{"--fci-currency=JPY", "--fci-usd-rate=0.0066", "--fci-gas=170", "--fci-gas-start=170"},
       "missing --fci-usd-rate-start"},
      {yen({"--fci-gas=170"}), "missing --fci-gas-start"},
      {yen({"--fci-gas-start=170"}), "missing --fci-gas"},
      {{"--fci-currency=JPY", "--fci-gas=170"}, "missing --fci-gas-start --fci-usd-rate --fci-usd-rate-start"},
      {{"--fci-usd-rate=1.08", "--fci-gas=4"}, "missing --fci-gas-start --fci-usd-rate-start"}};
  for (const auto& c : cases) {
    RecordingLogger log;
    EXPECT_EQ(0, FciVoteSource(parseConfig(c.args), log).vote().present_mask) << c.missing;
    EXPECT_EQ(1u, log.count(std::string("gas not voted from the command line: ") + c.missing))
        << c.missing;
  }
}

TEST(FciRelativePriceTest, TheFileCanCarryItsOwnCurrency) {
  const auto path = writeOracle("fci_yen.json",
      R"({"usd_rate": 0.0044, "usd_rate_start": 0.0066, "gas": 255, "gas_start": 170, "rice": 700})");
  RecordingLogger log;
  FciVoteSource source(parseConfig({}, path), log);
  EXPECT_EQ(GAS_BIT, source.vote().present_mask);
  EXPECT_EQ(411u, source.vote().gas);
  EXPECT_EQ(1u, log.count("rice not voted: missing rice_start"));
}

TEST(FciRelativePriceTest, OneRateInTheFileVotesNothingFromIt) {
  for (const char* rate : {"usd_rate", "usd_rate_start"}) {
    const auto path = writeOracle("fci_one_rate.json",
        std::string("{\"") + rate + "\": 0.0066, \"gas\": 4.1, \"gas_start\": 4.1}");
    RecordingLogger log;
    EXPECT_EQ(0, FciVoteSource(parseConfig({}, path), log).vote().present_mask) << rate;
    EXPECT_EQ(1u, log.count("only one of usd_rate and usd_rate_start")) << rate;
  }
}

TEST(FciRelativePriceTest, PriceAndStartMustComeFromTheSamePlace) {
  const auto startInFile = writeOracle("fci_start_only.json",
      R"({"usd_rate": 0.0066, "usd_rate_start": 0.0066, "gas_start": 170})");
  EXPECT_EQ(0, loadConfig(yen({"--fci-gas=170"}), startInFile).present_mask);
  const auto priceInFile = writeOracle("fci_price_only.json",
      R"({"usd_rate": 0.0066, "usd_rate_start": 0.0066, "gas": 170})");
  EXPECT_EQ(0, loadConfig(yen({"--fci-gas-start=170"}), priceInFile).present_mask);
}

TEST(FciRelativePriceTest, TheCommandLineWinsPerItemAndTheUsdFileIsUnchanged) {
  const auto path = writeOracle("fci_usd_plain.json", R"({"gas": 4.5, "rice": 2.5})");
  const auto vote = loadConfig({"--fci-gas=187", "--fci-gas-start=170"}, path);
  EXPECT_EQ(452u, vote.gas);
  EXPECT_EQ(250u, vote.rice);
}

TEST(FciRelativePriceTest, UnusableInputsNeverVote) {
  for (const std::string bad : {"0", "-1", "nan", "inf", "1e400"}) {
    for (int slot = 0; slot < 4; ++slot) {
      std::array<std::string, 4> v = {"170", "170", "0.0066", "0.0066"};
      v[slot] = bad;
      if (bad == "1e400") v[slot] = "1e308";
      RecordingLogger log;
      FciVoteSource cli(parseConfig({"--fci-currency=JPY", "--fci-gas=" + v[0],
          "--fci-gas-start=" + v[1], "--fci-usd-rate=" + v[2],
          "--fci-usd-rate-start=" + v[3]}), log);
      EXPECT_EQ(0, cli.vote().present_mask) << bad << " in slot " << slot;
      const auto path = writeOracle("fci_bad_input.json", "{\"gas\": " + v[0] +
          ", \"gas_start\": " + v[1] + ", \"usd_rate\": " + v[2] +
          ", \"usd_rate_start\": " + v[3] + "}");
      EXPECT_EQ(0, loadOracle(path).present_mask) << bad << " in slot " << slot;
    }
  }
  EXPECT_EQ(0, loadConfig({"--fci-gas=4.1", "--fci-gas-start=0"}).present_mask);
  EXPECT_EQ(0, loadOracle(writeOracle("fci_zero_start.json",
                                      R"({"gas": 4.1, "gas_start": 0})")).present_mask);
}

TEST(FciRelativePriceTest, TheTwentyTimesGuardAppliesToTheResultingVote) {
  EXPECT_EQ(8220u, loadConfig(yen({"--fci-gas=2000", "--fci-gas-start=100"})).gas);
  RecordingLogger log;
  FciVoteSource source(parseConfig(yen({"--fci-gas=2100", "--fci-gas-start=100"})), log);
  EXPECT_EQ(0, source.vote().present_mask);
  EXPECT_EQ(1u, log.count("Refused gas price 86.31 USD/gal"));
}

namespace {

struct Daemon {
  explicit Daemon(const std::string& name, const std::vector<std::string>& args = {},
                  bool fresh = true)
      : path(::testing::TempDir() + name) {
    if (fresh) std::filesystem::remove_all(path);
    source.reset(new FciVoteSource(parseConfig(args), log, path, [this] { return now; }));
  }

  bool set(const std::vector<std::string>& args) { return source->setPrices(args, message); }

  std::string file() const {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }

  std::string path;
  RecordingLogger log;
  std::time_t now = std::time(nullptr);
  std::unique_ptr<FciVoteSource> source;
  std::string message;
};

constexpr std::time_t DAY = 24 * 60 * 60;

std::string dateOf(std::time_t time) {
  char text[16];
  std::strftime(text, sizeof(text), "%Y-%m-%d", std::gmtime(&time));
  return text;
}

}  // namespace

TEST(FciSetPricesTest, ASubsetKeepsTheOtherPricesAndTheirDates) {
  Daemon daemon("fci_set_subset.json");
  EXPECT_EQ(0u, daemon.log.count("cannot be read"));
  ASSERT_TRUE(daemon.set({"gas=4.10", "milk=4.50"})) << daemon.message;
  EXPECT_EQ(410u, daemon.source->vote().gas);
  EXPECT_EQ(450u, daemon.source->vote().milk);

  const std::string first = dateOf(daemon.now);
  daemon.now += 10 * DAY;
  ASSERT_TRUE(daemon.set({"milk=4.60"})) << daemon.message;
  EXPECT_EQ(410u, daemon.source->vote().gas);
  EXPECT_EQ(460u, daemon.source->vote().milk);
  EXPECT_NE(std::string::npos, daemon.file().find("\"gas_date\": \"" + first + "\""));
  EXPECT_NE(std::string::npos, daemon.file().find("\"milk_date\": \"" + dateOf(daemon.now) + "\""));
}

TEST(FciSetPricesTest, OneBadKeyOrValueChangesNothing) {
  Daemon daemon("fci_set_bad.json");
  ASSERT_TRUE(daemon.set({"gas=4.10"}));
  const std::string before = daemon.file();
  for (const char* bad : {"mlik=4.5", "milk", "milk=", "milk=0", "milk=-1", "milk=nan",
                          "milk=inf", "milk=4.5x", "milk=450", "gas=4.2", "milk_date=2026-01-01",
                          "usd_rate=1.1", "usd_rate_start=1.1"}) {
    EXPECT_FALSE(daemon.set({"gas=4.20", bad})) << bad;
    EXPECT_EQ(before, daemon.file()) << bad;
    EXPECT_EQ(410u, daemon.source->vote().gas) << bad;
  }
  EXPECT_FALSE(daemon.set({}));
}

TEST(FciSetPricesTest, TheFileRulesApplyToTheLine) {
  Daemon foreign("fci_set_foreign.json", {"--fci-currency=XTS"});
  EXPECT_FALSE(foreign.set({"gas=250"}));
  EXPECT_FALSE(foreign.set({"gas=250", "usd_rate=0.009", "usd_rate_start=0.01"})) << "no start";
  ASSERT_TRUE(foreign.set({"gas=250", "gas_start=200", "usd_rate=0.009", "usd_rate_start=0.01"}))
      << foreign.message;
  EXPECT_EQ(462u, foreign.source->vote().gas);
  ASSERT_TRUE(foreign.set({"usd_rate=0.01"})) << foreign.message;
  EXPECT_EQ(514u, foreign.source->vote().gas);
  EXPECT_FALSE(foreign.set({"usd_rate=1000"}));
  EXPECT_EQ(514u, foreign.source->vote().gas);

  Daemon startFirst("fci_set_start.json");
  ASSERT_TRUE(startFirst.set({"gas_start=5"})) << startFirst.message;
  ASSERT_TRUE(startFirst.set({"gas=5.5"}));
  EXPECT_EQ(452u, startFirst.source->vote().gas);
}

TEST(FciSetPricesTest, EachItemExpiresOnItsOwnDate) {
  Daemon daemon("fci_set_expiry.json");
  ASSERT_TRUE(daemon.set({"gas=4.10"}));
  daemon.now += 20 * DAY;
  ASSERT_TRUE(daemon.set({"milk=4.50"}));
  daemon.now += 15 * DAY;
  EXPECT_EQ(0x02, daemon.source->vote().present_mask);
  daemon.now += 20 * DAY;
  EXPECT_EQ(0, daemon.source->vote().present_mask);
  EXPECT_EQ(1u, daemon.log.count("gas price is older than 30 days"));
}

TEST(FciSetPricesTest, ARewriteDoesNotRenewAHandWrittenPrice) {
  const auto path = writeOracle("fci_set_undated.json", R"({"gas": 4.10})");
  age(path, 24 * 29);
  Daemon daemon("fci_set_undated.json", {}, false);
  ASSERT_TRUE(daemon.set({"milk=4.50"})) << daemon.message;
  EXPECT_EQ(0x12, daemon.source->vote().present_mask);
  daemon.now += 3 * DAY;
  EXPECT_EQ(0x02, daemon.source->vote().present_mask);
}

TEST(FciSetPricesTest, ADateInTheFutureOrMalformedIsNotVoted) {
  const std::string later = dateOf(std::time(nullptr) + 3 * DAY);
  writeOracle("fci_set_dates.json", "{\"gas\": 4.1, \"gas_date\": \"" + later +
                  "\", \"milk\": 4.5, \"milk_date\": \"2026-13-40\", \"rice\": 2.5}");
  Daemon daemon("fci_set_dates.json", {}, false);
  EXPECT_EQ(0x20, daemon.source->vote().present_mask);
  EXPECT_NE(std::string::npos, daemon.source->describe().find("its date is in the future"));
  EXPECT_EQ(1u, daemon.log.count("milk_date is not a YYYY-MM-DD date"));
}

TEST(FciSetPricesTest, ARestartReadsTheFileBack) {
  {
    Daemon daemon("fci_set_restart.json");
    ASSERT_TRUE(daemon.set({"gas=4.10", "power=0.21", "beef=31.5"}));
  }
  Daemon again("fci_set_restart.json", {}, false);
  const auto vote = again.source->vote();
  EXPECT_EQ(410u, vote.gas);
  EXPECT_EQ(210u, vote.power);
  EXPECT_EQ(3150u, vote.beef);
}

TEST(FciSetPricesTest, AFailedWriteKeepsTheOldFileAndVotes) {
  Daemon daemon("fci_set_write.json");
  ASSERT_TRUE(daemon.set({"gas=4.10"}));
  const std::string before = daemon.file();
  std::filesystem::create_directory(daemon.path + ".tmp");
  EXPECT_FALSE(daemon.set({"gas=4.20"}));
  EXPECT_NE(std::string::npos, daemon.message.find("could not write"));
  EXPECT_EQ(before, daemon.file());
  EXPECT_EQ(410u, daemon.source->vote().gas);
  std::filesystem::remove(daemon.path + ".tmp");
}

TEST(FciSetPricesTest, CommandLinePricesExpireAndStillWinUntilThen) {
  Daemon daemon("fci_set_cli.json", {"--fci-gas=4.00"});
  ASSERT_TRUE(daemon.set({"gas=4.50"}));
  EXPECT_NE(std::string::npos, daemon.message.find("command line price is still the one voted"));
  EXPECT_EQ(400u, daemon.source->vote().gas);
  daemon.now += 20 * DAY;
  ASSERT_TRUE(daemon.set({"gas=4.60"}));
  daemon.now += 11 * DAY;
  EXPECT_EQ(460u, daemon.source->vote().gas);
  daemon.now += 30 * DAY;
  EXPECT_EQ(0, daemon.source->vote().present_mask);
}

TEST(FciSetPricesTest, ShowSaysWhatIsVotedAndWhyNotWithoutStartingPrices) {
  Daemon daemon("fci_set_show.json", {"--fci-rice=900"});
  ASSERT_TRUE(daemon.set({"gas=4.50"}));
  daemon.now += 2 * DAY;
  const std::string shown = daemon.source->describe();
  EXPECT_NE(std::string::npos, shown.find("gas: voting 4.5 USD/gal (price file, ")) << shown;
  EXPECT_NE(std::string::npos, shown.find("days old")) << shown;
  EXPECT_NE(std::string::npos, shown.find("milk: not voted (no price entered)")) << shown;
  EXPECT_NE(std::string::npos, shown.find("rice: not voted (command line: Refused rice")) << shown;
  for (const char* startingPrice : {"2.46", "4.19", "4.11", "30.72", "0.194"}) {
    EXPECT_EQ(std::string::npos, shown.find(startingPrice)) << startingPrice;
    EXPECT_EQ(0u, daemon.log.count(startingPrice)) << startingPrice;
  }
}

TEST(FciSetPricesTest, ADaemonWithNoPriceIsRemindedOnceADay) {
  Daemon daemon("fci_set_remind.json");
  const auto remind = [&] { daemon.source->remindIfEmpty(daemon.source->vote()); };
  const char* text = "Your blocks carry no price vote";
  remind();
  remind();
  daemon.now += DAY - 1;
  remind();
  EXPECT_EQ(1u, daemon.log.count(text));
  daemon.now += 1;
  remind();
  EXPECT_EQ(2u, daemon.log.count(text));
  ASSERT_TRUE(daemon.set({"gas=4.10"}));
  daemon.now += 2 * DAY;
  remind();
  EXPECT_EQ(2u, daemon.log.count(text));
}

TEST(FciRateTest, ARateLessFileIsIgnoredByANodeWithAnotherCurrency) {
  writeOracle("fci_rate_less.json", R"({"gas": 1.9})");
  Daemon daemon("fci_rate_less.json", {"--fci-currency=XTS"}, false);
  EXPECT_EQ(0, daemon.source->vote().present_mask);
  EXPECT_EQ(1u, daemon.log.count("gas not voted: missing usd_rate usd_rate_start"));
}

TEST(FciRateTest, TheRateAgesLikeAPriceAndTheStartRateDoesNot) {
  Daemon daemon("fci_rate_age.json", {"--fci-currency=XTS"});
  ASSERT_TRUE(daemon.set({"gas=250", "gas_start=200", "usd_rate=0.009", "usd_rate_start=0.01"}));
  const std::string set = dateOf(daemon.now);
  EXPECT_NE(std::string::npos, daemon.file().find("\"usd_rate_date\": \"" + set + "\""));

  daemon.now += 20 * DAY;
  ASSERT_TRUE(daemon.set({"gas=260"}));
  EXPECT_NE(std::string::npos, daemon.file().find("\"usd_rate_date\": \"" + set + "\""));
  EXPECT_NE(std::string::npos, daemon.source->describe().find("usd_rate: 20 days old"));
  EXPECT_NE(0, daemon.source->vote().present_mask);

  daemon.now += 15 * DAY;
  EXPECT_EQ(0, daemon.source->vote().present_mask);
  EXPECT_EQ(0, daemon.source->vote().present_mask);
  EXPECT_EQ(1u, daemon.log.count("usd_rate is older than 30 days"));
  EXPECT_NE(std::string::npos, daemon.source->describe().find("usd_rate: 35 days old"));
  ASSERT_TRUE(daemon.set({"gas=270"}));
  EXPECT_NE(std::string::npos, daemon.message.find("give usd_rate again"));

  ASSERT_TRUE(daemon.set({"usd_rate=0.009"}));
  EXPECT_EQ(499u, daemon.source->vote().gas);
}

TEST(FciRateTest, AHandWrittenRateWithoutADateAgesByTheFile) {
  const auto path = writeOracle("fci_rate_undated.json",
      R"({"usd_rate": 0.01, "usd_rate_start": 0.01, "gas": 5, "gas_start": 5,
          "gas_date": ")" + dateOf(std::time(nullptr)) + R"("})");
  age(path, 24 * 31);
  Daemon daemon("fci_rate_undated.json", {}, false);
  EXPECT_EQ(0, daemon.source->vote().present_mask);
}

TEST(FciRateTest, ADateOneDayAheadOfUtcIsAcceptedAndTwoAreNot) {
  const std::time_t now = std::time(nullptr);
  writeOracle("fci_dates_ahead.json", "{\"gas\": 4.1, \"gas_date\": \"" + dateOf(now + DAY) +
      "\", \"milk\": 4.5, \"milk_date\": \"" + dateOf(now + 2 * DAY) + "\"}");
  Daemon daemon("fci_dates_ahead.json", {}, false);
  daemon.now = now;
  EXPECT_EQ(0x10, daemon.source->vote().present_mask);
}

TEST(FciSetPricesTest, SetDoesNotReviveAPriceOrRateWithABadDate) {
  writeOracle("fci_bad_date.json", R"({"beef": 30, "beef_date": "2020-1-1\", \"rice\": \"9", "gas": 5,
      "gas_start": 5, "usd_rate": 0.01, "usd_rate_start": 0.01, "usd_rate_date": "01.01.2020",
      "beef_start": 30})");
  Daemon daemon("fci_bad_date.json", {}, false);
  ASSERT_TRUE(daemon.set({"milk=4.50", "milk_start=4.50"})) << daemon.message;
  EXPECT_EQ(0, daemon.source->vote().present_mask);
  EXPECT_NE(std::string::npos, daemon.file().find("\"beef_date\": \"invalid\""));
  EXPECT_NE(std::string::npos, daemon.file().find("\"usd_rate_date\": \"invalid\""));
  EXPECT_EQ(std::string::npos, daemon.file().find("rice"));

  ASSERT_TRUE(daemon.set({"usd_rate=0.01"}));
  EXPECT_EQ(0x12, daemon.source->vote().present_mask) << "beef still has its bad date";
  ASSERT_TRUE(daemon.set({"beef=30"}));
  EXPECT_EQ(0x52, daemon.source->vote().present_mask);
}

#ifndef _WIN32
TEST(FciSetPricesTest, AFifoAsPriceFileIsRefusedWithoutBlocking) {
  const std::string path = ::testing::TempDir() + "fci_fifo.json";
  std::filesystem::remove_all(path);
  ASSERT_EQ(0, mkfifo(path.c_str(), 0600));
  Daemon daemon("fci_fifo.json", {}, false);
  auto call = std::async(std::launch::async, [&] { return daemon.set({"gas=4.10"}); });
  const bool returned = call.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  if (!returned) {
    const int writer = ::open(path.c_str(), O_WRONLY | O_NONBLOCK);
    if (writer >= 0) ::close(writer);
  }
  EXPECT_TRUE(returned);
  EXPECT_FALSE(call.get());
  EXPECT_NE(std::string::npos, daemon.message.find("is not a regular file")) << daemon.message;
  EXPECT_EQ(0, daemon.source->vote().present_mask);
  std::filesystem::remove(path);
}
#endif
