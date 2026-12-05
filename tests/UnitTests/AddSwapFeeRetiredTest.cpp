// Copyright (c) 2026 Fuego Developers
//
// /addswapfee is retired: swap protocol fees are derived from the blocks'
// escrow spends, so an authenticated RPC call must leave consensus state alone.

#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteProtocol/CryptoNoteProtocolHandler.h"
#include "HTTP/HttpRequest.h"
#include "HTTP/HttpResponse.h"
#include "Logging/LoggerGroup.h"
#include "P2p/NetNode.h"
#include "Rpc/RpcServer.h"
#include "System/Dispatcher.h"

#include <cstdio>
#include <string>

namespace CryptoNote {
class RpcServerTestAccess {
public:
  static void process(RpcServer& server, const HttpRequest& request, HttpResponse& response) {
    server.processRequest(request, response);
  }
};
}  // namespace CryptoNote

using namespace CryptoNote;

static int testsRun = 0;
static int testsPassed = 0;

#define TEST(condition) do { \
  testsRun++; \
  if (!(condition)) { \
    fprintf(stderr, "FAIL: %s (%s:%d)\n", #condition, __FILE__, __LINE__); \
  } else { \
    testsPassed++; \
  } \
} while (0)

namespace {

const char* const SWAP_TOKEN = "swap-control-token";

struct RpcFixture {
  Logging::LoggerGroup log;
  Currency currency = CurrencyBuilder(log).testnet(true).currency();
  core node{currency, nullptr, log, false, false};
  System::Dispatcher dispatcher;
  CryptoNoteProtocolHandler protocol{currency, dispatcher, node, nullptr, log};
  NodeServer p2p{dispatcher, protocol, log};
  RpcServer rpc{dispatcher, log, node, p2p, protocol};

  RpcFixture() { rpc.setSwapControlToken(SWAP_TOKEN); }

  HttpResponse post(const std::string& url, const std::string& body, bool authorized) {
    HttpRequest request;
    request.setUrl(url);
    request.setBody(body);
    if (authorized) request.addHeader("x-swap-token", SWAP_TOKEN);
    HttpResponse response;
    RpcServerTestAccess::process(rpc, request, response);
    return response;
  }

  uint64_t epochSwapFees() { return node.get_blockchain_storage().getCurrentEpochSwapFees(); }
};

void testAuthorizedCallChangesNoState() {
  RpcFixture f;
  TEST(f.epochSwapFees() == 0);
  const HttpResponse response = f.post("/addswapfee", "{\"amount\": 5000000}", true);
  TEST(response.getBody().find("retired") != std::string::npos);
  TEST(f.epochSwapFees() == 0);
}

void testUnauthorizedCallStillRefused() {
  RpcFixture f;
  const HttpResponse response = f.post("/addswapfee", "{\"amount\": 5000000}", false);
  TEST(response.getBody().find("Unauthorized") != std::string::npos);
  TEST(f.epochSwapFees() == 0);
}

void testAuditEndpointsExposeTheWithheldSwapFee() {
  RpcFixture f;
  const HttpResponse audit = f.post("/get_public_audit", "{}", false);
  TEST(audit.getBody().find("\"swap_fee_xfg_pending\":\"0\"") != std::string::npos);
  const HttpResponse metrics = f.post("/heat_metrics", "{}", false);
  TEST(metrics.getBody().find("\"swap_fee_xfg_pending\":0") != std::string::npos);
}

}  // namespace

int main() {
  testAuthorizedCallChangesNoState();
  testUnauthorizedCallStillRefused();
  testAuditEndpointsExposeTheWithheldSwapFee();
  fprintf(stderr, "=== Add-swap-fee retired ===\nPassed: %d / %d\n", testsPassed, testsRun);
  return testsPassed == testsRun ? 0 : 1;
}
