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
#include <filesystem>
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

TEST(FciOracleJsonTest, CurrencyRateAppliesToTheCommandLineNotTheUsdFile) {
  const auto path = writeOracle("fci_usd_file.json",
      R"({"power": 0.194, "gas": 4.107, "beef": 30.7192})");
  const auto config = loadConfig(
      {"--fci-currency=JPY", "--fci-usd-rate=0.0066", "--fci-milk=634", "--fci-rice=372"},
      path);

  EXPECT_EQ(0x73, config.present_mask);
  EXPECT_EQ(194u, config.power);
  EXPECT_EQ(411u, config.gas);
  EXPECT_EQ(3072u, config.beef);
  EXPECT_EQ(418u, config.milk);
  EXPECT_EQ(246u, config.rice);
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
