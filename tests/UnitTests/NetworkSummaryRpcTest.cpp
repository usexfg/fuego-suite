// /get_network_summary and JSON-RPC get_network_summary return status, height, and the
// heat, amm, treasury and price groups, each equal to the standalone endpoint's response.
// Driven through RpcServer::processRequest on a real testnet core.

#include <filesystem>
#include <memory>
#include <string>

#include "gtest/gtest.h"

#include "Common/JsonValue.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CoreConfig.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/Miner.h"
#include "CryptoNoteProtocol/CryptoNoteProtocolHandler.h"
#include "HTTP/HttpRequest.h"
#include "HTTP/HttpResponse.h"
#include "Logging/LoggerGroup.h"
#include "P2p/NetNode.h"
#include "Rpc/RpcServer.h"
#include "System/Dispatcher.h"
#include "../UniqueScratchDirectory.h"

using namespace CryptoNote;

namespace {

class SynchronizedProtocolHandler : public CryptoNoteProtocolHandler {
public:
  using CryptoNoteProtocolHandler::CryptoNoteProtocolHandler;
  bool isSynchronized() const override { return true; }
};

class NetworkSummaryRpcFixture : public ::testing::Test {
protected:
  NetworkSummaryRpcFixture() : currency(CurrencyBuilder(log).testnet(true).currency()) {}

  Logging::LoggerGroup log;
  Currency currency;
  System::Dispatcher dispatcher;
  std::unique_ptr<core> daemonCore;
  std::unique_ptr<SynchronizedProtocolHandler> protocol;
  std::unique_ptr<NodeServer> p2p;
  std::unique_ptr<RpcServer> rpc;
  std::filesystem::path dataDir;

  void SetUp() override {
    dataDir = uniqueScratchDirectory("fuego_network_summary_");
    std::filesystem::remove_all(dataDir);
    std::filesystem::create_directories(dataDir);

    daemonCore.reset(new core(currency, nullptr, log, false, false));
    protocol.reset(new SynchronizedProtocolHandler(currency, dispatcher, *daemonCore, nullptr, log));
    p2p.reset(new NodeServer(dispatcher, *protocol, log));
    rpc.reset(new RpcServer(dispatcher, log, *daemonCore, *p2p, *protocol));

    CoreConfig coreConfig;
    coreConfig.configFolder = dataDir.string();
    MinerConfig minerConfig;
    ASSERT_TRUE(daemonCore->init(coreConfig, minerConfig, false));
  }

  void TearDown() override {
    if (daemonCore) {
      daemonCore->deinit();
    }
    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);
  }

  Common::JsonValue post(const std::string& url, const std::string& body) {
    HttpRequest request;
    request.setUrl(url);
    request.setBody(body);
    HttpResponse response;
    static_cast<HttpServer&>(*rpc).processRequest(request, response);
    return Common::JsonValue::fromString(response.getBody());
  }

  Common::JsonValue summaryOverHttp() { return post("/get_network_summary", "{}"); }

  Common::JsonValue summaryOverJsonRpc() {
    const Common::JsonValue reply =
        post("/json_rpc", "{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\"get_network_summary\",\"params\":{}}");
    EXPECT_TRUE(reply.contains("result")) << reply;
    return reply("result");
  }

  void expectGroupsMatchStandaloneEndpoints(const Common::JsonValue& summary) {
    ASSERT_TRUE(summary.contains("status")) << summary;
    EXPECT_EQ("OK", summary("status").getString());
    EXPECT_EQ(daemonCore->get_current_blockchain_height(), summary("height").getInteger());
    EXPECT_FALSE(summary("note").getString().empty());

    const std::pair<const char*, const char*> groups[] = {
        {"heat", "/heat_metrics"},
        {"amm", "/amm_pool_info"},
        {"treasury", "/get_treasury_info"},
        {"price", "/get_fuego_price"}};
    for (const auto& group : groups) {
      ASSERT_TRUE(summary.contains(group.first)) << group.first;
      const Common::JsonValue standalone = post(group.second, "{}");
      EXPECT_EQ("OK", standalone("status").getString()) << group.second;
      EXPECT_EQ(standalone.toString(), summary(group.first).toString()) << group.first;
    }
  }
};

TEST_F(NetworkSummaryRpcFixture, HttpRouteGroupsEqualStandaloneEndpoints) {
  expectGroupsMatchStandaloneEndpoints(summaryOverHttp());
}

TEST_F(NetworkSummaryRpcFixture, JsonRpcMethodGroupsEqualStandaloneEndpoints) {
  expectGroupsMatchStandaloneEndpoints(summaryOverJsonRpc());
}

TEST_F(NetworkSummaryRpcFixture, PriceGroupCarriesLaunchHearthstone) {
  EXPECT_EQ("1.5800", summaryOverHttp()("price")("hearthstone").getString());
}

TEST_F(NetworkSummaryRpcFixture, SummaryDoesNotChangeCoreHeight) {
  const uint32_t before = daemonCore->get_current_blockchain_height();
  summaryOverHttp();
  summaryOverJsonRpc();
  EXPECT_EQ(before, daemonCore->get_current_blockchain_height());
}

}  // namespace
