// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

// Input selection and spendability rules for escrow funding (pure functions).

#include "../FuegoRpcClient.h"
#include "../SwapFunding.h"
#include "../SwapStateMachine.h"
#include "../FuegoRpcWire.h"
#include "CryptoNoteConfig.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <atomic>
#include <random>
#include <string>
#include <thread>
#include <chrono>
#include "TestSockets.h"
#include "Common/Base64.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "Serialization/BinarySerializationTools.h"
#include <memory>

using namespace XfgSwap;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const std::string& what) {
  ++g_checks;
  if (!cond) { ++g_failures; std::printf("FAIL  %s\n", what.c_str()); }
}

static WalletOutput output(uint64_t amount, uint8_t hashByte, uint32_t index) {
  WalletOutput out;
  out.amount = amount;
  std::memset(out.txHash.data, hashByte, sizeof(out.txHash.data));
  out.outputIndex = index;
  return out;
}

static std::string identity(const std::vector<WalletOutput>& outs) {
  std::string id;
  for (const WalletOutput& o : outs)
    id += std::to_string(o.amount) + ":" + std::to_string(o.txHash.data[0]) + ":" + std::to_string(o.outputIndex) + ";";
  return id;
}

// A wallet RPC stand-in that answers in small TCP segments, as a real one does for a long
// transfer list. The authenticated wallet call must read the whole body, not the first segment.
static bool walletTransferListSurvivesSegmentedReplyWithAuth() {
  const TestSockets::Sock listener = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (listener == TestSockets::kInvalidSock || ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener, 1) != 0) {
    return false;
  }
  TestSockets::AddressLength length = sizeof(address);
  ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
  const uint16_t port = ntohs(address.sin_port);

  const size_t entries = 300;
  std::string body = "{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"transfers\":[";
  for (size_t i = 0; i < entries; ++i) {
    if (i) body += ",";
    body += "{\"transactionHash\":\"" + std::string(64, 'a') + "\",\"blockIndex\":" + std::to_string(i) +
            ",\"unlockTime\":0,\"amount\":5,\"output\":false,\"time\":0,\"fee\":0,\"paymentId\":\"\",\"address\":\"\"}";
  }
  body += "]}}";

  bool sawCredentials = false;
  std::thread server([&] {
    const TestSockets::Sock connection = ::accept(listener, nullptr, nullptr);
    std::string request;
    char buffer[2048];
    while (request.find("\r\n\r\n") == std::string::npos) {
      const long long n = TestSockets::receiveSome(connection, buffer, sizeof(buffer));
      if (n <= 0) break;
      request.append(buffer, static_cast<size_t>(n));
    }
    sawCredentials = request.find("Authorization: Basic " + Tools::Base64::encode("maker:secret")) != std::string::npos;
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                             std::to_string(body.size()) + "\r\n\r\n";
    TestSockets::sendNoSignal(connection, head.data(), head.size());
    for (size_t sent = 0; sent < body.size(); sent += 1000) {
      TestSockets::sendNoSignal(connection, body.data() + sent, std::min<size_t>(1000, body.size() - sent));
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    TestSockets::closeSock(connection);
  });

  FuegoRpcClient client("127.0.0.1", 1);
  client.setWalletRpc("127.0.0.1", port);
  client.setWalletAuth("maker", "secret");
  std::vector<FuegoRpcWire::WalletTransferRef> refs;
  const bool parsed = client.getWalletTransfers(refs);
  server.join();
  TestSockets::closeSock(listener);
  return parsed && refs.size() == entries && sawCredentials;
}

