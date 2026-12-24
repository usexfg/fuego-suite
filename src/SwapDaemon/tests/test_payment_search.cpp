#include <HTTP/httplib.h>

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Common/JsonValue.h"
#include "SwapDaemon/FuegoRpcClient.h"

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

static std::string hashOf(uint64_t height, char fork) {
  std::string text = std::to_string(height);
  return std::string(64 - text.size(), fork) + text;
}

class PagedNode {
public:
  PagedNode() {
    m_server.Post("/find_swap_payment", [this](const httplib::Request& request, httplib::Response& response) {
      const Common::JsonValue call = Common::JsonValue::fromString(request.body);
      const uint64_t from = call("from_height").getInteger();
      std::lock_guard<std::mutex> guard(mutex);
      asked.push_back(from);
      if (served >= budget) {
        ++refused;
        response.set_content("{\"status\":\"Rate limit exceeded\"}", "application/json");
        return;
      }
      ++served;
      const uint64_t next = from + 100 >= 300 ? 301 : from + 100;
      std::string payments;
      if (from <= 50 && 50 < next)
        payments = "{\"in_pool\":false,\"tx_hash\":\"" + std::string(64, 'a') +
                   "\",\"block_height\":50,\"block_hash\":\"" + hashOf(50, fork) +
                   "\",\"confirmations\":251,\"block_major_version\":11,\"unlock_time\":0,\"outputs\":[],\"has_fee\":false}";
      response.set_content("{\"status\":\"OK\",\"payments\":[" + payments + "],\"next_height\":" +
                               std::to_string(next) + ",\"top_height\":300,\"previous_hash\":\"" +
                               (from ? hashOf(from - 1, fork) : std::string()) + "\",\"last_hash\":\"" +
                               hashOf(next - 1, fork) + "\"}",
                           "application/json");
    });
    port = static_cast<uint16_t>(m_server.bind_to_any_port("127.0.0.1"));
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    while (!m_server.is_running()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ~PagedNode() {
    m_server.stop();
    if (m_thread.joinable()) m_thread.join();
  }

  uint16_t port = 0;
  std::mutex mutex;
  std::vector<uint64_t> asked;
  unsigned served = 0;
  unsigned budget = 0;
  unsigned refused = 0;
  char fork = '1';

  void allow(unsigned pages) {
    std::lock_guard<std::mutex> guard(mutex);
    asked.clear();
    budget = served + pages;
  }

private:
  httplib::Server m_server;
  std::thread m_thread;
};

int main() {
  PagedNode node;
  FuegoRpcClient rpc("127.0.0.1", node.port);
  const std::vector<std::string> keys = {std::string(64, '2')};
  std::vector<SwapPayment> found;

  node.allow(2);
  check(!rpc.findSwapPayments("", keys, "", 0, found) && found.empty(), "a search that is refused for good fails");
  check(node.refused <= 80, "and backs off while it is refused (" + std::to_string(node.refused) + " requests)");

  node.allow(1);
  check(rpc.findSwapPayments("", keys, "", 0, found), "the next search finishes");
  check(!node.asked.empty() && node.asked.front() == 200, "from where the last one stopped");
  check(found.size() == 1 && found[0].blockHeight == 50 && found[0].confirmations == 251,
        "and keeps what was found before");

  node.allow(3);
  check(rpc.findSwapPayments("", keys, "", 0, found) && !node.asked.empty() && node.asked.front() == 0,
        "a finished search is not kept");

  node.allow(2);
  check(!rpc.findSwapPayments("", keys, "", 0, found), "stop after two pages again");
  node.fork = '3';
  node.allow(4);
  check(rpc.findSwapPayments("", keys, "", 0, found), "a search over a reorganised chain finishes");
  check(node.asked.size() == 4 && node.asked[0] == 200 && node.asked[1] == 0, "by starting again");
  check(found.size() == 1 && found[0].blockHash == hashOf(50, '3'), "with nothing from the old chain");

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
