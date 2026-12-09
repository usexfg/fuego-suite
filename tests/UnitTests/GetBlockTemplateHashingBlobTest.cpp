// getblocktemplate returns blockhashing_blob: the bytes the daemon hashes into the
// merge-mining commitment (get_block_hashing_blob); a pool-style miner below mines and submits using only RPC fields, which carry the 32-byte Hearth
// state hash from v11. Driven through RpcServer::processRequest on a real testnet core.

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>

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
#include <unistd.h>

using namespace CryptoNote;

namespace {

constexpr size_t HEARTH_HASH_SIZE = 32;

class TemplateRpcFixture : public ::testing::Test {
protected:
  Logging::LoggerGroup log;
  Currency currency{CurrencyBuilder(log).testnet(true).currency()};
  System::Dispatcher dispatcher;
  std::unique_ptr<core> daemonCore;
  std::unique_ptr<CryptoNoteProtocolHandler> protocol;
  std::unique_ptr<NodeServer> p2p;
  std::unique_ptr<RpcServer> rpc;
  std::filesystem::path dataDir;
  AccountBase minerAccount;
  std::string minerAddress;
  uint64_t blockClock = static_cast<uint64_t>(std::time(nullptr)) - 20 * 60 * 60;

  void SetUp() override {
    dataDir = std::filesystem::temp_directory_path() / ("fuego_template_blob_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dataDir);
    std::filesystem::create_directories(dataDir);

    daemonCore.reset(new core(currency, nullptr, log, false, false));
    protocol.reset(new CryptoNoteProtocolHandler(currency, dispatcher, *daemonCore, nullptr, log));
    p2p.reset(new NodeServer(dispatcher, *protocol, log));
    rpc.reset(new RpcServer(dispatcher, log, *daemonCore, *p2p, *protocol));

    CoreConfig coreConfig;
    coreConfig.configFolder = dataDir.string();
    MinerConfig minerConfig;
    ASSERT_TRUE(daemonCore->init(coreConfig, minerConfig, false));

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

  Common::JsonValue callGetBlockTemplate() {
    HttpRequest request;
    request.setUrl("/json_rpc");
    request.setBody("{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\"getblocktemplate\",\"params\":"
                    "{\"reserve_size\":8,\"wallet_address\":\"" + minerAddress + "\"}}");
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
    const Common::JsonValue reply = callGetBlockTemplate();
    if (!reply.contains("result")) {
      return false;
    }
    const Common::JsonValue& result = reply("result");
    Block block = parseBlock(result("blocktemplate_blob").getString());
    BinaryArray hashingBlob;
    if (!Common::fromHex(result("blockhashing_blob").getString(), hashingBlob)) {
      return false;
    }
    blockClock += currency.difficultyTarget();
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

    if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
      ASSERT_GT(fieldBlob.size(), HEARTH_HASH_SIZE);
      BinaryArray naiveBlob(fieldBlob.begin(), fieldBlob.end() - HEARTH_HASH_SIZE);
      EXPECT_NE(fieldBlob, naiveBlob);
      EXPECT_NE(auxHash, getObjectHash(naiveBlob));
      const Crypto::Hash hearthHash = getHearthStateHash(block.hearthState);
      EXPECT_TRUE(std::equal(fieldBlob.end() - HEARTH_HASH_SIZE, fieldBlob.end(), hearthHash.data));
    }
  }
};

TEST_F(TemplateRpcFixture, BlockHashingBlobPreV11) {
  ASSERT_LT(1u, currency.upgradeHeight(BLOCK_MAJOR_VERSION_11));
  const Common::JsonValue reply = callGetBlockTemplate();
  ASSERT_TRUE(reply.contains("result")) << reply;
  const Block block = parseBlock(reply("result")("blocktemplate_blob").getString());
  ASSERT_LT(block.majorVersion, BLOCK_MAJOR_VERSION_11);
  expectBlockHashingBlob(reply, block.majorVersion);
}

TEST_F(TemplateRpcFixture, BlockHashingBlobCarriesHearthHashFromV11) {
  for (uint32_t guard = 0; guard < currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 5; ++guard) {
    const Common::JsonValue reply = callGetBlockTemplate();
    ASSERT_TRUE(reply.contains("result")) << reply;
    if (parseBlock(reply("result")("blocktemplate_blob").getString()).majorVersion >= BLOCK_MAJOR_VERSION_11) {
      expectBlockHashingBlob(reply, BLOCK_MAJOR_VERSION_11);
      EXPECT_TRUE(mineNextBlockFromRpcFields()) << "v11 block built from RPC fields was refused";
      return;
    }
    ASSERT_TRUE(mineNextBlockFromRpcFields()) << "mining failed at guard " << guard;
  }
  FAIL() << "never reached a v11 template";
}

}  // namespace
