// Copyright (c) 2017-2026 Fuego Developers

// FuegoRpcClient::httpPost against scripted local servers: bounded Content-Length parsing, a
// body cap, a total wall-clock deadline, truncated bodies as errors, and the swap-control
// token sent to the node only.

#include "../FuegoRpcClient.h"
#include "../FuegoRpcWire.h"
#include "../SwapDaemon.h"
#include "Common/StringTools.h"
#include "Common/WinCompat.h"
#include "Logging/ConsoleLogger.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Rpc/CoreRpcServerCommandsDefinitions.h"
#include "Serialization/SerializationTools.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const std::string& what) {
  ++g_checks;
  if (!cond) { ++g_failures; std::printf("FAIL  %s\n", what.c_str()); }
}

namespace {

#ifdef MSG_NOSIGNAL
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
constexpr int SEND_FLAGS = 0;
#endif

struct ScriptedServer {
  int listener = -1;
  uint16_t port = 0;
  std::string request;
  std::thread worker;

  explicit ScriptedServer(std::function<void(int)> reply) {
    listener = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    ::listen(listener, 1);
    socklen_t length = sizeof(address);
    ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
    port = ntohs(address.sin_port);
    worker = std::thread([this, reply]() {
      fd_set waiting;
      FD_ZERO(&waiting);
      FD_SET(listener, &waiting);
      timeval limit{5, 0};
      if (::select(listener + 1, &waiting, nullptr, nullptr, &limit) != 1) return;
      const int connection = static_cast<int>(::accept(listener, nullptr, nullptr));
      if (connection < 0) return;
      char buffer[2048];
      while (request.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(connection, buffer, sizeof(buffer), 0);
        if (n <= 0) break;
        request.append(buffer, static_cast<size_t>(n));
      }
      const size_t bodyStart = request.find("\r\n\r\n") + 4;
      uint64_t bodySize = 0;
      FuegoRpcWire::parseContentLength(request.substr(0, bodyStart), 1 << 20, bodySize);
      while (request.size() < bodyStart + bodySize) {
        const ssize_t n = ::recv(connection, buffer, sizeof(buffer), 0);
        if (n <= 0) break;
        request.append(buffer, static_cast<size_t>(n));
      }
      reply(connection);
      close(connection);
    });
  }

  ~ScriptedServer() {
    if (worker.joinable()) worker.join();
    close(listener);
  }
};

void sendAll(int connection, const std::string& data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(connection, data.data() + sent, data.size() - sent, SEND_FLAGS);
    if (n <= 0) return;
    sent += static_cast<size_t>(n);
  }
}

std::string okHeight() { return "{\"height\":5,\"status\":\"OK\"}"; }

std::string response(const std::string& headerLine, const std::string& body) {
  return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" + headerLine + "\r\n\r\n" + body;
}

bool heightFrom(const std::function<void(int)>& reply, double* seconds = nullptr,
                uint64_t maxBody = 0, uint64_t deadlineMs = 0) {
  ScriptedServer server(reply);
  FuegoRpcClient client("127.0.0.1", server.port);
  if (maxBody || deadlineMs) client.setResponseLimits(maxBody ? maxBody : 1 << 20, deadlineMs ? deadlineMs : 5000);
  uint32_t height = 0;
  const auto start = std::chrono::steady_clock::now();
  const bool ok = client.getHeight(height);
  if (seconds) *seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return ok && height == 5;
}

std::string jsonResponse(const std::string& body) {
  return response("Content-Length: " + std::to_string(body.size()), body);
}

CryptoNote::Transaction transactionWithMixedOutputs() {
  CryptoNote::Transaction tx;
  tx.version = 1;
  tx.unlockTime = 77;
  CryptoNote::BaseInput input;
  input.blockIndex = 9;
  tx.inputs.push_back(input);
  CryptoNote::TransactionOutput multisignature;
  multisignature.amount = 5;
  multisignature.target = CryptoNote::MultisignatureOutput();
  tx.outputs.push_back(multisignature);
  CryptoNote::KeyOutput key;
  Crypto::SecretKey unusedSecret;
  Crypto::generate_keys(key.key, unusedSecret);
  CryptoNote::TransactionOutput keyOutput;
  keyOutput.amount = 10000;
  keyOutput.target = key;
  tx.outputs.push_back(keyOutput);
  return tx;
}

NodeLookup lookupAnsweredWith(const CryptoNote::Transaction& answered, const std::string& askedHash, TransactionLookup& found) {
  const std::string body = "{\"txs_as_hex\":[\"" + Common::toHex(CryptoNote::toBinaryArray(answered)) + "\"],\"missed_tx\":[],\"status\":\"OK\"}";
  ScriptedServer node([&](int c) { sendAll(c, jsonResponse(body)); });
  FuegoRpcClient client("127.0.0.1", node.port);
  return client.lookupTransaction(askedHash, found);
}

