// Daemon-side contract for the file produced by tools/fci-oracle.
//
// MinerConfig::tryLoadOracleJson is a flat "key": number scanner, not a JSON
// parser. That is deliberate — it keeps the daemon dependency-free — but it
// means the oracle's output shape and the daemon's expectations have to be
// pinned together by a test. These cases feed the scanner the exact document
// the oracle writes, including the quoted metadata and the nested provenance
// block, and assert every basket key still lands as an integer number of cents.

#include <fstream>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#include <boost/program_options.hpp>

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

MinerConfig loadConfig(const std::vector<std::string>& args,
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

MinerConfig loadOracle(const std::string& path) {
  return loadConfig({}, path);
}

constexpr uint8_t BEEF_BIT = 1 << 3;

std::string fileWithBothBeefPrices() {
  return writeOracle("fci_beef_pair.json",
                     R"({"beef_ground": 10.0, "beef_sirloin": 20.0})");
}

}  // namespace

TEST(FciOracleJsonTest, ParsesEveryBasketKeyOntoItsVoteGrid) {
  const auto path = writeOracle("fci_all_six.json", R"({
    "power": 0.196,
    "milk": 4.106,
    "bread": 4.0345,
    "beef_ground": 14.9055,
    "beef_sirloin": 30.7192,
    "gas": 4.631,
    "rice": 2.4648
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x3f, config.fciPresentMask);
  EXPECT_EQ(196u, config.fciPower);  // $0.196/kWh → milli-USD, not cents
  EXPECT_EQ(411u, config.fciMilk);   // $4.106/gal → cents
  EXPECT_EQ(403u, config.fciBread);  // $4.0345/kg → cents
  EXPECT_EQ(2281u, config.fciBeef);  // mean of the two, $/kg → cents
  EXPECT_EQ(463u, config.fciGas);    // $4.631/gal → cents
  EXPECT_EQ(246u, config.fciRice);   // $2.4648/kg → cents
}

// The oracle writes quoted metadata and a nested _provenance object alongside
// the numbers. A flat scanner must skip all of it, including provenance keys
// that start with a basket key ("bread_bls_value" must not be read as "bread").
TEST(FciOracleJsonTest, SkipsQuotedMetadataAndNestedProvenance) {
  const auto path = writeOracle("fci_oracle_shape.json", R"({
  "bread": 4.0345,
  "beef_ground": 14.9055,
  "beef_sirloin": 30.7192,
  "gas": 4.6310,
  "milk": 4.1060,
  "power": 0.1960,
  "rice": 2.4648,
  "_latest_period": "2026-09",
  "_source": "BLS Public Data API v2",
  "_notes": {},
  "_provenance": {"bread_bls_period":"2026-09","bread_bls_series":"APU0000702111","bread_bls_value":1.83,"bread_unit":"USD/kg","beef_ground_bls_value":6.761,"beef_sirloin_bls_value":13.934,"headline_cpi_index":336.94,"headline_cpi_series":"CUUR0000SA0","rice_bls_value":1.118,"rice_unit":"USD/kg"}
}
)");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x3f, config.fciPresentMask);
  EXPECT_EQ(403u, config.fciBread);
  EXPECT_EQ(246u, config.fciRice);
  EXPECT_EQ(196u, config.fciPower);
  EXPECT_EQ(2281u, config.fciBeef);
}

TEST(FciOracleJsonTest, LeavesAbsentKeysOutOfTheVote) {
  const auto path = writeOracle("fci_partial.json", R"({
    "power": 0.196,
    "gas": 4.631
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(0x11, config.fciPresentMask);
  EXPECT_EQ(196u, config.fciPower);
  EXPECT_EQ(463u, config.fciGas);
  EXPECT_EQ(0u, config.fciMilk);
  EXPECT_EQ(0u, config.fciRice);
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

  EXPECT_EQ(0x10, config.fciPresentMask);
  EXPECT_EQ(0u, config.fciPower);
  EXPECT_EQ(0u, config.fciMilk);
  EXPECT_EQ(0u, config.fciBread);
  EXPECT_EQ(463u, config.fciGas);
}

TEST(FciOracleJsonTest, RoundsOntoEachVoteGrid) {
  const auto path = writeOracle("fci_rounding.json", R"({
    "power": 0.7886,
    "milk": 3.99,
    "bread": 3.999,
    "beef_ground": 2.004,
    "beef_sirloin": 2.004
  })");
  const auto config = loadOracle(path);

  EXPECT_EQ(789u, config.fciPower);  // milli-USD: 788.6 rounds up
  EXPECT_EQ(399u, config.fciMilk);   // 399 is $3.99
  EXPECT_EQ(400u, config.fciBread);  // 399.9 cents rounds up
  EXPECT_EQ(200u, config.fciBeef);   // 200.4 cents rounds down
}

TEST(FciOracleJsonTest, MissingFileLeavesTheBasketEmpty) {
  MinerConfig config;
  config.fciOraclePath = ::testing::TempDir() + "fci_does_not_exist.json";
  boost::program_options::variables_map options;
  config.init(options);

  EXPECT_EQ(0, config.fciPresentMask);
}

