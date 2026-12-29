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

#include <boost/asio.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

#include "Logging/ConsoleLogger.h"
#include "SwapDaemon/RpcServer.h"
#include "SwapDaemon/SwapDaemon.h"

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

static const std::string kToken(64, 'a');

static uint16_t unusedLoopbackPort() {
  boost::asio::io_context io;
  boost::asio::ip::tcp::acceptor acceptor(
      io, {boost::asio::ip::make_address("127.0.0.1"), 0});
  return acceptor.local_endpoint().port();
}

// Status of the answer to bytes no HTTP client library would send, 0 for none.
static int rawStatus(uint16_t port, const std::string& request) {
  boost::asio::io_context io;
  boost::asio::ip::tcp::socket socket(io);
  boost::system::error_code error;
  socket.connect({boost::asio::ip::make_address("127.0.0.1"), port}, error);
  if (error) return 0;
  boost::asio::write(socket, boost::asio::buffer(request), error);
  std::string statusLine;
  boost::asio::read_until(socket, boost::asio::dynamic_buffer(statusLine), "\r\n", error);
  return statusLine.compare(0, 9, "HTTP/1.1 ") == 0 ? std::stoi(statusLine.substr(9)) : 0;
}

static std::string listSwapsBodyOfSize(size_t size) {
  std::string body = R"({"jsonrpc":"2.0","id":7,"method":"list_swaps","params":{}})";
  body.resize(size, ' ');
  return body;
}

static httplib::Headers tokenHeaders(const std::string& token = kToken) {
  return {{"X-Swap-Token", token}};
}

static httplib::Result postListSwaps(uint16_t port, const httplib::Headers& headers,
                                     size_t size = 128) {
  httplib::Client client("127.0.0.1", port);
  return client.Post("/", headers, listSwapsBodyOfSize(size), "application/json");
}

static bool reachedDispatch(const httplib::Result& result) {
  return result && result->status == 200 &&
         result->body.find("\"swaps\"") != std::string::npos;
}

static void checkBodyLimit(uint16_t port) {
  check(reachedDispatch(postListSwaps(port, tokenHeaders(), RpcServer::MAX_REQUEST_BYTES)),
        "a body of exactly the limit reaches the handler");

  const auto over = postListSwaps(port, tokenHeaders(), RpcServer::MAX_REQUEST_BYTES + 1);
  check(over && over->status == 413 && over->body.empty(), "one byte more gets 413");

  const auto anonymous = postListSwaps(port, {}, RpcServer::MAX_REQUEST_BYTES + 1);
  check(anonymous && anonymous->status == 413,
        "an oversized body without a token is refused before the handler asks for one");

  httplib::Client client("127.0.0.1", port);
  const auto chunked = client.Post(
      "/", tokenHeaders(),
      [](size_t, httplib::DataSink& sink) {
        const std::string body = listSwapsBodyOfSize(RpcServer::MAX_REQUEST_BYTES + 1);
        sink.write(body.data(), body.size());
        sink.done();
        return true;
      },
      "application/json");
  check(!chunked || chunked->status == 413, "an oversized chunked body is refused");
}

static void checkFraming(uint16_t port) {
  const std::string host = "Host: 127.0.0.1\r\n";
  const std::string token = "X-Swap-Token: " + kToken + "\r\n";
  check(rawStatus(port, "GET /health HTTP/1.1\r\n" + host + "\r\n") == 200,
        "a raw request with a Host header is answered");
  check(rawStatus(port, "GET /health HTTP/1.1\r\n\r\n") == 400, "no Host header gets 400");
  check(rawStatus(port, "POST / HTTP/1.1\r\n" + host + token +
                            "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n"
                            "0\r\n\r\n") == 400,
        "Content-Length with Transfer-Encoding gets 400");
}

static void checkAccessControl(uint16_t port) {
  const auto wrong = postListSwaps(port, tokenHeaders(std::string(64, 'b')));
  check(wrong && wrong->status == 401, "a wrong token gets 401");

  for (const std::string& almostRight : {kToken.substr(1), kToken + 'a', std::string(63, 'a') + 'b'}) {
    const auto answer = postListSwaps(port, tokenHeaders(almostRight));
    check(answer && answer->status == 401, "a token of " + std::to_string(almostRight.size()) +
                                             " characters close to the right one gets 401");
  }
  check(reachedDispatch(postListSwaps(port, {{"Authorization", "Bearer " + kToken}})),
        "the token as a bearer token is accepted");

  httplib::Headers foreign = tokenHeaders();
  foreign.emplace("Origin", "http://example.com");
  const auto refused = postListSwaps(port, foreign);
  check(refused && refused->status == 403, "a foreign Origin gets 403");

  const std::string origin = "http://localhost:3000";
  httplib::Client client("127.0.0.1", port);
  const auto preflight = client.Options("/", httplib::Headers{{"Origin", origin}});
  check(preflight && preflight->status == 204 &&
            preflight->get_header_value("Access-Control-Allow-Origin") == origin &&
            preflight->get_header_value("Access-Control-Allow-Methods") == "POST, OPTIONS" &&
            preflight->get_header_value("Access-Control-Allow-Headers") ==
                "Content-Type, X-Swap-Token, Authorization",
        "OPTIONS from a loopback Origin gets 204 with its CORS headers");
}

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-rpc-http-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::ERROR);
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger, "testnet", "testnet");
    const uint16_t port = unusedLoopbackPort();
    RpcServer server(daemon, logger, kToken);
    check(server.start(port), "the server starts");

    checkBodyLimit(port);
    checkFraming(port);
    checkAccessControl(port);

    RpcServer second(daemon, logger, kToken);
    check(!second.start(port), "a second server on the same port fails to start");
    second.stop();
    check(reachedDispatch(postListSwaps(port, tokenHeaders())), "and the first one keeps answering");

    server.stop();
    check(server.start(port), "stop then start on the same port works at once");
    check(reachedDispatch(postListSwaps(port, tokenHeaders())), "and the restarted server answers");
    server.stop();
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
