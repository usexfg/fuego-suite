// getblocktemplate returns blockhashing_blob: exactly get_block_hashing_blob of the
// template block, at every height. A pool-style miner below mines and submits using only RPC fields.
// 1.10.11 has no Hearth state in the block, so the blob is the same before and from v11.
// Driven through RpcServer::processRequest on a real testnet core.

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <boost/program_options.hpp>
#include <boost/utility/value_init.hpp>
#include "gtest/gtest.h"

#include "Common/JsonValue.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/Core.h"
#include "CryptoNoteCore/CoreConfig.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/Miner.h"
#include "CryptoNoteCore/TransactionExtra.h"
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

Currency currencyWithV11AtHeight2(Logging::ILogger& logger) {
  return CurrencyBuilder(logger)
      .upgradeHeightV2(1).upgradeHeightV3(1).upgradeHeightV4(1).upgradeHeightV5(1).upgradeHeightV6(1)
      .upgradeHeightV7(1).upgradeHeightV8(1).upgradeHeightV9(1).upgradeHeightV10(1).upgradeHeightV11(1)
      .currency();
}

const std::vector<std::string> ALL_SEVEN_PRICES = {
    "--fci-power=0.194", "--fci-milk=4.187", "--fci-bread=4.134", "--fci-eggs=2.301",
    "--fci-gas=4.107", "--fci-rice=2.458", "--fci-beef=30.719"};

MinerConfig minerConfigFrom(const std::vector<std::string>& args) {
  MinerConfig config;
  boost::program_options::options_description desc;
  MinerConfig::initOptions(desc);
  boost::program_options::variables_map options;
  boost::program_options::store(
      boost::program_options::command_line_parser(args).options(desc).run(), options);
  config.init(options);
  return config;
}

size_t fciVotesIn(const Transaction& coinbase) {
  std::vector<TransactionExtraField> fields;
  EXPECT_TRUE(parseTransactionExtra(coinbase.extra, fields));
  size_t votes = 0;
  for (const auto& field : fields) {
    if (field.type() == typeid(TransactionExtraMinerBasketVote)) ++votes;
  }
  return votes;
}

class SynchronizedProtocolHandler : public CryptoNoteProtocolHandler {
public:
  using CryptoNoteProtocolHandler::CryptoNoteProtocolHandler;
  bool isSynchronized() const override { return true; }
};

// A testnet currency has no difficulty floor, so these fixtures can mine several v11 blocks.
Currency cheapV11Currency(Logging::ILogger& logger,
                         size_t rewardZone = parameters::CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE) {
  CurrencyBuilder builder(logger);
  builder.testnet(true)
      .blockGrantedFullRewardZone(rewardZone)
      .upgradeHeightV2(1).upgradeHeightV3(1).upgradeHeightV4(1).upgradeHeightV5(1).upgradeHeightV6(1)
      .upgradeHeightV7(1).upgradeHeightV8(1).upgradeHeightV9(1).upgradeHeightV10(1).upgradeHeightV11(1);
  return builder.currency();
}

class TemplateRpcFixtureBase : public ::testing::Test {
protected:
  explicit TemplateRpcFixtureBase(const std::function<Currency(Logging::ILogger&)>& makeCurrency,
                                  const std::vector<std::string>& minerArgs = {})
      : currency(makeCurrency(log)), minerArgs(minerArgs) {}

  Logging::LoggerGroup log;
  Currency currency;
  std::vector<std::string> minerArgs;
  System::Dispatcher dispatcher;
  std::unique_ptr<core> daemonCore;
  std::unique_ptr<SynchronizedProtocolHandler> protocol;
  std::unique_ptr<NodeServer> p2p;
  std::unique_ptr<RpcServer> rpc;
  std::filesystem::path dataDir;
  AccountBase minerAccount;
  std::string minerAddress;
  uint64_t blockClock = static_cast<uint64_t>(std::time(nullptr)) - 20 * 60 * 60;

  void SetUp() override {
    dataDir = uniqueScratchDirectory("fuego_template_blob_");
    std::filesystem::remove_all(dataDir);
    std::filesystem::create_directories(dataDir);

    daemonCore.reset(new core(currency, nullptr, log, false, false));
    protocol.reset(new SynchronizedProtocolHandler(currency, dispatcher, *daemonCore, nullptr, log));
    p2p.reset(new NodeServer(dispatcher, *protocol, log));
    rpc.reset(new RpcServer(dispatcher, log, *daemonCore, *p2p, *protocol));

    CoreConfig coreConfig;
    coreConfig.configFolder = dataDir.string();
    ASSERT_TRUE(daemonCore->init(coreConfig, minerConfigFrom(minerArgs), false));

    minerAccount.generate();
    minerAddress = currency.accountAddressAsString(minerAccount);
  }