TEST(FciOracleJsonTest, BeefNeedsBothPricesInTheFile) {
  for (const char* body : {R"({"beef_ground": 14.9055, "gas": 4.631})",
                           R"({"beef_sirloin": 30.7192, "gas": 4.631})",
                           R"({"eggs": 2.272, "beef": 22.81, "gas": 4.631})"}) {
    const auto config = loadOracle(writeOracle("fci_beef_half.json", body));
    EXPECT_EQ(0x10, config.fciPresentMask) << body;
    EXPECT_EQ(0u, config.fciBeef) << body;
  }
}

TEST(FciOracleJsonTest, ProvenanceKeysAreNotBeefPrices) {
  const auto config = loadOracle(writeOracle("fci_beef_provenance.json",
      R"({"_provenance": {"beef_ground_bls_value":6.761,"beef_sirloin_bls_value":13.934}})"));
  EXPECT_EQ(0, config.fciPresentMask);
}

TEST(FciOracleJsonTest, FirstDuplicateBeefKeyWins) {
  const auto config = loadOracle(writeOracle("fci_beef_duplicate.json",
      R"({"beef_ground": 10, "beef_sirloin": 20, "beef_ground": 90, "beef_sirloin": 90})"));
  EXPECT_EQ(1500u, config.fciBeef);
}

TEST(FciOracleJsonTest, CommandLineBeefPairIsAveragedAndBeatsTheFile) {
  const auto config = loadConfig(
      {"--fci-beef-ground=14.9055", "--fci-beef-sirloin=30.7192"},
      fileWithBothBeefPrices());
  EXPECT_EQ(BEEF_BIT, config.fciPresentMask);
  EXPECT_EQ(2281u, config.fciBeef);
}

TEST(FciOracleJsonTest, OneCommandLineBeefPriceFallsBackToTheFilePair) {
  for (const char* arg : {"--fci-beef-ground=90", "--fci-beef-sirloin=90"}) {
    const auto config = loadConfig({arg}, fileWithBothBeefPrices());
    EXPECT_EQ(BEEF_BIT, config.fciPresentMask) << arg;
    EXPECT_EQ(1500u, config.fciBeef) << arg;
  }
}

TEST(FciOracleJsonTest, OneBeefPriceAloneNeverVotes) {
  for (const char* arg : {"--fci-beef-ground=90", "--fci-beef-sirloin=90"}) {
    EXPECT_EQ(0, loadConfig({arg}).fciPresentMask) << arg;
  }
}

TEST(FciOracleJsonTest, BeefNeverMixesCommandLineAndFilePrices) {
  const auto groundOnly =
      writeOracle("fci_ground_only.json", R"({"beef_ground": 10})");
  const auto sirloinOnly =
      writeOracle("fci_sirloin_only.json", R"({"beef_sirloin": 20})");
  EXPECT_EQ(0, loadConfig({"--fci-beef-sirloin=20"}, groundOnly).fciPresentMask);
  EXPECT_EQ(0, loadConfig({"--fci-beef-ground=10"}, sirloinOnly).fciPresentMask);
}

TEST(FciOracleJsonTest, UnusableBeefPricesNeverVote) {
  for (const std::string bad : {"0", "-5", "nan", "inf", "1e300"}) {
    EXPECT_EQ(0, loadConfig({"--fci-beef-ground=" + bad,
                             "--fci-beef-sirloin=20"}).fciPresentMask) << bad;
    EXPECT_EQ(0, loadConfig({"--fci-beef-ground=20",
                             "--fci-beef-sirloin=" + bad}).fciPresentMask) << bad;
    const auto path = writeOracle(
        "fci_beef_bad.json",
        "{\"beef_ground\": " + bad + ", \"beef_sirloin\": 20}");
    EXPECT_EQ(0, loadOracle(path).fciPresentMask) << bad;
  }
}

TEST(FciOracleJsonTest, BeefPriceBelowOneCentIsNotUsable) {
  EXPECT_EQ(0, loadConfig({"--fci-beef-ground=0.004",
                           "--fci-beef-sirloin=30.72"}).fciPresentMask);
  const auto config = loadOracle(writeOracle(
      "fci_beef_tiny.json",
      R"({"beef_ground": 0.004, "beef_sirloin": 30.72})"));
  EXPECT_EQ(0, config.fciPresentMask);
}

TEST(FciOracleJsonTest, UnrepresentableFirstBeefKeyGivesWayToALaterOne) {
  for (const char* first : {"1e300", "0.001"}) {
    const auto config = loadOracle(writeOracle(
        "fci_beef_retry.json", std::string("{\"beef_ground\": ") + first +
                                   ", \"beef_ground\": 15, \"beef_sirloin\": 15}"));
    EXPECT_EQ(1500u, config.fciBeef) << first;
  }
}

TEST(FciOracleJsonTest, CurrencyRateAppliesToTheCommandLineNotTheUsdFile) {
  const auto path = writeOracle("fci_usd_file.json",
      R"({"power": 0.194, "gas": 4.107, "beef_ground": 14.9055, "beef_sirloin": 30.7192})");
  const auto config = loadConfig(
      {"--fci-currency=JPY", "--fci-usd-rate=0.0066", "--fci-milk=634", "--fci-rice=372"},
      path);

  EXPECT_EQ(0x3b, config.fciPresentMask);
  EXPECT_EQ(194u, config.fciPower);
  EXPECT_EQ(411u, config.fciGas);
  EXPECT_EQ(2281u, config.fciBeef);
  EXPECT_EQ(418u, config.fciMilk);
  EXPECT_EQ(246u, config.fciRice);
}