void checkTransactionLookup() {
  const CryptoNote::Transaction tx = transactionWithMixedOutputs();
  const std::string hash = Common::podToHex(CryptoNote::getObjectHash(tx));
  TransactionLookup found;
  check(lookupAnsweredWith(tx, hash, found) == NodeLookup::Found, "a transaction is found");
  check(found.unlockTime == 77, "its unlock time is reported");
  check(found.outputs.size() == 1 && found.outputs[0].outputIndex == 1 && found.outputs[0].amount == 10000,
        "outputIndex is the position in the transaction, past an output of another kind");
  CryptoNote::Transaction other = tx;
  other.unlockTime = 0;
  check(lookupAnsweredWith(other, hash, found) == NodeLookup::Error, "a transaction that does not have the asked hash is an error");
}

void checkOnlyOutgoingTransfersAreListed() {
  const auto entry = [](char digit, bool outgoing) {
    return "{\"transactionHash\":\"" + std::string(64, digit) + "\",\"blockIndex\":41,\"unlockTime\":0,\"output\":" +
           (outgoing ? "true" : "false") + "}";
  };
  const std::string reply = "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"transfers\":[" + entry('a', false) + "," +
                            entry('b', true) + "]}}";
  std::vector<FuegoRpcWire::WalletTransferRef> refs;
  check(FuegoRpcWire::parseConfirmedOutgoingTransfers(reply, refs) && refs.size() == 1 &&
            refs[0].txHashHex == std::string(64, 'b'),
        "an incoming transfer is not listed as sent by this wallet");
}

void checkDaemonAsksItsConfiguredWallet() {
  const std::string balance = "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"available_balance\":900}}";
  ScriptedServer wallet([&](int c) { sendAll(c, jsonResponse(balance)); });
  const std::filesystem::path dir = std::filesystem::temp_directory_path() /
      ("xfg-swap-wallet-config-" + std::to_string(wallet.port));
  bool funded = false;
  {
    Logging::ConsoleLogger logger(Logging::ERROR);
    ChainClientConfig config;
    config.xfgWalletRpcHost = "127.0.0.1";
    config.xfgWalletRpcPort = wallet.port;
    config.xfgWalletRpcUser = "maker";
    config.xfgWalletRpcPass = "secret";
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger, config);
    funded = daemon.getFundingReadiness(800, true).funded;
  }
  std::filesystem::remove_all(dir);
  check(funded, "a new daemon reads the balance of the wallet it is configured with");
  check(wallet.request.find("Authorization: Basic bWFrZXI6c2VjcmV0") != std::string::npos,
        "with the configured wallet credentials");
}

void checkGlobalIndexes() {
  CryptoNote::COMMAND_RPC_GET_TX_GLOBAL_OUTPUTS_INDEXES::response reply;
  reply.o_indexes = {4, 900, 17};
  const std::string hash(64, 'a');
  for (const std::string& status : {std::string("OK"), std::string("Failed")}) {
    reply.status = status;
    const std::string body = CryptoNote::storeToBinaryKeyValue(reply);
    ScriptedServer node([&](int c) { sendAll(c, jsonResponse(body)); });
    FuegoRpcClient client("127.0.0.1", node.port);
    std::vector<uint64_t> indexes;
    const bool ok = client.getTransactionGlobalIndexes(hash, indexes);
    if (status == "OK") check(ok && indexes == reply.o_indexes, "global indexes come back in output order");
    else check(!ok && indexes.empty(), "a failed global index query reports failure");
  }
}

}