  void TearDown() override {
    if (daemonCore) {
      daemonCore->deinit();
    }
    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);
  }

  Common::JsonValue callGetBlockTemplate(size_t reserveSize = 8) {
    HttpRequest request;
    request.setUrl("/json_rpc");
    request.setBody("{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\"getblocktemplate\",\"params\":"
                    "{\"reserve_size\":" + std::to_string(reserveSize) +
                    ",\"wallet_address\":\"" + minerAddress + "\"}}");
    HttpResponse response;
    static_cast<HttpServer&>(*rpc).processRequest(request, response);
    return Common::JsonValue::fromString(response.getBody());
  }

  static Block parseBlock(const std::string& blobHex) {
    BinaryArray blob;
    Block block;
    EXPECT_TRUE(Common::fromHex(blobHex, blob));
    EXPECT_TRUE(fromBinaryArray(block, blob));
    return block;
  }

  bool mineNextBlockFromRpcFields() {
    return mineFromReply(callGetBlockTemplate());
  }

  bool mineFromReply(const Common::JsonValue& reply, const std::string& blobOverride = "") {
    if (!reply.contains("result")) {
      return false;
    }
    const Common::JsonValue& result = reply("result");
    Block block = parseBlock(blobOverride.empty() ? result("blocktemplate_blob").getString() : blobOverride);
    BinaryArray hashingBlob;
    if (!get_block_hashing_blob(block, hashingBlob)) {
      return false;
    }
    blockClock += parameters::DIFFICULTY_TARGET_DRGL;
    block.timestamp = blockClock;
    TransactionExtraMergeMiningTag tag = boost::value_initialized<TransactionExtraMergeMiningTag>();
    tag.merkleRoot = getObjectHash(hashingBlob);
    block.parentBlock.baseTransaction.extra.clear();
    if (!appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag)) {
      return false;
    }
    Crypto::cn_context context;
    Crypto::Hash proofOfWork;
    const uint64_t difficulty = result("difficulty").getInteger();
    constexpr uint32_t MAX_NONCE_TRIES = 100000;
    block.nonce = 0;
    while (!currency.checkProofOfWork(context, block, difficulty, proofOfWork)) {
      if (++block.nonce == MAX_NONCE_TRIES) {
        return false;
      }
    }
    block_verification_context bvc{};
    return daemonCore->handle_incoming_block_blob(toBinaryArray(block), bvc, false, false) && bvc.m_added_to_main_chain;
  }

  void expectBlockHashingBlob(const Common::JsonValue& reply, uint8_t expectedMajorVersion) {
    ASSERT_TRUE(reply.contains("result")) << reply;
    const Common::JsonValue& result = reply("result");
    ASSERT_TRUE(result.contains("blockhashing_blob"));
    ASSERT_EQ("OK", result("status").getString());

    const Block block = parseBlock(result("blocktemplate_blob").getString());
    ASSERT_EQ(expectedMajorVersion, block.majorVersion);

    BinaryArray daemonBlob;
    ASSERT_TRUE(get_block_hashing_blob(block, daemonBlob));
    EXPECT_EQ(Common::toHex(daemonBlob), result("blockhashing_blob").getString());

    BinaryArray fieldBlob;
    ASSERT_TRUE(Common::fromHex(result("blockhashing_blob").getString(), fieldBlob));
    Crypto::Hash auxHash;
    ASSERT_TRUE(get_aux_block_header_hash(block, auxHash));
    EXPECT_EQ(auxHash, getObjectHash(fieldBlob));
  }
};

// Testnet blocks from major version 4 carry a difficulty floor of 10000, which makes
// mining a chain through v11 here take minutes, so v11 is reached with a currency whose
// upgrade heights are compressed to height 1; the template at height 2 is then a v11 block.
class TemplateRpcFixture : public TemplateRpcFixtureBase {
protected:
  TemplateRpcFixture() : TemplateRpcFixtureBase([](Logging::ILogger& logger) { return CurrencyBuilder(logger).testnet(true).currency(); }) {}
};

class V11TemplateRpcFixture : public TemplateRpcFixtureBase {
protected:
  V11TemplateRpcFixture() : TemplateRpcFixtureBase(currencyWithV11AtHeight2) {}
};

TEST_F(TemplateRpcFixture, BlockHashingBlobPreV11) {
  ASSERT_LT(1u, currency.upgradeHeight(BLOCK_MAJOR_VERSION_11));
  const Common::JsonValue reply = callGetBlockTemplate();
  ASSERT_TRUE(reply.contains("result")) << reply;
  const Block block = parseBlock(reply("result")("blocktemplate_blob").getString());
  ASSERT_LT(block.majorVersion, BLOCK_MAJOR_VERSION_11);
  expectBlockHashingBlob(reply, block.majorVersion);
}

TEST_F(V11TemplateRpcFixture, BlockHashingBlobMatchesDaemonBlobAtV11) {
  ASSERT_TRUE(mineNextBlockFromRpcFields()) << "block 1 built from RPC fields was refused";
  const Common::JsonValue reply = callGetBlockTemplate();
  ASSERT_TRUE(reply.contains("result")) << reply;
  expectBlockHashingBlob(reply, BLOCK_MAJOR_VERSION_11);
}

