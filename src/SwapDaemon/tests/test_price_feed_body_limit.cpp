// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even
// the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#include <HTTP/httplib.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "SwapDaemon/CoinGeckoFeed.h"
#include "SwapDaemon/DefiLlamaFeed.h"
#include "SwapDaemon/PythFeed.h"

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("FAIL: %s\n", what.c_str());
  }
}

static const size_t kLimit = 4096;
static const std::string kTooLarge = "response exceeds maxResponseBytes";

// Answers every request with the current body. An endless answer sends the body
// as one chunk and then neither ends the response nor closes the connection.
class PriceServer {
public:
  PriceServer() {
    m_server.set_pre_routing_handler([this](const httplib::Request&, httplib::Response& response) {
      if (!endless) {
        response.set_content(body, "application/json");
        return httplib::Server::HandlerResponse::Handled;
      }
      response.set_chunked_content_provider(
          "application/json", [sent = body](size_t offset, httplib::DataSink& sink) {
            if (offset == 0) return sink.write(sent.data(), sent.size());
            std::this_thread::sleep_for(std::chrono::seconds(3));
            return false;
          });
      return httplib::Server::HandlerResponse::Handled;
    });
    const int port = m_server.bind_to_any_port("127.0.0.1");
    url = "http://127.0.0.1:" + std::to_string(port);
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    m_server.wait_until_ready();
  }
  ~PriceServer() {
    m_server.stop();
    m_thread.join();
  }

  std::string url;
  std::string body;
  bool endless = false;

private:
  httplib::Server m_server;
  std::thread m_thread;
};

static std::string padded(std::string json, size_t size) {
  json.resize(size, ' ');
  return json;
}

static void checkFeed(PriceServer& server, PriceFeed& feed, const std::string& emptyAnswer) {
  PricePolicy policy;
  policy.maxResponseBytes = kLimit;
  policy.readTimeoutSec = 2;
  const std::string name = feed.name();

  server.endless = false;
  server.body = padded(emptyAnswer, kLimit);
  const FeedResult atLimit = feed.fetch(policy);
  check(atLimit.transportOk, name + " reads a body at the limit: " + atLimit.transportReason);

  server.body = padded(emptyAnswer, kLimit + 1);
  const FeedResult over = feed.fetch(policy);
  check(!over.transportOk && over.transportReason == kTooLarge,
        name + " refuses one byte more: " + over.transportReason);

  server.endless = true;
  const FeedResult unfinished = feed.fetch(policy);
  check(!unfinished.transportOk && unfinished.transportReason == kTooLarge,
        name + " stops while an oversized body is still arriving: " + unfinished.transportReason);
}

int main() {
  PriceServer server;

  CoinGeckoFeed coinGecko;
  coinGecko.setBaseUrl(server.url);
  checkFeed(server, coinGecko, "{}");

  DefiLlamaFeed defiLlama;
  defiLlama.setBaseUrl(server.url);
  checkFeed(server, defiLlama, R"({"coins":{}})");

  PythFeed pyth;
  pyth.setRpcUrl(server.url);
  pyth.setContract("0x" + std::string(40, '1'));
  checkFeed(server, pyth, "[]");

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