int main() {
#ifdef _WIN32
  WSADATA socketLibrary;
  WSAStartup(MAKEWORD(2, 2), &socketLibrary);
#endif
  using FuegoRpcWire::ContentLength;
  using FuegoRpcWire::parseContentLength;
  uint64_t value = 0;
  const uint64_t cap = 1000;
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 12", cap, value) == ContentLength::VALID && value == 12,
        "Content-Length parses");
  check(parseContentLength("HTTP/1.1 200 OK\r\ncOnTeNt-LeNgTh:\t 7 ", cap, value) == ContentLength::VALID && value == 7,
        "the header name matches in any case, with tabs and spaces around the value");
  check(parseContentLength("HTTP/1.1 200 OK\r\nX: 1", cap, value) == ContentLength::ABSENT, "no header is absent");
  check(parseContentLength("HTTP/1.1 200 OK\r\nX-Content-Length: 5", cap, value) == ContentLength::ABSENT,
        "a longer header name that ends in Content-Length is not Content-Length");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 1001", cap, value) == ContentLength::INVALID,
        "a length above the cap is refused");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999", cap, value) == ContentLength::INVALID,
        "a length that overflows 64 bits is refused");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551616", UINT64_MAX, value) == ContentLength::INVALID,
        "2^64 is refused even with no cap");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: -5", cap, value) == ContentLength::INVALID, "a negative length is refused");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 12abc", cap, value) == ContentLength::INVALID, "trailing garbage is refused");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: ", cap, value) == ContentLength::INVALID, "an empty value is refused");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6", cap, value) == ContentLength::INVALID,
        "two different lengths are refused");
  check(parseContentLength("HTTP/1.1 200 OK\r\nContent-Length: 5\r\ncontent-length: 5", cap, value) == ContentLength::VALID,
        "the same length twice is accepted");

  const std::string body = okHeight();
  check(heightFrom([&](int c) { sendAll(c, response("Content-Length: " + std::to_string(body.size()), body)); }),
        "an honest reply is read");
  check(heightFrom([&](int c) { sendAll(c, response("content-LENGTH: " + std::to_string(body.size()), body)); }),
        "a mixed-case Content-Length is honoured");

  double seconds = 0;
  check(!heightFrom([&](int c) { sendAll(c, response("Content-Length: 99999999999999999999999", body)); }, &seconds) && seconds < 3,
        "a Content-Length that overflows is an error, not a wait");
  const std::string paddedValidBody = okHeight() + std::string((1 << 20) + 1, ' ');
  check(!heightFrom([&](int c) { sendAll(c, response("Content-Length: " + std::to_string(paddedValidBody.size()), paddedValidBody)); },
                    &seconds, 1 << 20, 5000) &&
            seconds < 3,
        "a Content-Length above the body cap is refused before the body is read");
  check(!heightFrom([&](int c) { sendAll(c, response("Content-Length: " + std::to_string(body.size() + 40), body)); }, &seconds) &&
            seconds < 3,
        "a body shorter than its Content-Length is an error, not a silent return");

  check(!heightFrom(
            [&](int c) {
              sendAll(c, response("Content-Length: 4000", ""));
              for (int i = 0; i < 40; ++i) {
                sendAll(c, "x");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
              }
            },
            &seconds, 1 << 20, 600) &&
            seconds < 2.5,
        "a server that dribbles one byte per 100 ms is cut off by the total deadline");

  check(!heightFrom(
            [&](int c) {
              sendAll(c, response("", std::string(5000, 'x')));
              std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            },
            &seconds, 1024, 5000) &&
            seconds < 1.4,
        "a reply with no Content-Length that streams past the body cap is cut off");

  {
    ScriptedServer node([&](int c) { sendAll(c, response("Content-Length: " + std::to_string(body.size()), body)); });
    FuegoRpcClient client("127.0.0.1", node.port);
    client.setSwapControlToken("node-token");
    uint32_t height = 0;
    check(client.getHeight(height), "token fixture: node call succeeds");
    check(node.request.find("X-Swap-Token: node-token") != std::string::npos, "the node request carries the swap-control token");
  }
  {
    const std::string walletBody = "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"transfers\":[]}}";
    ScriptedServer wallet([&](int c) { sendAll(c, response("Content-Length: " + std::to_string(walletBody.size()), walletBody)); });
    FuegoRpcClient client("127.0.0.1", 1);
    client.setSwapControlToken("node-token");
    client.setWalletRpc("127.0.0.1", wallet.port);
    client.setWalletAuth("maker", "secret");
    std::vector<FuegoRpcWire::WalletTransferRef> refs;
    check(client.getConfirmedOutgoingTransfers(refs), "token fixture: wallet call succeeds");
    check(wallet.request.find("X-Swap-Token") == std::string::npos, "the wallet request never carries the swap-control token");
    check(wallet.request.find("Authorization: Basic") != std::string::npos, "the wallet request still carries its basic credentials");
  }

  {
    const std::string balanceBody = "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"available_balance\":700,\"locked_amount\":5}}";
    ScriptedServer wallet([&](int c) {
      sendAll(c, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(balanceBody.size()) + "\r\n\r\n");
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      sendAll(c, balanceBody);
    });
    FuegoRpcClient client("127.0.0.1", 1);
    client.setWalletRpc("127.0.0.1", wallet.port);
    client.setWalletAuth("maker", "secret");
    uint64_t balance = 0;
    check(client.getSpendableBalance(balance) && balance == 700,
          "the balance comes from the wallet, and a body sent after its headers is read whole");
    check(wallet.request.find("\"method\":\"getbalance\"") != std::string::npos,
          "the wallet is asked with getbalance");
  }
  {
    const std::string addressBody = "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"address\":\"fireTest\",\"status\":\"OK\"}}";
    ScriptedServer wallet([&](int c) { sendAll(c, response("Content-Length: " + std::to_string(addressBody.size()), addressBody)); });
    FuegoRpcClient client("127.0.0.1", 1);
    client.setWalletRpc("127.0.0.1", wallet.port);
    std::string address;
    check(client.getWalletAddress(address) && address == "fireTest", "the wallet address is read from get_address");
  }

  checkTransactionLookup();
  checkGlobalIndexes();
  checkOnlyOutgoingTransfersAreListed();
  checkDaemonAsksItsConfiguredWallet();

  // ---- status line and transfer encoding
  {
    using FuegoRpcWire::parseHttpStatus;
    using FuegoRpcWire::usesChunkedTransferEncoding;
    check(parseHttpStatus("HTTP/1.1 200 OK\r\nA: b") == 200, "status 200 is parsed");
    check(parseHttpStatus("HTTP/1.0 204 No Content") == 204, "status 204 is parsed from a bare status line");
    check(parseHttpStatus("HTTP/1.1 500 Internal Server Error\r\nA: b") == 500, "status 500 is parsed");
    check(parseHttpStatus("garbage") == 0 && parseHttpStatus("HTTP/1.1 2x0 OK") == 0 && parseHttpStatus("HTTP/1.1 99 X") == 0,
          "a malformed status line yields 0");
    check(usesChunkedTransferEncoding("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked"), "chunked is detected");
    check(usesChunkedTransferEncoding("HTTP/1.1 200 OK\r\ntransfer-encoding:  Chunked "), "chunked is detected case-insensitively");
    check(!usesChunkedTransferEncoding("HTTP/1.1 200 OK\r\nContent-Length: 5"), "no encoding header is not chunked");
  }
  for (const int status : {301, 400, 401, 404, 500, 503}) {
    check(!heightFrom([&](int c) {
            sendAll(c, "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
          }),
          "a " + std::to_string(status) + " reply with a parseable body is an error");
  }
  check(heightFrom([&](int c) {
          sendAll(c, "HTTP/1.1 201 Created\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        }),
        "a 201 reply is accepted");
  check(!heightFrom([&](int c) {
          const std::string chunked = std::to_string(body.size()) + "\r\n" + body + "\r\n0\r\n\r\n";
          sendAll(c, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + chunked);
        }),
        "a chunked reply is refused, not parsed with its chunk framing inside the JSON");
  check(!heightFrom([&](int c) {
          sendAll(c, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        }),
        "a reply naming both chunked encoding and a length is refused: the two framings disagree");

  // ---- connect and name resolution sit inside the total deadline
#ifdef __linux__
  {
    const int listener = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    ::listen(listener, 0);
    socklen_t length = sizeof(address);
    ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
    std::vector<int> fillers;
    for (int i = 0; i < 8; ++i) {
      const int filler = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
      ::connect(filler, reinterpret_cast<sockaddr*>(&address), sizeof(address));
      fillers.push_back(filler);
    }
    FuegoRpcClient client("127.0.0.1", ntohs(address.sin_port));
    client.setResponseLimits(1 << 20, 500);
    uint32_t height = 0;
    const auto start = std::chrono::steady_clock::now();
    const bool ok = client.getHeight(height);
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    check(!ok && elapsed < 2.0, "a connect that cannot complete is cut off by the total deadline");
    for (const int filler : fillers) close(filler);
    close(listener);
  }
#endif
  {
    using FuegoRpcWire::resolveIpv4Within;
    const auto neverAnswers = [](const std::string&) { std::this_thread::sleep_for(std::chrono::seconds(3)); return std::string("10.0.0.1"); };
    const auto start = std::chrono::steady_clock::now();
    const std::string slow = resolveIpv4Within("slow.example", 300, neverAnswers);
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    check(slow.empty() && elapsed < 1.5, "a name lookup that outlasts the deadline is abandoned");
    check(resolveIpv4Within("fast.example", 2000, [](const std::string&) { return std::string("10.1.2.3"); }) == "10.1.2.3",
          "a lookup inside the deadline returns its address");
    check(resolveIpv4Within("127.0.0.1", 1, [](const std::string&) { return std::string("bad"); }) == "127.0.0.1",
          "a numeric address needs no lookup");
  }

  std::printf("test_http_post: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