int main() {
  const TestSockets::Startup sockets;
  const uint64_t age = CryptoNote::parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE;
  const uint64_t heightLockLimit = CryptoNote::parameters::CRYPTONOTE_MAX_BLOCK_NUMBER;

  // ---- spendability: unconfirmed, young, height-locked and time-locked outputs are refused
  check(SwapFunding::isOutputSpendable(100, 0, 100 + age, 0), "an output exactly at the spendable age is spendable");
  check(!SwapFunding::isOutputSpendable(100, 0, 100 + age - 1, 0), "one block younger than the age is refused");
  check(!SwapFunding::isOutputSpendable(100, 0, 0, 0), "an unknown chain height refuses everything");
  check(SwapFunding::isOutputSpendable(100, 500, 501, 0), "a height lock passed by the tip is spendable");
  check(!SwapFunding::isOutputSpendable(100, 500, 500, 0), "a height lock equal to the tip is still refused");
  check(!SwapFunding::isOutputSpendable(100, 900, 501, 0), "a future height lock is refused");
  check(SwapFunding::isOutputSpendable(100, heightLockLimit + 10, 1000, heightLockLimit + 10), "a passed time lock is spendable");
  check(!SwapFunding::isOutputSpendable(100, heightLockLimit + 10, 1000, heightLockLimit + 9), "a future time lock is refused");
  check(!SwapFunding::isOutputSpendable(UINT64_MAX, 0, UINT64_MAX, 0), "a block height near the maximum does not wrap the age check");

  // ---- selection: fewest inputs
  {
    std::vector<WalletOutput> wallet = {output(5, 1, 0), output(40, 2, 0), output(30, 3, 0), output(20, 4, 0), output(1, 5, 0)};
    std::vector<WalletOutput> chosen;
    std::string error;
    check(SwapFunding::selectFundingInputs(wallet, 60, chosen, error), "60 is coverable");
    check(chosen.size() == 2 && chosen[0].amount == 40 && chosen[1].amount == 30,
          "40+30 is the fewest-input cover, largest outputs first");
    check(SwapFunding::selectFundingInputs(wallet, 40, chosen, error) && chosen.size() == 1 && chosen[0].amount == 40,
          "an exact single output is one input");
    check(SwapFunding::selectFundingInputs(wallet, 96, chosen, error) && chosen.size() == 5,
          "the whole wallet when that is what it takes");
  }

  // ---- selection: deterministic under any candidate order, ties broken by tx hash then index
  {
    std::vector<WalletOutput> wallet = {output(10, 9, 1), output(10, 3, 2), output(10, 3, 0), output(10, 7, 0), output(4, 1, 0)};
    std::vector<WalletOutput> reference;
    std::string error;
    check(SwapFunding::selectFundingInputs(wallet, 25, reference, error), "tie case is coverable");
    check(reference.size() == 3 && reference[0].txHash.data[0] == 3 && reference[0].outputIndex == 0 &&
              reference[1].txHash.data[0] == 3 && reference[1].outputIndex == 2 && reference[2].txHash.data[0] == 7,
          "equal amounts pick the lowest tx hash, then the lowest output index");
    std::mt19937 rng(1234);
    bool allSame = true;
    for (int round = 0; round < 50; ++round) {
      std::shuffle(wallet.begin(), wallet.end(), rng);
      std::vector<WalletOutput> again;
      allSame = allSame && SwapFunding::selectFundingInputs(wallet, 25, again, error) && identity(again) == identity(reference);
    }
    check(allSame, "50 shuffles of the candidate list give the identical selection");
  }

  // ---- insufficient funds: a clear error naming need and have, nothing selected
  {
    std::vector<WalletOutput> wallet = {output(30, 1, 0), output(20, 2, 0)};
    std::vector<WalletOutput> chosen = {output(1, 9, 9)};
    std::string error;
    check(!SwapFunding::selectFundingInputs(wallet, 51, chosen, error), "51 is not coverable by 50");
    check(chosen.empty(), "and nothing is selected");
    check(error.find("insufficient spendable XFG") != std::string::npos && error.find("51") != std::string::npos &&
              error.find("50") != std::string::npos,
          "the error names the need (51) and the balance (50)");
    check(!SwapFunding::selectFundingInputs({}, 1, chosen, error), "an empty wallet cannot fund");
  }

  // ---- input cap
  {
    std::vector<WalletOutput> dustPile;
    for (uint32_t i = 0; i < SwapFunding::MAX_FUNDING_INPUTS + 4; ++i) dustPile.push_back(output(10, 1, i));
    std::vector<WalletOutput> chosen;
    std::string error;
    check(!SwapFunding::selectFundingInputs(dustPile, 10 * (SwapFunding::MAX_FUNDING_INPUTS + 1), chosen, error),
          "a cover needing more than the input cap is refused");
    check(error.find("consolidate") != std::string::npos, "and the error says to consolidate");
    check(SwapFunding::selectFundingInputs(dustPile, 10 * SwapFunding::MAX_FUNDING_INPUTS, chosen, error) &&
              chosen.size() == SwapFunding::MAX_FUNDING_INPUTS,
          "a cover of exactly the cap is accepted");
  }

  // ---- wallet transfer list parsing fails closed
  {
    std::vector<FuegoRpcWire::WalletTransferRef> refs;
    const std::string hash(64, 'a');
    const std::string good = "{\"result\":{\"transfers\":[{\"transactionHash\":\"" + hash +
                             "\",\"blockIndex\":42,\"unlockTime\":0,\"amount\":5,\"output\":false}]}}";
    check(FuegoRpcWire::parseWalletTransfers(good, refs) && refs.size() == 1 && refs[0].blockHeight == 42 &&
              refs[0].txHashHex == hash,
          "a wallet transfer list parses");
    check(!FuegoRpcWire::parseWalletTransfers("{\"result\":{\"transfers\":[{\"blockIndex\":1}]}}", refs),
          "an entry without a hash fails the whole list");
    check(!FuegoRpcWire::parseWalletTransfers("{\"transfers\":[]}", refs), "a body without the result envelope is refused");
    check(FuegoRpcWire::parseWalletTransfers("{\"result\":{\"transfers\":[]}}", refs) && refs.empty(),
          "an empty list parses to no refs");
  }

  // ---- the funding tx is persisted before it is broadcast
  {
    std::vector<std::string> order;
    const SwapFunding::PersistedBroadcast sent = SwapFunding::persistThenBroadcast(
        [&]() { order.push_back("persist"); return true; },
        [&]() { order.push_back("broadcast"); return true; });
    check(sent == SwapFunding::PersistedBroadcast::BROADCAST && order.size() == 2 &&
              order[0] == "persist" && order[1] == "broadcast",
          "persist runs before broadcast");

    order.clear();
    const SwapFunding::PersistedBroadcast notSent = SwapFunding::persistThenBroadcast(
        [&]() { order.push_back("persist"); return false; },
        [&]() { order.push_back("broadcast"); return true; });
    check(notSent == SwapFunding::PersistedBroadcast::NOT_PERSISTED && order.size() == 1,
          "a failed persist never broadcasts");

    check(SwapFunding::persistThenBroadcast([]() { return true; }, []() { return false; }) ==
              SwapFunding::PersistedBroadcast::REJECTED,
          "a rejected broadcast is reported after the persist");

    SwapParams params{};
    params.swapId = std::string(64, 'a');
    params.escrowFundingTxHex = "0102030405";
    SwapStateMachine saved(params);
    const SwapStateMachine restored = SwapStateMachine::deserialize(saved.serialize());
    check(restored.params().escrowFundingTxHex == "0102030405",
          "the persisted funding tx hex survives a restore");

    std::ifstream in(std::string(FUEGO_SOURCE_DIR) + "/SwapDaemon/SwapDaemon.cpp");
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string daemon = buffer.str();
    const size_t body = daemon.find("bool SwapDaemon::fundEscrow(");
    const size_t persistCall = daemon.find("persistThenBroadcast(", body);
    const size_t rawSend = daemon.find("sendRawTransaction(", body);
    check(body != std::string::npos && persistCall != std::string::npos && persistCall < rawSend,
          "fundEscrow reaches sendRawTransaction only through persistThenBroadcast");
    const size_t processSwap = daemon.find("rebroadcasting the persisted funding tx");
    check(processSwap != std::string::npos, "a restored swap rebroadcasts the persisted funding tx");
  }

  // ---- a denomination with no ring partners is not offered, so a rare payout chunk cannot block a funding
  {
    std::vector<WalletOutput> wallet = {output(500000000, 1, 0), output(300000000, 2, 0), output(300000000, 3, 0),
                                        output(80000000, 4, 0)};
    SwapFunding::dropOutputsWithoutRingPartners(
        wallet, [](const WalletOutput& out) { return out.amount == 300000000; });
    check(wallet.size() == 2 && wallet[0].amount == 300000000 && wallet[1].amount == 300000000,
          "only outputs whose denomination has ring partners are kept");
    std::vector<WalletOutput> picked;
    std::string error;
    check(SwapFunding::selectFundingInputs(wallet, 450000000, picked, error) && picked.size() == 2,
          "a funding the common denomination covers is chosen without the rare chunk");

    std::ifstream daemonFile(std::string(FUEGO_SOURCE_DIR) + "/SwapDaemon/SwapDaemon.cpp");
    std::stringstream daemonBuffer;
    daemonBuffer << daemonFile.rdbuf();
    const std::string daemon = daemonBuffer.str();
    const size_t filter = daemon.find("SwapFunding::dropOutputsWithoutDecoys(m_rpc, spendable);");
    const size_t reserve = daemon.find("m_fundingInputs.selectAndReserve(");
    check(filter != std::string::npos && reserve != std::string::npos && filter < reserve,
          "fundEscrow drops partnerless denominations before it chooses inputs");
  }

  // ---- pool-pending spends and in-flight reservations are never chosen
  {
    auto withImage = [](uint64_t amount, uint8_t hashByte, uint8_t imageByte) {
      WalletOutput out = output(amount, hashByte, 0);
      std::memset(out.keyImage.data, imageByte, sizeof(out.keyImage.data));
      return out;
    };
    std::vector<WalletOutput> wallet = {withImage(900, 1, 0xA1), withImage(800, 2, 0xA2), withImage(700, 3, 0xA3)};
    SwapFunding::KeyImageSet inPool;
    inPool.insert(wallet[0].keyImage);
    SwapFunding::dropOutputsSpentIn(wallet, inPool);
    check(wallet.size() == 2 && wallet[0].amount == 800 && wallet[1].amount == 700,
          "an output whose key image is spent in the pool is excluded");

    std::vector<WalletOutput> candidates = {withImage(500, 11, 0xB1), withImage(500, 12, 0xB2),
                                            withImage(500, 13, 0xB3), withImage(500, 14, 0xB4)};
    SwapFunding::InputReservations reservations;
    std::vector<WalletOutput> first, second;
    std::string error;
    check(reservations.selectAndReserve(candidates, 900, first, error) && first.size() == 2,
          "the first funding reserves two inputs");
    check(reservations.selectAndReserve(candidates, 900, second, error) && second.size() == 2,
          "a second funding is served from the remaining outputs");
    bool disjoint = true;
    for (const WalletOutput& a : first)
      for (const WalletOutput& b : second)
        if (std::memcmp(&a.keyImage, &b.keyImage, sizeof(a.keyImage)) == 0) disjoint = false;
    check(disjoint, "two fundings never share an input");
    std::vector<WalletOutput> third;
    check(!reservations.selectAndReserve(candidates, 500, third, error) && error.find("insufficient") != std::string::npos,
          "with every output reserved a third funding is refused");
    reservations.release(first);
    check(reservations.selectAndReserve(candidates, 900, third, error) && third.size() == 2 &&
              reservations.reservedCount() == 4,
          "released inputs can be chosen again");

    SwapFunding::InputReservations contended;
    std::vector<WalletOutput> pool;
    for (uint8_t i = 0; i < 40; ++i) pool.push_back(withImage(100, static_cast<uint8_t>(40 + i), static_cast<uint8_t>(0xC0 + i)));
    std::vector<std::vector<WalletOutput>> taken(8);
    std::vector<std::thread> workers;
    for (size_t t = 0; t < taken.size(); ++t)
      workers.emplace_back([&, t]() { std::string e; contended.selectAndReserve(pool, 500, taken[t], e); });
    for (std::thread& worker : workers) worker.join();
    SwapFunding::KeyImageSet seenImages;
    size_t total = 0;
    for (const auto& list : taken) for (const WalletOutput& o : list) { seenImages.insert(o.keyImage); ++total; }
    check(total == 40 && seenImages.size() == 40, "eight concurrent fundings take 40 distinct outputs");

    std::ifstream in(std::string(FUEGO_SOURCE_DIR) + "/SwapDaemon/SwapFunding.cpp");
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string funding = buffer.str();
    const size_t collect = funding.find("bool collectSpendableOutputs(");
    const size_t build = funding.find("bool buildFundingInput(");
    const std::string collectBody = funding.substr(collect, build - collect);
    check(collectBody.find("getPoolSpentKeyImages(") != std::string::npos &&
              collectBody.find("poolSpent.count(owned.keyImage)") != std::string::npos,
          "collectSpendableOutputs asks the node for pool key images and skips them");
    check(collectBody.find("getTransactionsByHash(") != std::string::npos &&
              collectBody.find("rpc.getTransaction(") == std::string::npos &&
              collectBody.find("visitTransactionsInBatches(spendableTxHashes, WALLET_TX_BATCH") != std::string::npos &&
              collectBody.find("getTransactionsByHash(spendableTxHashes") == std::string::npos,
          "wallet transactions are fetched in bounded batches, never as one request for the whole history");
    std::ifstream daemonIn(std::string(FUEGO_SOURCE_DIR) + "/SwapDaemon/SwapDaemon.cpp");
    std::stringstream daemonBuffer;
    daemonBuffer << daemonIn.rdbuf();
    check(daemonBuffer.str().find("m_fundingInputs.selectAndReserve(") != std::string::npos,
          "fundEscrow reserves its inputs");
  }

  // ---- persisted funding txs: key images survive a restart, rejection is classified from the chain
  {
    const auto imageOf = [](uint8_t seed) {
      Crypto::KeyImage image;
      std::memset(&image, seed, sizeof(image));
      return image;
    };
    CryptoNote::Transaction fundingTx;
    fundingTx.version = CryptoNote::TRANSACTION_VERSION_2;
    for (const uint8_t seed : {0x41, 0x42}) {
      CryptoNote::KeyInput input;
      input.amount = 1000;
      input.keyImage = imageOf(seed);
      fundingTx.inputs.push_back(input);
    }
    const std::string fundingHex = Common::toHex(CryptoNote::storeToBinary(fundingTx));
    SwapFunding::KeyImageSet images;
    check(SwapFunding::fundingTxKeyImages(fundingHex, images) && images.size() == 2 &&
              images.count(imageOf(0x41)) == 1 && images.count(imageOf(0x42)) == 1,
          "a persisted funding tx yields the key image of every input");
    SwapFunding::KeyImageSet unparsed;
    check(!SwapFunding::fundingTxKeyImages("00", unparsed), "garbage is not a funding tx");

    SwapFunding::InputReservations restarted;
    restarted.reserveKeyImages(images);
    std::vector<WalletOutput> wallet = {output(500, 1, 0), output(500, 2, 0)};
    wallet[0].keyImage = imageOf(0x41);
    wallet[1].keyImage = imageOf(0x43);
    std::vector<WalletOutput> chosen;
    std::string error;
    check(restarted.reservedCount() == 2 && restarted.selectAndReserve(wallet, 400, chosen, error) &&
              chosen.size() == 1 && std::memcmp(&chosen[0].keyImage, &wallet[1].keyImage, sizeof(Crypto::KeyImage)) == 0,
          "inputs of a persisted funding tx stay reserved after a restart and are not selected again");
    restarted.releaseKeyImages(images);
    check(restarted.reservedCount() == 1, "releasing a failed funding tx's key images frees exactly them");

    using Presence = TxPresence;
    const auto probeOf = [&](std::vector<Presence> presences, bool spent, bool queryWorks) {
      auto remaining = std::make_shared<std::vector<Presence>>(std::move(presences));
      SwapFunding::FundingTxProbe probe;
      probe.presence = [remaining]() {
        const Presence next = remaining->front();
        if (remaining->size() > 1) remaining->erase(remaining->begin());
        return next;
      };
      probe.keyImageSpent = [spent, queryWorks](const Crypto::KeyImage&, bool& out) { out = spent; return queryWorks; };
      return probe;
    };
    using Fate = SwapFunding::FundingTxFate;
    check(SwapFunding::classifyRejectedFundingTx(probeOf({Presence::ABSENT}, true, true), images) == Fate::DEAD_DOUBLE_SPEND,
          "absent tx with an input already spent on chain is a proven double spend");
    check(SwapFunding::classifyRejectedFundingTx(probeOf({Presence::PRESENT}, true, true), images) == Fate::LIVE,
          "a tx on the chain is live (its own spend of the key image is not a double spend)");
    check(SwapFunding::classifyRejectedFundingTx(probeOf({Presence::ABSENT, Presence::PRESENT}, true, true), images) ==
              Fate::UNPROVEN,
          "a tx mined between the probes is not declared dead");
    check(SwapFunding::classifyRejectedFundingTx(probeOf({Presence::ABSENT}, false, true), images) == Fate::UNPROVEN,
          "a rejection with no input spent on chain is not proof (full pool, unsynced node)");
    check(SwapFunding::classifyRejectedFundingTx(probeOf({Presence::ABSENT}, true, false), images) == Fate::UNPROVEN,
          "a failed key image query is not proof");
    check(SwapFunding::classifyRejectedFundingTx(probeOf({Presence::UNKNOWN}, true, true), images) == Fate::UNPROVEN,
          "an unreadable chain is not proof");
  }

  // ---- a long wallet history is walked in bounded batches
  {
    std::vector<std::string> history;
    for (size_t i = 0; i < 20000; ++i) {
      char hash[65];
      std::snprintf(hash, sizeof(hash), "%064zx", i);
      history.push_back(hash);
    }
    const size_t nodeAnswersAtMost = 5;
    size_t largestRequest = 0;
    size_t requests = 0;
    size_t refusedRequests = 0;
    const SwapFunding::TransactionBatchFetcher fetch =
        [&](const std::vector<std::string>& hashes, std::map<std::string, CryptoNote::Transaction>& transactions) {
          ++requests;
          if (hashes.size() > nodeAnswersAtMost) { ++refusedRequests; return false; }
          largestRequest = std::max(largestRequest, hashes.size());
          transactions.clear();
          for (const std::string& hash : hashes) transactions[hash] = CryptoNote::Transaction();
          return true;
        };
    size_t visited = 0;
    bool inOrder = true;
    const bool walked = SwapFunding::visitTransactionsInBatches(
        history, SwapFunding::WALLET_TX_BATCH, fetch,
        [&](const std::string& hash, const CryptoNote::Transaction&) {
          inOrder = inOrder && hash == history[visited];
          ++visited;
          return true;
        });
    check(walked && visited == history.size() && inOrder,
          "a 20000-transaction history is visited completely and in order");
    check(largestRequest > 0 && largestRequest <= nodeAnswersAtMost && refusedRequests > 0,
          "a node that refuses large replies is asked for smaller batches");
    check(requests < history.size() / 2, "batching keeps the request count far below one per transaction");

    size_t largestHeld = 0;
    const SwapFunding::TransactionBatchFetcher counting =
        [&](const std::vector<std::string>& hashes, std::map<std::string, CryptoNote::Transaction>& transactions) {
          transactions.clear();
          for (const std::string& hash : hashes) transactions[hash] = CryptoNote::Transaction();
          largestHeld = std::max(largestHeld, transactions.size());
          return true;
        };
    check(SwapFunding::visitTransactionsInBatches(history, SwapFunding::WALLET_TX_BATCH, counting,
                                                  [](const std::string&, const CryptoNote::Transaction&) { return true; }) &&
              largestHeld == SwapFunding::WALLET_TX_BATCH,
          "memory holds one batch of WALLET_TX_BATCH transactions, not the history");

    const SwapFunding::TransactionBatchFetcher refusesEverything =
        [](const std::vector<std::string>&, std::map<std::string, CryptoNote::Transaction>&) { return false; };
    check(!SwapFunding::visitTransactionsInBatches(history, SwapFunding::WALLET_TX_BATCH, refusesEverything,
                                                   [](const std::string&, const CryptoNote::Transaction&) { return true; }),
          "a single transaction the node cannot deliver fails the walk");
    size_t stopAfter = 0;
    check(!SwapFunding::visitTransactionsInBatches(history, SwapFunding::WALLET_TX_BATCH, counting,
                                                   [&](const std::string&, const CryptoNote::Transaction&) { return ++stopAfter < 3; }) &&
              stopAfter == 3,
          "a visitor that refuses stops the walk");
  }

  check(walletTransferListSurvivesSegmentedReplyWithAuth(),
        "an authenticated wallet call returns a 300-entry transfer list sent in 1000-byte segments");

  std::printf("test_swap_funding: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