class V11VotingTemplateFixture : public TemplateRpcFixtureBase {
protected:
  V11VotingTemplateFixture() : TemplateRpcFixtureBase([](Logging::ILogger& logger) {
    return cheapV11Currency(logger);
  }, ALL_SEVEN_PRICES) {}

  Transaction minedCoinbase(uint32_t height) {
    Block block;
    EXPECT_TRUE(daemonCore->getBlockByHash(daemonCore->getBlockIdByHeight(height), block));
    return block.baseTransaction;
  }
};

class PreV11VotingTemplateFixture : public TemplateRpcFixtureBase {
protected:
  PreV11VotingTemplateFixture() : TemplateRpcFixtureBase([](Logging::ILogger& logger) {
    return CurrencyBuilder(logger).testnet(true).currency();
  }, ALL_SEVEN_PRICES) {}
};

constexpr size_t SMALL_REWARD_ZONE = 500;

class V11SmallZoneVotingFixture : public TemplateRpcFixtureBase {
protected:
  V11SmallZoneVotingFixture() : TemplateRpcFixtureBase([](Logging::ILogger& logger) {
    return cheapV11Currency(logger, SMALL_REWARD_ZONE);
  }, ALL_SEVEN_PRICES) {}
};

TEST_F(V11VotingTemplateFixture, RpcTemplateCarriesTheVoteAndTheBlockIsAccepted) {
  ASSERT_TRUE(mineNextBlockFromRpcFields());
  const Common::JsonValue reply = callGetBlockTemplate();
  const Block block = parseBlock(reply("result")("blocktemplate_blob").getString());
  TransactionExtraMinerBasketVote vote{};
  ASSERT_TRUE(getMinerBasketVoteFromExtra(block.baseTransaction.extra, vote));
  EXPECT_EQ(1u, fciVotesIn(block.baseTransaction));
  EXPECT_EQ(0x7f, vote.present_mask);
  EXPECT_EQ(3072u, vote.beef);
  EXPECT_TRUE(mineFromReply(reply));
}

TEST_F(PreV11VotingTemplateFixture, TemplateCarriesNoVote) {
  const Common::JsonValue reply = callGetBlockTemplate();
  const Block block = parseBlock(reply("result")("blocktemplate_blob").getString());
  ASSERT_LT(block.majorVersion, BLOCK_MAJOR_VERSION_11);
  EXPECT_EQ(0u, fciVotesIn(block.baseTransaction));
}

TEST_F(V11VotingTemplateFixture, WritingTheReservedBytesLeavesTheVoteReadable) {
  ASSERT_TRUE(mineNextBlockFromRpcFields());
  for (size_t reserveSize : {0, 8, 255}) {
    const Common::JsonValue reply = callGetBlockTemplate(reserveSize);
    ASSERT_TRUE(reply.contains("result")) << reply;
    BinaryArray blob;
    ASSERT_TRUE(Common::fromHex(reply("result")("blocktemplate_blob").getString(), blob));
    const size_t offset = reply("result")("reserved_offset").getInteger();
    ASSERT_LE(offset + reserveSize, blob.size());
    for (size_t i = 0; i < reserveSize; ++i) blob[offset + i] = 0xAB;

    const Block block = parseBlock(Common::toHex(blob));
    EXPECT_EQ(1u, fciVotesIn(block.baseTransaction)) << reserveSize;
    std::vector<TransactionExtraField> fields;
    ASSERT_TRUE(parseTransactionExtra(block.baseTransaction.extra, fields)) << reserveSize;
    TransactionExtraNonce nonce;
    EXPECT_EQ(reserveSize > 0, findTransactionExtraFieldByType(fields, nonce)) << reserveSize;
    EXPECT_EQ(BinaryArray(reserveSize, 0xAB), nonce.nonce) << reserveSize;
    EXPECT_TRUE(mineFromReply(reply, Common::toHex(blob))) << reserveSize;
  }
}

TEST_F(V11SmallZoneVotingFixture, TemplatesOverTheMedianSizeAreAccepted) {
  for (int blocks = 0; blocks < 6; ++blocks) {
    const Common::JsonValue reply = callGetBlockTemplate(255);
    const Block block = parseBlock(reply("result")("blocktemplate_blob").getString());
    EXPECT_GT(toBinaryArray(block.baseTransaction).size(), SMALL_REWARD_ZONE);
    ASSERT_TRUE(mineFromReply(reply)) << blocks;
  }
}

TEST_F(V11VotingTemplateFixture, BuiltInMinerBlockCarriesExactlyOneVote) {
  ASSERT_TRUE(mineNextBlockFromRpcFields());
  uint32_t height = 0;
  Crypto::Hash top;
  ASSERT_TRUE(daemonCore->get_miner().start(minerAccount.getAccountKeys().address, 1));
  for (int waits = 0; waits < 600 && height < 2; ++waits) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    daemonCore->get_blockchain_top(height, top);
  }
  daemonCore->get_miner().stop();
  ASSERT_GE(height, 2u);
  EXPECT_EQ(1u, fciVotesIn(minedCoinbase(2)));
}

}  // namespace
