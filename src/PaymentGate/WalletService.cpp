// Copyright (c) 2017-2022 Fuego Developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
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

#include "WalletService.h"

#include <algorithm>
#include <future>
#include <assert.h>
#include <sstream>
#include <unordered_set>
#include <iomanip>

#include <boost/filesystem/operations.hpp>

#include <System/Timer.h>
#include <System/InterruptedException.h>
#include "Common/Util.h"
#include "CryptoNoteCore/Account.h"
#include "crypto/crypto.h"
#include "CryptoNote.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "Wallet/WalletErrors.h"
#include "Wallet/WalletGreen.h"
#include "Wallet/Seed26.h"
#include <openssl/crypto.h>
#include <array>
#include <iostream>
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "CryptoNoteConfig.h"
#include <System/EventLock.h>
#include <cstring>

#include "PaymentServiceJsonRpcMessages.h"
#include "NodeFactory.h"

#include "Wallet/WalletGreen.h"
#include "Wallet/LegacyKeysImporter.h"
#include "Wallet/WalletErrors.h"
#include "Wallet/WalletUtils.h"
#include "WalletServiceErrorCategory.h"
#include "CryptoNoteCore/CryptoNoteTools.h"

#include "Common/CommandLine.h"
#include "Common/StringTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/Account.h"
#include "crypto/hash.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
#include "CryptoNoteConfig.h"
#include "WalletLegacy/WalletHelper.h"
#include "Common/Base58.h"
#include "Common/CommandLine.h"
#include "Common/SignalHandler.h"
#include "Common/StringTools.h"
#include "Common/PathTools.h"
#include "CryptoNoteProtocol/CryptoNoteProtocolHandler.h"
#include "WalletLegacy/WalletOperations.h"

using namespace CryptoNote;

namespace
{
  bool placedByWallet(const CryptoNote::IWallet &wallet, const CryptoNote::INode::LimitDepositRpcEntry &deposit)
  {
    Crypto::Hash orderId{}, addressHash{};
    if (!Common::podFromHex(deposit.order_id, orderId) || !Common::podFromHex(deposit.address_hash, addressHash)) {
      return false;
    }
    for (size_t i = 0; i < wallet.getAddressCount(); ++i) {
      CryptoNote::KeyPair spendKeys = wallet.getAddressSpendKey(i);
      const bool own = CryptoNote::isOwnLimitOrder(spendKeys.secretKey, orderId, addressHash);
      CryptoNote::wipeSecretKey(spendKeys.secretKey);
      if (own) {
        return true;
      }
    }
    return false;
  }
}

namespace PaymentService
{

  namespace
  {

    bool checkPaymentId(const std::string &paymentId)
    {
      if (paymentId.size() != 64)
      {
        return false;
      }

      return std::all_of(paymentId.begin(), paymentId.end(), [](const char c) {
        if (c >= '0' && c <= '9')
        {
          return true;
        }

        if (c >= 'a' && c <= 'f')
        {
          return true;
        }

        if (c >= 'A' && c <= 'F')
        {
          return true;
        }

        return false;
      });
    }

    Crypto::Hash parsePaymentId(const std::string &paymentIdStr)
    {
      if (!checkPaymentId(paymentIdStr))
      {
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_PAYMENT_ID_FORMAT));
      }

      Crypto::Hash paymentId;
      bool r = Common::podFromHex(paymentIdStr, paymentId);
      assert(r);

      return paymentId;
    }

    bool getPaymentIdFromExtra(const std::string &binaryString, Crypto::Hash &paymentId)
    {
      return CryptoNote::getPaymentIdFromTxExtra(Common::asBinaryArray(binaryString), paymentId);
    }

    std::string getPaymentIdStringFromExtra(const std::string &binaryString)
    {
      Crypto::Hash paymentId;

      if (!getPaymentIdFromExtra(binaryString, paymentId))
      {
        return std::string();
      }

      return Common::podToHex(paymentId);
    }

  } // namespace

  struct TransactionsInBlockInfoFilter
  {
    TransactionsInBlockInfoFilter(const std::vector<std::string> &addressesVec, const std::string &paymentIdStr)
    {
      addresses.insert(addressesVec.begin(), addressesVec.end());

      if (!paymentIdStr.empty())
      {
        paymentId = parsePaymentId(paymentIdStr);
        havePaymentId = true;
      }
      else
      {
        havePaymentId = false;
      }
    }

    bool checkTransaction(const CryptoNote::WalletTransactionWithTransfers &transaction) const
    {
      if (havePaymentId)
      {
        Crypto::Hash transactionPaymentId;
        if (!getPaymentIdFromExtra(transaction.transaction.extra, transactionPaymentId))
        {
          return false;
        }

        if (paymentId != transactionPaymentId)
        {
          return false;
        }
      }

      if (addresses.empty())
      {
        return true;
      }

      bool haveAddress = false;
      for (const CryptoNote::WalletTransfer &transfer : transaction.transfers)
      {
        if (addresses.find(transfer.address) != addresses.end())
        {
          haveAddress = true;
          break;
        }
      }

      return haveAddress;
    }

    std::unordered_set<std::string> addresses;
    bool havePaymentId = false;
    Crypto::Hash paymentId;
  };

  namespace
  {

    void addPaymentIdToExtra(const std::string &paymentId, std::string &extra)
    {
      std::vector<uint8_t> extraVector;
      if (!CryptoNote::createTxExtraWithPaymentId(paymentId, extraVector))
      {
        throw std::runtime_error("Couldn't add payment id to extra");
      }

      std::copy(extraVector.begin(), extraVector.end(), std::back_inserter(extra));
    }

    void validatePaymentId(const std::string &paymentId, Logging::LoggerRef logger)
    {
      if (!checkPaymentId(paymentId))
      {
        logger(Logging::WARNING) << "Can't validate payment id: " << paymentId;
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_PAYMENT_ID_FORMAT));
      }
    }

    bool isSubaddressString(const CryptoNote::Currency &currency, const std::string &address)
    {
      CryptoNote::AccountPublicAddress ignored;
      bool isSubaddress = false;
      return currency.parseAccountAddressString(address, ignored, isSubaddress) && isSubaddress;
    }

    bool paysSubaddressWithPaymentId(const CryptoNote::Currency &currency,
                                     const std::vector<PaymentService::WalletRpcOrder> &orders,
                                     const std::string &extra)
    {
      Crypto::Hash paymentId;
      if (!CryptoNote::getPaymentIdFromTxExtra(Common::asBinaryArray(extra), paymentId))
      {
        return false;
      }
      return std::any_of(orders.begin(), orders.end(), [&currency](const PaymentService::WalletRpcOrder &order) {
        return isSubaddressString(currency, order.address);
      });
    }

    bool createOutputBinaryFile(const std::string &filename, std::fstream &file)
    {
      file.open(filename.c_str(), std::fstream::in | std::fstream::out | std::ofstream::binary);
      if (file)
      {
        file.close();
        return false;
      }

      file.open(filename.c_str(), std::fstream::out | std::fstream::binary);
      return true;
    }

    std::string createTemporaryFile(const std::string &path, std::fstream &tempFile)
    {
      bool created = false;
      std::string temporaryName;

      for (size_t i = 1; i < 100; i++)
      {
        temporaryName = path + "." + std::to_string(i++);

        if (createOutputBinaryFile(temporaryName, tempFile))
        {
          created = true;
          break;
        }
      }

      if (!created)
      {
        throw std::runtime_error("Couldn't create temporary file: " + temporaryName);
      }

      return temporaryName;
    }

    //returns true on success
    bool deleteFile(const std::string &filename)
    {
      boost::system::error_code err;
      return boost::filesystem::remove(filename, err) && !err;
    }

    // M-3: export filenames arrive over JSON-RPC and are joined onto the wallet
    // directory. A name containing ".." escapes that directory once the OS
    // resolves it, and an *absolute* name makes boost::filesystem's operator/
    // discard the base entirely — so exportWalletKeys could be steered into
    // writing plaintext secret keys anywhere the walletd process can write. Only
    // plain single-component names inside the wallet directory are accepted.
    bool isConfinedExportFileName(const std::string &fileName)
    {
      if (fileName.empty() || fileName.size() > 255)
      {
        return false;
      }

      // Reject anything carrying a separator (both flavours, so a Windows host
      // cannot be walked with '/' and vice versa) before parsing.
      if (fileName.find_first_of("/\\") != std::string::npos)
      {
        return false;
      }

      if (fileName == "." || fileName == "..")
      {
        return false;
      }

      // Belt-and-braces: reject a name the platform still considers a traversal
      // or a rooted path after parsing.
      const boost::filesystem::path candidate(fileName);
      return !candidate.is_absolute() && candidate.filename().string() == fileName;
    }

    void replaceWalletFiles(const std::string &path, const std::string &tempFilePath)
    {
      Tools::replace_file(tempFilePath, path);
    }

    Crypto::Hash parseHash(const std::string &hashString, Logging::LoggerRef logger)
    {
      Crypto::Hash hash;

      if (!Common::podFromHex(hashString, hash))
      {
        logger(Logging::WARNING) << "Can't parse hash string " << hashString;
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_HASH_FORMAT));
      }

      return hash;
    }

    std::vector<CryptoNote::TransactionsInBlockInfo> filterTransactions(
        const std::vector<CryptoNote::TransactionsInBlockInfo> &blocks,
        const TransactionsInBlockInfoFilter &filter)
    {
      std::vector<CryptoNote::TransactionsInBlockInfo> result;

      for (const auto &block : blocks)
      {
        CryptoNote::TransactionsInBlockInfo item;
        item.blockHash = block.blockHash;

        for (const auto &transaction : block.transactions)
        {
          if (transaction.transaction.state != CryptoNote::WalletTransactionState::DELETED && filter.checkTransaction(transaction))
          {
            item.transactions.push_back(transaction);
          }
        }

        if (!block.transactions.empty())
        {
          result.push_back(std::move(item));
        }
      }

      return result;
    }

    //KD2

    PaymentService::TransactionRpcInfo convertTransactionWithTransfersToTransactionRpcInfo(const CryptoNote::WalletTransactionWithTransfers &transactionWithTransfers,
                                                                                         const CryptoNote::IWallet &wallet)
    {
      PaymentService::TransactionRpcInfo transactionInfo;
      transactionInfo.unverifiedSubaddressOutputs = wallet.hasUnverifiedSubaddressOutputs(transactionWithTransfers.transaction.hash);
      transactionInfo.state = static_cast<uint8_t>(transactionWithTransfers.transaction.state);
      transactionInfo.transactionHash = Common::podToHex(transactionWithTransfers.transaction.hash);
      transactionInfo.blockIndex = transactionWithTransfers.transaction.blockHeight;
      transactionInfo.timestamp = transactionWithTransfers.transaction.timestamp;
      transactionInfo.isBase = transactionWithTransfers.transaction.isBase;
      transactionInfo.depositCount = transactionWithTransfers.transaction.depositCount;
      transactionInfo.firstDepositId = transactionWithTransfers.transaction.firstDepositId;
      transactionInfo.unlockTime = transactionWithTransfers.transaction.unlockTime;
      transactionInfo.amount = transactionWithTransfers.transaction.totalAmount;
      transactionInfo.fee = transactionWithTransfers.transaction.fee;
      transactionInfo.extra = Common::toHex(transactionWithTransfers.transaction.extra.data(), transactionWithTransfers.transaction.extra.size());
      transactionInfo.paymentId = getPaymentIdStringFromExtra(transactionWithTransfers.transaction.extra);

      for (const CryptoNote::WalletTransfer &transfer : transactionWithTransfers.transfers)
      {
        PaymentService::TransferRpcInfo rpcTransfer;
        rpcTransfer.address = transfer.address;
        rpcTransfer.amount = transfer.amount;
        rpcTransfer.type = static_cast<uint8_t>(transfer.type);
        transactionInfo.transfers.push_back(std::move(rpcTransfer));
      }
      return transactionInfo;
    }

    std::vector<PaymentService::TransactionsInBlockRpcInfo> convertTransactionsInBlockInfoToTransactionsInBlockRpcInfo(
        const std::vector<CryptoNote::TransactionsInBlockInfo> &blocks, uint32_t &knownBlockCount, const CryptoNote::IWallet &wallet)
    {
      std::vector<PaymentService::TransactionsInBlockRpcInfo> rpcBlocks;
      rpcBlocks.reserve(blocks.size());
      for (const auto &block : blocks)
      {
        PaymentService::TransactionsInBlockRpcInfo rpcBlock;
        rpcBlock.blockHash = Common::podToHex(block.blockHash);

        for (const CryptoNote::WalletTransactionWithTransfers &transactionWithTransfers : block.transactions)
        {
          PaymentService::TransactionRpcInfo transactionInfo = convertTransactionWithTransfersToTransactionRpcInfo(transactionWithTransfers, wallet);
          transactionInfo.confirmations = knownBlockCount - transactionInfo.blockIndex;
          rpcBlock.transactions.push_back(std::move(transactionInfo));
        }

        rpcBlocks.push_back(std::move(rpcBlock));
      }

      return rpcBlocks;
    }

    std::vector<PaymentService::TransactionHashesInBlockRpcInfo> convertTransactionsInBlockInfoToTransactionHashesInBlockRpcInfo(
        const std::vector<CryptoNote::TransactionsInBlockInfo> &blocks)
    {

      std::vector<PaymentService::TransactionHashesInBlockRpcInfo> transactionHashes;
      transactionHashes.reserve(blocks.size());
      for (const CryptoNote::TransactionsInBlockInfo &block : blocks)
      {
        PaymentService::TransactionHashesInBlockRpcInfo item;
        item.blockHash = Common::podToHex(block.blockHash);

        for (const CryptoNote::WalletTransactionWithTransfers &transaction : block.transactions)
        {
          item.transactionHashes.emplace_back(Common::podToHex(transaction.transaction.hash));
        }

        transactionHashes.push_back(std::move(item));
      }

      return transactionHashes;
    }

    void validateAddresses(const std::vector<std::string> &addresses, const CryptoNote::Currency &currency, Logging::LoggerRef logger)
    {
      for (const auto &address : addresses)
      {
        if (!CryptoNote::validateAddress(address, currency))
        {
          logger(Logging::WARNING) << "Can't validate address " << address;
          throw std::system_error(make_error_code(CryptoNote::error::BAD_ADDRESS));
        }
      }
    }

    std::vector<std::string> collectDestinationAddresses(const std::vector<PaymentService::WalletRpcOrder> &orders)
    {
      std::vector<std::string> result;

      result.reserve(orders.size());
      for (const auto &order : orders)
      {
        result.push_back(order.address);
      }

      return result;
    }

    std::vector<PaymentService::WalletRpcMessage> collectMessages(const std::vector<PaymentService::WalletRpcOrder> &orders)
    {
      std::vector<PaymentService::WalletRpcMessage> result;

      result.reserve(orders.size());
      for (const auto &order : orders)
      {
        if (!order.message.empty())
        {
          result.push_back({order.address, order.message});
        }
      }

      return result;
    }

    std::vector<CryptoNote::WalletOrder> convertWalletRpcOrdersToWalletOrders(const std::vector<PaymentService::WalletRpcOrder> &orders)
    {
      std::vector<CryptoNote::WalletOrder> result;
      result.reserve(orders.size());

      for (const auto &order : orders)
      {
        result.emplace_back(CryptoNote::WalletOrder{order.address, order.amount});
      }

      return result;
    }

    std::vector<CryptoNote::WalletMessage> convertWalletRpcMessagesToWalletMessages(const std::vector<PaymentService::WalletRpcMessage> &messages)
    {
      std::vector<CryptoNote::WalletMessage> result;
      result.reserve(messages.size());

      for (const auto &message : messages)
      {
        result.emplace_back(CryptoNote::WalletMessage{message.address, message.message});
      }

      return result;
    }

  } // namespace

  void createWalletFile(std::fstream &walletFile, const std::string &filename)
  {
    boost::filesystem::path pathToWalletFile(filename);
    boost::filesystem::path directory = pathToWalletFile.parent_path();
    if (!directory.empty() && !Tools::directoryExists(directory.string()))
    {
      throw std::runtime_error("Directory does not exist: " + directory.string());
    }

    walletFile.open(filename.c_str(), std::fstream::in | std::fstream::out | std::fstream::binary);
    if (walletFile)
    {
      walletFile.close();
      throw std::runtime_error("Wallet file already exists");
    }

    walletFile.open(filename.c_str(), std::fstream::out);
    walletFile.close();

    walletFile.open(filename.c_str(), std::fstream::in | std::fstream::out | std::fstream::binary);
  }

  void saveWallet(CryptoNote::IWallet &wallet, std::fstream &walletFile, bool saveDetailed = true, bool saveCache = true)
  {
    wallet.save();
    walletFile.flush();
  }

  void secureSaveWallet(CryptoNote::IWallet &wallet, const std::string &path, bool saveDetailed = true, bool saveCache = true)
  {
    std::fstream tempFile;
    std::string tempFilePath = createTemporaryFile(path, tempFile);

    try
    {
      saveWallet(wallet, tempFile, saveDetailed, saveCache);
    }
    catch (std::exception &)
    {
      deleteFile(tempFilePath);
      tempFile.close();
      throw;
    }
    tempFile.close();

    replaceWalletFiles(path, tempFilePath);
  }

  const size_t SEED26_INPUT_CAPACITY = 1024;

  void printSeed26(const Seed26::SecretSeed &seed)
  {
    std::string phrase = Seed26::encodePhrase(seed);
    std::cout << "Seed (26 words): " << phrase << std::endl;
    OPENSSL_cleanse(&phrase[0], phrase.size());
  }

  bool readSeed26FromStandardInput(Logging::LoggerRef &log, Seed26::SecretSeed &seed)
  {
    std::array<char, SEED26_INPUT_CAPACITY> line;
    if (!std::cin.getline(line.data(), line.size()))
    {
      OPENSSL_cleanse(line.data(), line.size());
      log(Logging::ERROR, Logging::BRIGHT_RED) << "No 26-word seed on standard input, or the line is longer than " << line.size() - 1 << " characters";
      return false;
    }
    std::string phrase(line.data());
    OPENSSL_cleanse(line.data(), line.size());
    const Seed26::DecodeResult decoded = Seed26::decodePhrase(phrase);
    OPENSSL_cleanse(&phrase[0], phrase.size());
    if (decoded.error != Seed26::DecodeError::None)
    {
      log(Logging::ERROR, Logging::BRIGHT_RED) << "Invalid 26-word seed: " << Seed26::describe(decoded.error);
      return false;
    }
    seed = decoded.seed;
    return true;
  }

  /* Generate a new wallet (-g) or import a new wallet if the secret keys have been specified */
  void generateNewWallet(
      const CryptoNote::Currency &currency,
      const WalletConfiguration &conf,
      Logging::ILogger &logger,
      System::Dispatcher &dispatcher)
  {
    Logging::LoggerRef log(logger, "generateNewWallet");

    CryptoNote::INode *nodeStub = NodeFactory::createNodeStub();
    std::unique_ptr<CryptoNote::INode> nodeGuard(nodeStub);

    CryptoNote::IWallet *wallet = new CryptoNote::WalletGreen(dispatcher, currency, *nodeStub, logger);
    std::unique_ptr<CryptoNote::IWallet> walletGuard(wallet);

    std::string address;

    if (conf.seed26 || conf.restoreSeed26)
    {
      Seed26::SecretSeed seed;
      if (conf.restoreSeed26 && !readSeed26FromStandardInput(log, seed))
      {
        return;
      }
      if (conf.seed26)
      {
        seed = Seed26::generateSeed();
      }

      CryptoNote::WalletGreen *seedWallet = static_cast<CryptoNote::WalletGreen *>(wallet);
      address = seedWallet->initializeWithSeed26(conf.walletFile, conf.walletPassword, seed, conf.restoreSeed26);

      log(Logging::INFO, Logging::BRIGHT_WHITE) << "New 26-word seed wallet created. Address: " << address;
      if (conf.seed26)
      {
        printSeed26(seed);
        std::cout << "Write this seed down now. It is not shown again. GUI and mobile wallets cannot restore a 26-word seed yet." << std::endl;
      }
    }
    /* Create a new address and container since both view key and spend key
     have not been specified */
    else if (conf.secretSpendKey.empty() && conf.secretViewKey.empty())
    {
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Generating new deterministic wallet";

      Crypto::SecretKey private_view_key;
      CryptoNote::KeyPair spendKey;

      Crypto::generate_keys(spendKey.publicKey, spendKey.secretKey);

      Crypto::PublicKey unused_dummy_variable;

      CryptoNote::AccountBase::generateViewFromSpend(spendKey.secretKey, private_view_key, unused_dummy_variable);

      wallet->initializeWithViewKey(conf.walletFile, conf.walletPassword, private_view_key);
      address = wallet->createAddress(spendKey.secretKey);

      log(Logging::INFO, Logging::BRIGHT_WHITE) << "New deterministic wallet is generated. Address: " << address;

      //TODO make this a cout
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "New wallet generated.";
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Address: " << address;
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Secret spend key: <redacted>";
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Secret view key: <redacted>";
    }
    /* We need both secret keys to import the wallet and create the container
     so in the absence of either, display and error message and return */
    else if (conf.secretSpendKey.empty() || conf.secretViewKey.empty())
    {
      log(Logging::ERROR, Logging::BRIGHT_RED) << "Need both secret spend key and secret view key.";
      return;
    }
    /* Both keys are present so attempt to import the wallet */
    else
    {
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Attemping to create container from keys";
      Crypto::Hash private_spend_key_hash;
      Crypto::Hash private_view_key_hash;
      size_t size;

      /* Check if both keys are valid */
      if (!Common::fromHex(conf.secretSpendKey, &private_spend_key_hash, sizeof(private_spend_key_hash), size) || size != sizeof(private_spend_key_hash))
      {
        log(Logging::ERROR, Logging::BRIGHT_RED) << "Spend key is invalid";
        return;
      }
      if (!Common::fromHex(conf.secretViewKey, &private_view_key_hash, sizeof(private_view_key_hash), size) || size != sizeof(private_spend_key_hash))
      {
        log(Logging::ERROR, Logging::BRIGHT_RED) << "View key is invalid";
        return;
      }

      Crypto::SecretKey private_spend_key = *(struct Crypto::SecretKey *)&private_spend_key_hash;
      Crypto::SecretKey private_view_key = *(struct Crypto::SecretKey *)&private_view_key_hash;

      wallet->initializeWithViewKey(conf.walletFile, conf.walletPassword, private_view_key);
      address = wallet->createAddress(private_spend_key);
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Imported wallet successfully.";
      log(Logging::INFO, Logging::BRIGHT_WHITE) << "Address: " << address;
    }

    /* Save the container and exit */
    wallet->save(CryptoNote::WalletSaveLevel::SAVE_KEYS_ONLY);
    log(Logging::INFO) << "Wallet is saved";
  } // namespace PaymentService

  bool showSeed26(
      const CryptoNote::Currency &currency,
      const WalletConfiguration &conf,
      Logging::ILogger &logger,
      System::Dispatcher &dispatcher)
  {
    Logging::LoggerRef log(logger, "showSeed26");

    std::unique_ptr<CryptoNote::INode> nodeGuard(NodeFactory::createNodeStub());
    CryptoNote::WalletGreen green(dispatcher, currency, *nodeGuard, logger);
    CryptoNote::IWallet &wallet = green;
    wallet.load(conf.walletFile, conf.walletPassword);

    std::string phrase;
    const bool found = green.seed26Phrase(phrase);
    if (found)
    {
      std::cout << "Seed (26 words): " << phrase << std::endl;
      OPENSSL_cleanse(&phrase[0], phrase.size());
    }
    else
    {
      log(Logging::ERROR, Logging::BRIGHT_RED) << "This wallet does not hold a 26-word seed";
    }
    wallet.shutdown();
    return found;
  }

  void importLegacyKeys(const std::string &legacyKeysFile, const WalletConfiguration &conf)
  {
    std::stringstream archive;

    CryptoNote::importLegacyKeys(legacyKeysFile, conf.walletPassword, archive);

    std::fstream walletFile;
    createWalletFile(walletFile, conf.walletFile);

    archive.flush();
    walletFile << archive.rdbuf();
    walletFile.flush();
  }

  WalletService::WalletService(
      const CryptoNote::Currency &currency,
      System::Dispatcher &sys,
      CryptoNote::INode &node,
      CryptoNote::IWallet &wallet,
      CryptoNote::IFusionManager &fusionManager,
      const WalletConfiguration &conf,
      Logging::ILogger &logger) : currency(currency),
                                  wallet(wallet),
                                  fusionManager(fusionManager),
                                  node(node),
                                  config(conf),
                                  inited(false),
                                  logger(logger, "WalletService"),
                                  dispatcher(sys),
                                  readyEvent(dispatcher),
                                  refreshContext(dispatcher)
  {
    readyEvent.set();
  }

  WalletService::~WalletService()
  {
    if (inited)
    {
      wallet.stop();
      refreshContext.wait();
      wallet.shutdown();
    }
  }

  void WalletService::init()
  {
    loadWallet();
    loadTransactionIdIndex();

    refreshContext.spawn([this] { refresh(); });

    inited = true;
  }

  void WalletService::saveWallet()
  {
    wallet.save();
    logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Wallet is saved";
  }

  std::error_code WalletService::saveWalletNoThrow()
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Saving wallet...";

      if (!inited)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Save impossible: Wallet Service is not initialized";
        return make_error_code(CryptoNote::error::NOT_INITIALIZED);
      }

      saveWallet();
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while saving wallet: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while saving wallet: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  void WalletService::loadWallet()
  {
    logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Loading wallet";
    wallet.load(config.walletFile, config.walletPassword);
    logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Wallet loading is finished.";
  }

  void WalletService::loadTransactionIdIndex()
  {
    transactionIdIndex.clear();

    for (size_t i = 0; i < wallet.getTransactionCount(); ++i)
    {
      transactionIdIndex.emplace(Common::podToHex(wallet.getTransaction(i).hash), i);
    }
  }

  std::error_code WalletService::resetWallet()
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Resetting wallet";

      if (!inited)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Reset impossible: Wallet Service is not initialized";
        return make_error_code(CryptoNote::error::NOT_INITIALIZED);
      }

      reset();
      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Wallet has been reset";
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while resetting wallet: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while resetting wallet: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::exportWallet(const std::string &fileName)
  {
    try
    {
      System::EventLock lk(readyEvent);

      saveWallet();

      if (!inited)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Export impossible: Wallet Service is not initialized";
        return make_error_code(CryptoNote::error::NOT_INITIALIZED);
      }

      if (!isConfinedExportFileName(fileName))
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Export rejected: filename must be a plain name inside the wallet directory";
        return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
      }

      boost::filesystem::path walletPath(config.walletFile);
      boost::filesystem::path exportPath = walletPath.parent_path() / fileName;

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Exporting wallet to filename" << exportPath.string();

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Exporting wallet to " << exportPath.string();
      wallet.exportWallet(exportPath.string());
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while exporting wallet: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while exporting wallet: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::exportWalletKeys(const std::string &fileName)
  {

    try
    {
      System::EventLock lk(readyEvent);

      saveWallet();

      if (!inited)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Export impossible: Wallet Service is not initialized";
        return make_error_code(CryptoNote::error::NOT_INITIALIZED);
      }

      if (!isConfinedExportFileName(fileName))
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Export rejected: filename must be a plain name inside the wallet directory";
        return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
      }

      boost::filesystem::path walletPath(config.walletFile);
      boost::filesystem::path exportPath = walletPath.parent_path() / fileName;

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Exporting wallet keys to filename" << exportPath.string();

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Exporting wallet keys to " << exportPath.string();
      wallet.exportWalletKeys(exportPath.string());
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while exporting wallet: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while exporting wallet: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::resetWallet(const uint32_t scanHeight)
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Resetting wallet";

      if (!inited)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Reset impossible: Wallet Service is not initialized";
        return make_error_code(CryptoNote::error::NOT_INITIALIZED);
      }

      wallet.reset(scanHeight);
      logger(Logging::INFO, Logging::BRIGHT_WHITE) << "Wallet has been reset starting scanning from height " << scanHeight;
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while resetting wallet: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while resetting wallet: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::createAddress(const std::string &spendSecretKeyText, std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::DEBUGGING) << "Creating address";

      saveWallet();

      Crypto::SecretKey secretKey;
      if (!Common::podFromHex(spendSecretKeyText, secretKey))
      {
        logger(Logging::WARNING) << "Wrong key format: <redacted>";
        return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_KEY_FORMAT);
      }

      address = wallet.createAddress(secretKey);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while creating address: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Created address " << address;

    return std::error_code();
  }

  std::error_code WalletService::createAddress(std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::DEBUGGING) << "Creating address";

      address = wallet.createAddress();
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while creating address: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Created address " << address;

    return std::error_code();
  }

  std::error_code WalletService::createAddressList(const std::vector<std::string> &spendSecretKeysText, bool reset, std::vector<std::string> &addresses)
  {
    try
    {
      System::EventLock lk(readyEvent);
      logger(Logging::DEBUGGING) << "Creating " << spendSecretKeysText.size() << " addresses...";
      std::vector<Crypto::SecretKey> secretKeys;
      std::unordered_set<std::string> unique;
      secretKeys.reserve(spendSecretKeysText.size());
      unique.reserve(spendSecretKeysText.size());
      for (auto &keyText : spendSecretKeysText)
      {
        auto insertResult = unique.insert(keyText);
        if (!insertResult.second)
        {
          logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Not unique key";
          return make_error_code(CryptoNote::error::WalletServiceErrorCode::DUPLICATE_KEY);
        }

        Crypto::SecretKey key;
        if (!Common::podFromHex(keyText, key))
        {
          logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Wrong key format: " << keyText;
          return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_KEY_FORMAT);
        }
        secretKeys.push_back(std::move(key));
      }
      addresses = wallet.createAddressList(secretKeys, reset);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while creating addresses: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Created " << addresses.size() << " addresses";
    return std::error_code();
  }

  std::error_code WalletService::createTrackingAddress(const std::string &spendPublicKeyText, std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::DEBUGGING) << "Creating tracking address";

      Crypto::PublicKey publicKey;
      if (!Common::podFromHex(spendPublicKeyText, publicKey))
      {
        logger(Logging::WARNING) << "Wrong key format: " << spendPublicKeyText;
        return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_KEY_FORMAT);
      }

      address = wallet.createAddress(publicKey);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while creating tracking address: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Created address " << address;
    return std::error_code();
  }

  std::error_code WalletService::deleteAddress(const std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);

      logger(Logging::DEBUGGING) << "Delete address request came";
      wallet.deleteAddress(address);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while deleting address: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Address " << address << " successfully deleted";
    return std::error_code();
  }

  std::error_code WalletService::getSpendkeys(const std::string &address, std::string &publicSpendKeyText, std::string &secretSpendKeyText)
  {
    try
    {
      System::EventLock lk(readyEvent);

      CryptoNote::KeyPair key = wallet.getAddressSpendKey(address);

      publicSpendKeyText = Common::podToHex(key.publicKey);
      secretSpendKeyText.clear();  // secret key no longer exposed via RPC
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting spend key: " << x.what();
      return x.code();
    }

    return std::error_code();
  }

  std::error_code WalletService::getBalance(const std::string &address, uint64_t &availableBalance, uint64_t &lockedAmount, uint64_t &lockedDepositBalance, uint64_t &unlockedDepositBalance, uint64_t &lockedHeatBalance, uint64_t &unlockedHeatBalance)
  {
    try
    {
      System::EventLock lk(readyEvent);
      logger(Logging::DEBUGGING) << "Getting balance for address " << address;

      availableBalance = wallet.getActualBalance(address);
      lockedAmount = wallet.getPendingBalance(address);
      lockedDepositBalance = wallet.getLockedDepositBalance(address);
      unlockedDepositBalance = wallet.getUnlockedDepositBalance(address);
      lockedHeatBalance = wallet.getLockedHeatBalance();
      unlockedHeatBalance = wallet.getUnlockedHeatBalance();
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting balance: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << address << " actual balance: " << availableBalance << ", pending: " << lockedAmount;
    return std::error_code();
  }

  std::error_code WalletService::getBalance(uint64_t &availableBalance, uint64_t &lockedAmount, uint64_t &lockedDepositBalance, uint64_t &unlockedDepositBalance, uint64_t &lockedHeatBalance, uint64_t &unlockedHeatBalance)
  {
    try
    {
      System::EventLock lk(readyEvent);
      logger(Logging::DEBUGGING) << "Getting wallet balance";

      availableBalance = wallet.getActualBalance();
      lockedAmount = wallet.getPendingBalance();
      lockedDepositBalance = wallet.getLockedDepositBalance();
      unlockedDepositBalance = wallet.getUnlockedDepositBalance();
      lockedHeatBalance = wallet.getLockedHeatBalance();
      unlockedHeatBalance = wallet.getUnlockedHeatBalance();
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting balance: " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Wallet actual balance: " << availableBalance << ", pending: " << lockedAmount;
    return std::error_code();
  }

  std::error_code WalletService::getBlockHashes(uint32_t firstBlockIndex, uint32_t blockCount, std::vector<std::string> &blockHashes)
  {
    try
    {
      System::EventLock lk(readyEvent);
      std::vector<Crypto::Hash> hashes = wallet.getBlockHashes(firstBlockIndex, blockCount);

      blockHashes.reserve(hashes.size());
      for (const auto &hash : hashes)
      {
        blockHashes.push_back(Common::podToHex(hash));
      }
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting block hashes: " << x.what();
      return x.code();
    }

    return std::error_code();
  }

  std::error_code WalletService::getViewKey(std::string &viewSecretKey)
  {
    try
    {
      System::EventLock lk(readyEvent);
      CryptoNote::KeyPair viewKey = wallet.getViewKey();
      viewSecretKey = Common::podToHex(viewKey.publicKey);  // return public key, not secret
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while getting view key: " << x.what();
      return x.code();
    }

    return std::error_code();
  }

  std::error_code WalletService::getTransactionHashes(
      const std::vector<std::string> &addresses,
      const std::string &blockHashString,
      uint32_t blockCount, const std::string &paymentId,
      std::vector<TransactionHashesInBlockRpcInfo> &transactionHashes)
  {
    try
    {
      System::EventLock lk(readyEvent);
      validateAddresses(addresses, currency, logger);

      if (!paymentId.empty())
      {
        validatePaymentId(paymentId, logger);
      }

      TransactionsInBlockInfoFilter transactionFilter(addresses, paymentId);
      Crypto::Hash blockHash = parseHash(blockHashString, logger);

      transactionHashes = getRpcTransactionHashes(blockHash, blockCount, transactionFilter);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getTransactionHashes(const std::vector<std::string> &addresses, uint32_t firstBlockIndex,
                                                      uint32_t blockCount, const std::string &paymentId, std::vector<TransactionHashesInBlockRpcInfo> &transactionHashes)
  {
    try
    {
      System::EventLock lk(readyEvent);
      validateAddresses(addresses, currency, logger);

      if (!paymentId.empty())
      {
        validatePaymentId(paymentId, logger);
      }

      TransactionsInBlockInfoFilter transactionFilter(addresses, paymentId);
      transactionHashes = getRpcTransactionHashes(firstBlockIndex, blockCount, transactionFilter);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getDeposit(uint64_t depositId, uint64_t &amount, uint64_t &term, uint64_t &interest, std::string &creatingTransactionHash, std::string &spendingTransactionHash, bool &locked, uint64_t &height, uint64_t &unlockHeight, std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);
      Deposit deposit = wallet.getDeposit(depositId);
      amount = deposit.amount;
      term = deposit.term;
      interest = deposit.interest;
      height = deposit.height;
      unlockHeight = deposit.unlockHeight;

      WalletTransaction wallettx = wallet.getTransaction(deposit.creatingTransactionId);
      creatingTransactionHash = Common::podToHex(wallettx.hash);

      WalletTransfer transfer = wallet.getTransactionTransfer(deposit.creatingTransactionId, 0);

      address = transfer.address;

      if (deposit.spendingTransactionId != WALLET_INVALID_TRANSACTION_ID)
      {
        WalletTransaction walletstx = wallet.getTransaction(deposit.spendingTransactionId);
        spendingTransactionHash = Common::podToHex(walletstx.hash);
      }

      bool state = true;
      uint32_t knownBlockCount = node.getKnownBlockCount();
      if (knownBlockCount > unlockHeight)
      {
        locked = false;
      }
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting deposit: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getDepositWithStagedInfo(uint64_t depositId, uint64_t &amount, uint64_t &term, uint64_t &interest, std::string &creatingTransactionHash, std::string &spendingTransactionHash, bool &locked, uint64_t &height, uint64_t &unlockHeight, std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);
      Deposit deposit = wallet.getDeposit(depositId);
      amount = deposit.amount;
      term = deposit.term;
      interest = deposit.interest;
      height = deposit.height;
      unlockHeight = deposit.unlockHeight;

      WalletTransaction wallettx = wallet.getTransaction(deposit.creatingTransactionId);
      creatingTransactionHash = Common::podToHex(wallettx.hash);

      WalletTransfer transfer = wallet.getTransactionTransfer(deposit.creatingTransactionId, 0);
      address = transfer.address;

      if (deposit.spendingTransactionId != WALLET_INVALID_TRANSACTION_ID)
      {
        WalletTransaction walletstx = wallet.getTransaction(deposit.spendingTransactionId);
        spendingTransactionHash = Common::podToHex(walletstx.hash);
      }

      bool state = true;
      uint32_t knownBlockCount = node.getKnownBlockCount();
      if (knownBlockCount > unlockHeight)
      {
        locked = false;
      }
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting deposit with staged info: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getTransactions(
      const std::vector<std::string> &addresses,
      const std::string &blockHashString,
      uint32_t blockCount,
      const std::string &paymentId,
      std::vector<TransactionsInBlockRpcInfo> &transactions)
  {
    try
    {
      System::EventLock lk(readyEvent);
      validateAddresses(addresses, currency, logger);

      if (!paymentId.empty())
      {
        validatePaymentId(paymentId, logger);
      }

      TransactionsInBlockInfoFilter transactionFilter(addresses, paymentId);

      Crypto::Hash blockHash = parseHash(blockHashString, logger);

      transactions = getRpcTransactions(blockHash, blockCount, transactionFilter);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getTransactions(const std::vector<std::string> &addresses, uint32_t firstBlockIndex,
                                                 uint32_t blockCount, const std::string &paymentId, std::vector<TransactionsInBlockRpcInfo> &transactions)
  {
    try
    {
      System::EventLock lk(readyEvent);
      validateAddresses(addresses, currency, logger);

      if (!paymentId.empty())
      {
        validatePaymentId(paymentId, logger);
      }

      TransactionsInBlockInfoFilter transactionFilter(addresses, paymentId);

      transactions = getRpcTransactions(firstBlockIndex, blockCount, transactionFilter);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting transactions: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  //KD1

  std::error_code WalletService::getTransaction(const std::string &transactionHash, TransactionRpcInfo &transaction)
  {
    try
    {
      System::EventLock lk(readyEvent);
      Crypto::Hash hash = parseHash(transactionHash, logger);

      CryptoNote::WalletTransactionWithTransfers transactionWithTransfers = wallet.getTransaction(hash);

      if (transactionWithTransfers.transaction.state == CryptoNote::WalletTransactionState::DELETED)
      {
        logger(Logging::WARNING) << "Transaction " << transactionHash << " is deleted";
        return make_error_code(CryptoNote::error::OBJECT_NOT_FOUND);
      }

      /* Pull all the transaction information and add it to the transaction reponse */
      transaction.state = static_cast<uint8_t>(transactionWithTransfers.transaction.state);
      transaction.transactionHash = Common::podToHex(transactionWithTransfers.transaction.hash);
      transaction.blockIndex = transactionWithTransfers.transaction.blockHeight;
      transaction.timestamp = transactionWithTransfers.transaction.timestamp;
      transaction.isBase = transactionWithTransfers.transaction.isBase;
      transaction.unlockTime = transactionWithTransfers.transaction.unlockTime;
      transaction.amount = transactionWithTransfers.transaction.totalAmount;
      transaction.fee = transactionWithTransfers.transaction.fee;
      transaction.firstDepositId = transactionWithTransfers.transaction.firstDepositId;
      transaction.depositCount = transactionWithTransfers.transaction.depositCount;
      transaction.extra = Common::toHex(transactionWithTransfers.transaction.extra.data(), transactionWithTransfers.transaction.extra.size());
      transaction.paymentId = getPaymentIdStringFromExtra(transactionWithTransfers.transaction.extra);
      transaction.unverifiedSubaddressOutputs = wallet.hasUnverifiedSubaddressOutputs(hash);

      /* Calculate the number of confirmations for the transaction */
      uint32_t knownBlockCount = node.getKnownBlockCount();
      transaction.confirmations = knownBlockCount - transaction.blockIndex;

      /* Cycle through all the transfers in the transaction and extract the address,
       amount, and pull any messages from Extra */
      std::vector<std::string> messages;
      std::vector<uint8_t> extraBin = Common::fromHex(transaction.extra);
      Crypto::PublicKey publicKey = CryptoNote::getTransactionPublicKeyFromExtra(extraBin);
      messages.clear();

      for (const CryptoNote::WalletTransfer &transfer : transactionWithTransfers.transfers)
      {
        PaymentService::TransferRpcInfo rpcTransfer;
        rpcTransfer.address = transfer.address;
        rpcTransfer.amount = transfer.amount;
        rpcTransfer.type = static_cast<uint8_t>(transfer.type);

        for (size_t i = 0; i < wallet.getAddressCount(); ++i)
        {
          if (wallet.getAddress(i) == rpcTransfer.address)
          {
            Crypto::SecretKey secretKey = wallet.getAddressSpendKey(wallet.getAddress(i)).secretKey;
            std::vector<std::string> m = CryptoNote::get_messages_from_extra(extraBin, CryptoNote::messageTransactionKey(extraBin, publicKey, isSubaddressString(currency, rpcTransfer.address)), &secretKey);
            if (!m.empty())
            {
              rpcTransfer.message = m[0];
            }
          }
        }
        transaction.transfers.push_back(std::move(rpcTransfer));
      }
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting transaction: " << transactionHash << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting transaction: " << transactionHash << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::createSubaddress(uint32_t major, uint32_t minor, std::string &address)
  {
    try
    {
      System::EventLock lk(readyEvent);
      if (major == CryptoNote::ALIAS_SUBADDRESS_MAJOR && minor >= CryptoNote::ALIAS_MINOR_BASE) {
        return make_error_code(CryptoNote::error::WRONG_PARAMETERS);
      }
      address = wallet.createSubAddress(major, minor);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while creating subaddress (" << major << ", " << minor << "): " << x.what();
      return x.code();
    }

    logger(Logging::DEBUGGING) << "Created subaddress (" << major << ", " << minor << ") " << address;
    return std::error_code();
  }

  std::error_code WalletService::getSubaddresses(std::vector<SubaddressRpcInfo> &subaddresses)
  {
    try
    {
      System::EventLock lk(readyEvent);
      subaddresses.clear();
      for (const CryptoNote::SubAddressInfo &subaddress : wallet.getSubAddresses())
      {
        subaddresses.push_back(SubaddressRpcInfo{subaddress.major, subaddress.minor, subaddress.address});
      }
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Can't list subaddresses: " << x.what();
      return x.code();
    }

    return std::error_code();
  }

  std::error_code WalletService::getAddresses(std::vector<std::string> &addresses)
  {
    try
    {
      System::EventLock lk(readyEvent);

      addresses.clear();
      addresses.reserve(wallet.getAddressCount());

      for (size_t i = 0; i < wallet.getAddressCount(); ++i)
      {
        addresses.push_back(wallet.getAddress(i));
      }
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING) << "Can't get addresses: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::sendTransaction(const SendTransaction::Request &request, std::string &transactionHash, std::string &transactionSecretKey)
  {

    try
    {
      System::EventLock lk(readyEvent);

      uint64_t knownBlockCount = node.getKnownBlockCount();
      uint64_t localBlockCount = node.getLocalBlockCount();
      uint64_t diff = knownBlockCount - localBlockCount;
      if ((localBlockCount == 0) || (diff > 2))
      {
        logger(Logging::WARNING) << "Daemon is not synchronized";
        return make_error_code(CryptoNote::error::DAEMON_NOT_SYNCED);
      }

      validateAddresses(request.sourceAddresses, currency, logger);
      validateAddresses(collectDestinationAddresses(request.transfers), currency, logger);
      std::vector<PaymentService::WalletRpcMessage> messages = collectMessages(request.transfers);
      if (!request.changeAddress.empty())
      {
        validateAddresses({request.changeAddress}, currency, logger);
      }

      CryptoNote::TransactionParameters sendParams;
      if (!request.paymentId.empty())
      {
        addPaymentIdToExtra(request.paymentId, sendParams.extra);
      }
      else
      {
        sendParams.extra = Common::asString(Common::fromHex(request.extra));
      }

      if (paysSubaddressWithPaymentId(currency, request.transfers, sendParams.extra))
      {
        logger(Logging::WARNING) << "Payment ID cannot be combined with a funsa subaddress destination";
        return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_PAYMENT_ID_FORMAT);
      }

      sendParams.sourceAddresses = request.sourceAddresses;
      sendParams.destinations = convertWalletRpcOrdersToWalletOrders(request.transfers);
      sendParams.messages = convertWalletRpcMessagesToWalletMessages(messages);
      sendParams.fee = currency.minimumFee();
      // Mainnet: enforce V10 minimum decoy count (8).
      // Testnet: force mixIn=0 until the decoy/ring pool is large enough
      // (avoids MIXIN_COUNT_TOO_BIG on fresh chains). Raise again when pool grows.
      if (currency.isTestnet()) {
        sendParams.mixIn = 0;
        logger(Logging::INFO) << "testnet sendTransaction: mixIn=0 (decoy-pool bootstrap)";
      } else {
        sendParams.mixIn = std::max<uint64_t>(request.anonymity, parameters::MIN_TX_MIXIN_SIZE_V10);
      }
      sendParams.unlockTimestamp = request.unlockTime;
      sendParams.changeDestination = request.changeAddress;

      Crypto::SecretKey transactionSK;
      size_t transactionId = wallet.transfer(sendParams, transactionSK);
      transactionHash = Common::podToHex(wallet.getTransaction(transactionId).hash);
      transactionSecretKey = Common::podToHex(transactionSK);
      logger(Logging::DEBUGGING) << "Transaction " << transactionHash << " has been sent";
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while sending transaction: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while sending transaction: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }



  std::error_code WalletService::createDelayedTransaction(const CreateDelayedTransaction::Request &request, std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);

      uint64_t knownBlockCount = node.getKnownBlockCount();
      uint64_t localBlockCount = node.getLocalBlockCount();
      uint64_t diff = knownBlockCount - localBlockCount;
      if ((localBlockCount == 0) || (diff > 2))
      {
        logger(Logging::WARNING) << "Daemon is not synchronized";
        return make_error_code(CryptoNote::error::DAEMON_NOT_SYNCED);
      }

      validateAddresses(request.addresses, currency, logger);
      validateAddresses(collectDestinationAddresses(request.transfers), currency, logger);
      std::vector<PaymentService::WalletRpcMessage> messages = collectMessages(request.transfers);
      if (!request.changeAddress.empty())
      {
        validateAddresses({request.changeAddress}, currency, logger);
      }

      CryptoNote::TransactionParameters sendParams;
      if (!request.paymentId.empty())
      {
        addPaymentIdToExtra(request.paymentId, sendParams.extra);
      }
      else
      {
        sendParams.extra = Common::asString(Common::fromHex(request.extra));
      }

      if (paysSubaddressWithPaymentId(currency, request.transfers, sendParams.extra))
      {
        logger(Logging::WARNING) << "Payment ID cannot be combined with a funsa subaddress destination";
        return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_PAYMENT_ID_FORMAT);
      }

      sendParams.sourceAddresses = request.addresses;
      sendParams.destinations = convertWalletRpcOrdersToWalletOrders(request.transfers);
      sendParams.messages = convertWalletRpcMessagesToWalletMessages(messages);
      sendParams.fee = request.fee;
      // Same policy as sendTransaction: testnet bootstrap mixIn=0.
      if (currency.isTestnet()) {
        sendParams.mixIn = 0;
      } else {
        sendParams.mixIn = std::max<uint64_t>(request.anonymity, parameters::MIN_TX_MIXIN_SIZE_V10);
      }
      sendParams.unlockTimestamp = request.unlockTime;
      sendParams.changeDestination = request.changeAddress;

      size_t transactionId = wallet.makeTransaction(sendParams);
      transactionHash = Common::podToHex(wallet.getTransaction(transactionId).hash);
      logger(Logging::DEBUGGING) << "Delayed transaction " << transactionHash << " has been created";
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while creating delayed transaction: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while creating delayed transaction: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::createIntegratedAddress(const CreateIntegrated::Request &request, std::string &integrated_address)
  {
    std::string payment_id_str = request.payment_id;
    std::string address_str = request.address;

    uint64_t prefix;
    CryptoNote::AccountPublicAddress addr;

    /* Get the spend and view public keys from the address */
    const bool valid = CryptoNote::parseAccountAddressString(prefix,
                                                             addr,
                                                             address_str);
    if (!valid) {
      return make_error_code(CryptoNote::error::BAD_ADDRESS);
    }
    if (prefix == CryptoNote::parameters::CRYPTONOTE_SUBADDRESS_BASE58_PREFIX ||
        prefix == CryptoNote::CRYPTONOTE_SUBADDRESS_BASE58_PREFIX_TESTNET) {
      return make_error_code(CryptoNote::error::BAD_ADDRESS);
    }

    CryptoNote::BinaryArray ba;
    CryptoNote::toBinaryArray(addr, ba);
    std::string keys = Common::asString(ba);

    logger(Logging::INFO) << "keys:" + keys;

    /* Create the integrated address the same way you make a public address */
    integrated_address = Tools::Base58::encode_addr(
        CryptoNote::parameters::CRYPTONOTE_PUBLIC_ADDRESS_BASE58_PREFIX,
        payment_id_str + keys);

    return std::error_code();
  }

  std::error_code WalletService::splitIntegratedAddress(const SplitIntegrated::Request &request, std::string &address, std::string &payment_id)
  {
    std::string integrated_address_str = request.integrated_address;

    /* Check that the integrated address the correct length */
    if (integrated_address_str.length() != 186)
    {
      return make_error_code(CryptoNote::error::BAD_INTEGRATED_ADDRESS);
    }

    /* Decode the address and extract the payment id */
    std::string decoded;
    uint64_t prefix;
    if (Tools::Base58::decode_addr(integrated_address_str, prefix, decoded))
    {
      payment_id = decoded.substr(0, 64);
    }

    /* Check if the prefix is correct */
    if (prefix != CryptoNote::parameters::CRYPTONOTE_PUBLIC_ADDRESS_BASE58_PREFIX)
    {
      return make_error_code(CryptoNote::error::BAD_PREFIX);
    }

    /* Create the address from the public keys */
    std::string keys = decoded.substr(64, 192);
    CryptoNote::AccountPublicAddress addr;
    CryptoNote::BinaryArray ba = Common::asBinaryArray(keys);

    /* Make sure the address is valid */
    if (!CryptoNote::fromBinaryArray(addr, ba))
    {
      return make_error_code(CryptoNote::error::BAD_ADDRESS);
    }

    /* Build the address */
    address = CryptoNote::getAccountAddressAsStr(prefix, addr);

    return std::error_code();
  }

  std::error_code WalletService::getDelayedTransactionHashes(std::vector<std::string> &transactionHashes)
  {
    try
    {
      System::EventLock lk(readyEvent);

      std::vector<size_t> transactionIds = wallet.getDelayedTransactionIds();
      transactionHashes.reserve(transactionIds.size());

      for (auto id : transactionIds)
      {
        transactionHashes.emplace_back(Common::podToHex(wallet.getTransaction(id).hash));
      }
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting delayed transaction hashes: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting delayed transaction hashes: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::deleteDelayedTransaction(const std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);

      parseHash(transactionHash, logger); //validate transactionHash parameter

      auto idIt = transactionIdIndex.find(transactionHash);
      if (idIt == transactionIdIndex.end())
      {
        return make_error_code(CryptoNote::error::WalletServiceErrorCode::OBJECT_NOT_FOUND);
      }

      size_t transactionId = idIt->second;
      wallet.rollbackUncommitedTransaction(transactionId);

      logger(Logging::DEBUGGING) << "Delayed transaction " << transactionHash << " has been canceled";
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while deleting delayed transaction hashes: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while deleting delayed transaction hashes: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::sendDelayedTransaction(const std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);

      parseHash(transactionHash, logger); //validate transactionHash parameter

      auto idIt = transactionIdIndex.find(transactionHash);
      if (idIt == transactionIdIndex.end())
      {
        return make_error_code(CryptoNote::error::WalletServiceErrorCode::OBJECT_NOT_FOUND);
      }

      size_t transactionId = idIt->second;
      wallet.commitTransaction(transactionId);

      logger(Logging::DEBUGGING) << "Delayed transaction " << transactionHash << " has been sent";
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while sending delayed transaction hashes: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while sending delayed transaction hashes: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getUnconfirmedTransactionHashes(const std::vector<std::string> &addresses, std::vector<std::string> &transactionHashes)
  {
    try
    {
      System::EventLock lk(readyEvent);

      validateAddresses(addresses, currency, logger);

      std::vector<CryptoNote::WalletTransactionWithTransfers> transactions = wallet.getUnconfirmedTransactions();

      TransactionsInBlockInfoFilter transactionFilter(addresses, "");

      for (const auto &transaction : transactions)
      {
        if (transactionFilter.checkTransaction(transaction))
        {
          transactionHashes.emplace_back(Common::podToHex(transaction.transaction.hash));
        }
      }
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Error while getting unconfirmed transaction hashes: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Error while getting unconfirmed transaction hashes: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }

    return std::error_code();
  }

  std::error_code WalletService::getStatus(
        uint32_t &blockCount,
        uint32_t &knownBlockCount,
        std::string &lastBlockHash,
        uint32_t &peerCount,
        uint32_t &depositCount,
        uint32_t &transactionCount,
        uint32_t &addressCount)
    {
      try
      {
        System::EventLock lk(readyEvent);

        auto estimateResult = fusionManager.estimate(1000000, {});
        knownBlockCount = node.getKnownBlockCount();
        peerCount = static_cast<uint32_t>(node.getPeerCount());
        blockCount = wallet.getBlockCount();
        depositCount = static_cast<uint32_t>(wallet.getWalletDepositCount());
        transactionCount = static_cast<uint32_t>(wallet.getTransactionCount());
        addressCount = static_cast<uint32_t>(wallet.getAddressCount());
        auto lastHashes = wallet.getBlockHashes(blockCount - 1, 1);
        lastBlockHash = Common::podToHex(lastHashes.back());
      }
        catch (std::system_error &x)
        {
          logger(Logging::WARNING) << "Error while getting status: " << x.what();
          return x.code();
        }
        catch (std::exception &x)
      {
        logger(Logging::WARNING) << "Error while getting status: " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
  }

    /* Create a new deposit for the wallet address specified. */
    std::error_code WalletService::createDeposit(
        uint64_t amount,
        uint64_t term,
        std::string sourceAddress,
        std::string & transactionHash)
    {

      try
      {

        uint64_t knownBlockCount = node.getKnownBlockCount();
        uint64_t localBlockCount = node.getLocalBlockCount();
        uint64_t diff = knownBlockCount - localBlockCount;
        if ((localBlockCount == 0) || (diff > 2))
        {
          logger(Logging::WARNING) << "Daemon is not synchronized";
          return make_error_code(CryptoNote::error::DAEMON_NOT_SYNCED);
        }

        System::EventLock lk(readyEvent);

        /* Validate the source addresse if it is are not empty */
        if (!sourceAddress.empty())
        {
          validateAddresses({sourceAddress}, currency, logger);
        }

        /* Now validate the deposit term and the amount */

        /* Check if this is a FOREVER term (burn deposit) */
        bool isForeverTerm = (term == CryptoNote::parameters::HEAT_TERM);

        if (!isForeverTerm) {
          /* For regular deposits, validate term constraints */

          /* Use testnet or mainnet term limits */
          bool isTestnet = this->currency.isTestnet();
          uint32_t min_term = isTestnet ? CryptoNote::parameters::TESTNET_DEPOSIT_MIN_TERM : CryptoNote::parameters::DEPOSIT_MIN_TERM;
          uint32_t max_term = isTestnet ? CryptoNote::parameters::TESTNET_DEPOSIT_MAX_TERM : CryptoNote::parameters::DEPOSIT_MAX_TERM;

          /* Deposits should be either min_term, max_term, or FOREVER */
          bool isValidTerm = (term == min_term ||
                             term == max_term ||
                             term == CryptoNote::parameters::HEAT_TERM);

          if (!isValidTerm) {
            return make_error_code(CryptoNote::error::DEPOSIT_WRONG_TERM);
          }

          /* The minimum term should be min_term */
          if (term < min_term) {
            return make_error_code(CryptoNote::error::DEPOSIT_TERM_TOO_SMALL);
          }

          /* Current deposit rates are for a maximum term of max_term */
          if (term > max_term) {
            return make_error_code(CryptoNote::error::DEPOSIT_TERM_TOO_BIG);
          }
        }

        /* Determine minimum amount based on deposit type */
        uint64_t minAmount;
        bool isBurnDeposit = (term == CryptoNote::parameters::HEAT_TERM);
        if (isBurnDeposit) {
          /* Burn deposits (FOREVER term) use lower minimum: 0.8 XFG */
          minAmount = CryptoNote::parameters::BURN_DEPOSIT_MIN_AMOUNT;
        } else {
          /* Yield deposits (0x07) use lower minimum: 8 XFG (no maximum) */
          minAmount = CryptoNote::parameters::DEPOSIT_MIN_AMOUNT;
        }

        /* Validate minimum deposit amount */
        if (amount < minAmount)
        {
          return make_error_code(CryptoNote::error::DEPOSIT_AMOUNT_TOO_SMALL);
        }

        /* Create or send the deposit */
        wallet.createDeposit(amount, term, sourceAddress, sourceAddress, transactionHash);

        // Staged unlock removed — deposits are straightforward term-locked CDs.
      }

      catch (std::system_error &x)
      {
        logger(Logging::WARNING) << "Error: " << x.what();
        return x.code();
      }
      catch (std::exception &x)
      {
        logger(Logging::WARNING) << "Error : " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
    }

    std::error_code WalletService::withdrawDeposit(
        uint64_t depositId,
        std::string & transactionHash)

    {
      try
      {
        uint64_t knownBlockCount = node.getKnownBlockCount();
        uint64_t localBlockCount = node.getLocalBlockCount();
        uint64_t diff = knownBlockCount - localBlockCount;
        if ((localBlockCount == 0) || (diff > 2))
        {
          logger(Logging::WARNING) << "Daemon is not synchronized";
          return make_error_code(CryptoNote::error::DAEMON_NOT_SYNCED);
        }

        System::EventLock lk(readyEvent);
        wallet.withdrawDeposit(depositId, transactionHash);
      }
      catch (std::system_error &x)
      {
        logger(Logging::WARNING) << "Error: " << x.what();
        return x.code();
      }
      catch (std::exception &x)
      {
        logger(Logging::WARNING) << "Error : " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
    }

    /* Create and send a deposit to another wallet address, the deposit then will appear in their
   wallet upon confirmation. */
    std::error_code WalletService::giftDeposit(
        uint64_t amount,
        uint64_t term,
        std::string sourceAddress,
        std::string destinationAddress,
        std::string & transactionHash)
    {
      try
      {
        System::EventLock lk(readyEvent);

        /* Validate both the source and destination addresses
         if they are not empty */

        if (!sourceAddress.empty())
        {
          validateAddresses({sourceAddress}, currency, logger);
        }

        if (!destinationAddress.empty())
        {
          validateAddresses({destinationAddress}, currency, logger);
        }

        /* Now validate the deposit term and the amount */

        /* Check if this is a FOREVER term (burn deposit) */
        bool isForeverTerm = (term == CryptoNote::parameters::HEAT_TERM);

        if (!isForeverTerm) {
          /* For regular deposits, validate term constraints */

          /* Use testnet or mainnet term limits */
          bool isTestnet = this->currency.isTestnet();
          uint32_t min_term = isTestnet ? CryptoNote::parameters::TESTNET_DEPOSIT_MIN_TERM : CryptoNote::parameters::DEPOSIT_MIN_TERM;
          uint32_t max_term = isTestnet ? CryptoNote::parameters::TESTNET_DEPOSIT_MAX_TERM : CryptoNote::parameters::DEPOSIT_MAX_TERM;

          if (term < min_term)
          {
            return make_error_code(CryptoNote::error::DEPOSIT_TERM_TOO_SMALL);
          }

          if (term > max_term)
          {
            return make_error_code(CryptoNote::error::DEPOSIT_TERM_TOO_BIG);
          }
        }

        /* Determine minimum amount based on deposit type */
        uint64_t minAmount;
        bool isBurnDeposit = (term == CryptoNote::parameters::HEAT_TERM);
        if (isBurnDeposit) {
          /* Burn deposits (FOREVER term) use lower minimum: 0.8 XFG */
          minAmount = CryptoNote::parameters::BURN_DEPOSIT_MIN_AMOUNT;
        } else {
          /* Yield deposits (0x07) use lower minimum: 8 XFG (no maximum) */
          minAmount = CryptoNote::parameters::DEPOSIT_MIN_AMOUNT;
        }

        /* Validate minimum deposit amount */
        if (amount < minAmount)
        {
          return make_error_code(CryptoNote::error::DEPOSIT_AMOUNT_TOO_SMALL);
        }

        /* Create and send the deposit */
        wallet.createDeposit(amount, term, sourceAddress, destinationAddress, transactionHash);
      }

      catch (std::system_error &x)
      {
        logger(Logging::WARNING) << "Error: " << x.what();
        return x.code();
      }
      catch (std::exception &x)
      {
        logger(Logging::WARNING) << "Error : " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      return std::error_code();
    }

    std::error_code WalletService::getMessagesFromExtra(const std::string &extra, std::vector<std::string> &messages)
    {
      try
      {
        System::EventLock lk(readyEvent);

        std::vector<uint8_t> extraBin = Common::fromHex(extra);
        Crypto::PublicKey publicKey = CryptoNote::getTransactionPublicKeyFromExtra(extraBin);
        messages.clear();
        for (size_t i = 0; i < wallet.getAddressCount(); ++i)
        {
          const std::string address = wallet.getAddress(i);
          Crypto::SecretKey secretKey = wallet.getAddressSpendKey(address).secretKey;
          std::vector<std::string> m = CryptoNote::get_messages_from_extra(extraBin, CryptoNote::messageTransactionKey(extraBin, publicKey, isSubaddressString(currency, address)), &secretKey);
          messages.insert(std::end(messages), std::begin(m), std::end(m));
        }
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING) << "getMessagesFromExtra warning: " << e.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
    }

    void WalletService::refresh()
    {
      try
      {
        logger(Logging::DEBUGGING) << "Refresh is started";
        for (;;)
        {
          auto event = wallet.getEvent();
          if (event.type == CryptoNote::TRANSACTION_CREATED)
          {
            size_t transactionId = event.transactionCreated.transactionIndex;
            transactionIdIndex.emplace(Common::podToHex(wallet.getTransaction(transactionId).hash), transactionId);
          }
          else if (event.type == CryptoNote::SYNC_COMPLETED)
          {
            withdrawEndedLimitOrders();
          }
        }
      }
      catch (std::system_error &e)
      {
        logger(Logging::DEBUGGING) << "refresh is stopped: " << e.what();
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "exception thrown in refresh(): " << e.what();
      }
    }

    std::error_code WalletService::estimateFusion(uint64_t threshold, const std::vector<std::string> &addresses,
                                                  uint32_t &fusionReadyCount, uint32_t &totalOutputCount)
    {

      uint64_t knownBlockCount = node.getKnownBlockCount();
      uint64_t localBlockCount = node.getLocalBlockCount();
      uint64_t diff = knownBlockCount - localBlockCount;
      if ((localBlockCount == 0) || (diff > 2))
      {
        logger(Logging::WARNING) << "Daemon is not synchronized";
        return make_error_code(CryptoNote::error::DAEMON_NOT_SYNCED);
      }

      try
      {
        System::EventLock lk(readyEvent);

        validateAddresses(addresses, currency, logger);

        auto estimateResult = fusionManager.estimate(threshold, addresses);
        fusionReadyCount = static_cast<uint32_t>(estimateResult.fusionReadyCount);
        totalOutputCount = static_cast<uint32_t>(estimateResult.totalOutputCount);
      }
      catch (std::system_error &x)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Failed to estimate number of fusion outputs: " << x.what();
        return x.code();
      }
      catch (std::exception &x)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Failed to estimate number of fusion outputs: " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
    }

    std::error_code WalletService::sendFusionTransaction(uint64_t threshold, uint32_t anonymity, const std::vector<std::string> &addresses,
                                                         const std::string &destinationAddress, std::string &transactionHash)
    {
      try
      {
        System::EventLock lk(readyEvent);

        uint64_t knownBlockCount = node.getKnownBlockCount();
        uint64_t localBlockCount = node.getLocalBlockCount();
        uint64_t diff = knownBlockCount - localBlockCount;
        if ((localBlockCount == 0) || (diff > 2))
        {
          logger(Logging::WARNING) << "Daemon is not synchronized";
          return make_error_code(CryptoNote::error::DAEMON_NOT_SYNCED);
        }

        validateAddresses(addresses, currency, logger);
        if (!destinationAddress.empty())
        {
          validateAddresses({destinationAddress}, currency, logger);
        }

        size_t transactionId = fusionManager.createFusionTransaction(threshold, 0, addresses, destinationAddress);
        transactionHash = Common::podToHex(wallet.getTransaction(transactionId).hash);

        logger(Logging::INFO) << "Fusion transaction " << transactionHash << " has been sent";
      }
      catch (std::system_error &x)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while sending fusion transaction: " << x.what();
        return x.code();
      }
      catch (std::exception &x)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while sending fusion transaction: " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
    }

    void WalletService::reset()
    {
      wallet.save(CryptoNote::WalletSaveLevel::SAVE_KEYS_ONLY);
      wallet.stop();
      wallet.shutdown();
      inited = false;
      refreshContext.wait();

      wallet.start();
      init();
    }

    void WalletService::replaceWithNewWallet(const Crypto::SecretKey &viewSecretKey)
    {
      wallet.stop();
      wallet.shutdown();
      inited = false;
      refreshContext.wait();

      transactionIdIndex.clear();

      size_t i = 0;
      for (;;)
      {
        boost::system::error_code ec;
        std::string backup = config.walletFile + ".backup";
        if (i != 0)
        {
          backup += "." + std::to_string(i);
        }

        if (!boost::filesystem::exists(backup))
        {
          boost::filesystem::rename(config.walletFile, backup);
          logger(Logging::DEBUGGING) << "Walletd file '" << config.walletFile << "' backed up to '" << backup << '\'';
          break;
        }
      }

      wallet.start();
      wallet.initializeWithViewKey(config.walletFile, config.walletPassword, viewSecretKey);
      inited = true;
    }

    std::error_code WalletService::replaceWithNewWallet(const std::string &viewSecretKeyText)
    {
      try
      {
        System::EventLock lk(readyEvent);

        Crypto::SecretKey viewSecretKey;
        if (!Common::podFromHex(viewSecretKeyText, viewSecretKey))
        {
          logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Cannot restore view secret key: <redacted>";
          return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_KEY_FORMAT);
        }

        Crypto::PublicKey viewPublicKey;
        if (!Crypto::secret_key_to_public_key(viewSecretKey, viewPublicKey))
        {
          logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Cannot derive view public key, wrong secret key: <redacted>";
          return make_error_code(CryptoNote::error::WalletServiceErrorCode::WRONG_KEY_FORMAT);
        }

        replaceWithNewWallet(viewSecretKey);
        logger(Logging::INFO, Logging::BRIGHT_WHITE) << "The container has been replaced";
      }
      catch (std::system_error &x)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while replacing container: " << x.what();
        return x.code();
      }
      catch (std::exception &x)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error while replacing container: " << x.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }

      return std::error_code();
    }

    std::vector<CryptoNote::TransactionsInBlockInfo> WalletService::getTransactions(const Crypto::Hash &blockHash, size_t blockCount) const
    {
      std::vector<CryptoNote::TransactionsInBlockInfo> result = wallet.getTransactions(blockHash, blockCount);
      if (result.empty())
      {
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::OBJECT_NOT_FOUND));
      }

      return result;
    }

    std::vector<CryptoNote::TransactionsInBlockInfo> WalletService::getTransactions(uint32_t firstBlockIndex, size_t blockCount) const
    {
      std::vector<CryptoNote::TransactionsInBlockInfo> result = wallet.getTransactions(firstBlockIndex, blockCount);
      if (result.empty())
      {
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::OBJECT_NOT_FOUND));
      }

      return result;
    }

    std::vector<CryptoNote::DepositsInBlockInfo> WalletService::getDeposits(const Crypto::Hash &blockHash, size_t blockCount) const
    {
      std::vector<CryptoNote::DepositsInBlockInfo> result = wallet.getDeposits(blockHash, blockCount);
      if (result.empty())
      {
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::OBJECT_NOT_FOUND));
      }

      return result;
    }

    std::vector<CryptoNote::DepositsInBlockInfo> WalletService::getDeposits(uint32_t firstBlockIndex, size_t blockCount) const
    {
      std::vector<CryptoNote::DepositsInBlockInfo> result = wallet.getDeposits(firstBlockIndex, blockCount);
      if (result.empty())
      {
        throw std::system_error(make_error_code(CryptoNote::error::WalletServiceErrorCode::OBJECT_NOT_FOUND));
      }

      return result;
    }

    std::vector<TransactionHashesInBlockRpcInfo> WalletService::getRpcTransactionHashes(const Crypto::Hash &blockHash, size_t blockCount, const TransactionsInBlockInfoFilter &filter) const
    {
      std::vector<CryptoNote::TransactionsInBlockInfo> allTransactions = getTransactions(blockHash, blockCount);
      std::vector<CryptoNote::TransactionsInBlockInfo> filteredTransactions = filterTransactions(allTransactions, filter);
      return convertTransactionsInBlockInfoToTransactionHashesInBlockRpcInfo(filteredTransactions);
    }

    std::vector<TransactionHashesInBlockRpcInfo> WalletService::getRpcTransactionHashes(uint32_t firstBlockIndex, size_t blockCount, const TransactionsInBlockInfoFilter &filter) const
    {
      std::vector<CryptoNote::TransactionsInBlockInfo> allTransactions = getTransactions(firstBlockIndex, blockCount);
      std::vector<CryptoNote::TransactionsInBlockInfo> filteredTransactions = filterTransactions(allTransactions, filter);
      return convertTransactionsInBlockInfoToTransactionHashesInBlockRpcInfo(filteredTransactions);
    }

    std::vector<TransactionsInBlockRpcInfo> WalletService::getRpcTransactions(const Crypto::Hash &blockHash, size_t blockCount, const TransactionsInBlockInfoFilter &filter) const
    {
      uint32_t knownBlockCount = node.getKnownBlockCount();
      std::vector<CryptoNote::TransactionsInBlockInfo> allTransactions = getTransactions(blockHash, blockCount);
      std::vector<CryptoNote::TransactionsInBlockInfo> filteredTransactions = filterTransactions(allTransactions, filter);
      return convertTransactionsInBlockInfoToTransactionsInBlockRpcInfo(filteredTransactions, knownBlockCount, wallet);
    }

    std::vector<TransactionsInBlockRpcInfo> WalletService::getRpcTransactions(uint32_t firstBlockIndex, size_t blockCount, const TransactionsInBlockInfoFilter &filter) const
    {
      uint32_t knownBlockCount = node.getKnownBlockCount();
      std::vector<CryptoNote::TransactionsInBlockInfo> allTransactions = getTransactions(firstBlockIndex, blockCount);
      std::vector<CryptoNote::TransactionsInBlockInfo> filteredTransactions = filterTransactions(allTransactions, filter);
      return convertTransactionsInBlockInfoToTransactionsInBlockRpcInfo(filteredTransactions, knownBlockCount, wallet);
    }

    // Money supply stats - simplified
    std::error_code WalletService::getMoneySupplyStats(GetMoneySupplyStats::Response &response)
    {
      try
      {
        response.baseMoneySupply = currency.getBaseMoneySupply();
        response.ethereal_xfg = currency.getEternalFlame();
        response.burnPercentage = currency.getBurnPercentage();

        return std::error_code();
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting money supply stats: " << e.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
    }

    std::error_code WalletService::getBaseMoneySupply(uint64_t &baseMoneySupply)
    {
      try
      {
        baseMoneySupply = currency.getBaseMoneySupply();
        return std::error_code();
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting base money supply: " << e.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
    }

    // Removed getCirculatingSupply - no longer needed

    std::error_code WalletService::getCirculatingSupply(uint64_t &circulatingSupply)
    {
      try
      {
        // Calculate circulating supply using base money supply and ethernal XFG
        uint64_t baseTotalSupply = currency.getBaseMoneySupply();
        uint64_t ethereal_xfg = currency.getEternalFlame();
        uint64_t currentDepositAmount = wallet.getLockedDepositBalance();

        uint64_t realTotalSupply = baseTotalSupply - ethereal_xfg;
        uint64_t totalDepositAmount = currentDepositAmount - ethereal_xfg;
        circulatingSupply = realTotalSupply - totalDepositAmount;

        return std::error_code();
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting circulating supply: " << e.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
    }

    std::error_code WalletService::getEternalFlame(uint64_t &ethereal_xfg)
    {
      try
      {
        ethereal_xfg = currency.getEternalFlame();
        return std::error_code();
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting total burned XFG: " << e.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
    }


    std::error_code WalletService::getBurnPercentage(double &burnPercentage)
    {
      try
      {
        burnPercentage = currency.getBurnPercentage();
        return std::error_code();
      }
      catch (std::exception &e)
      {
        logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting burn percentage: " << e.what();
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
    }

  std::error_code WalletService::storeBurnDepositSecret(
      const std::string& transactionHash,
      const Crypto::SecretKey& secret,
      uint64_t amount,
      const std::vector<uint8_t>& metadata) {

    try {
      // Store burn deposit secret locally in wallet (never on blockchain)
      // Note: This requires casting to WalletGreen to access burn deposit methods
      auto& walletGreen = static_cast<CryptoNote::WalletGreen&>(wallet);
      walletGreen.addBurnDepositSecret(transactionHash, secret, amount, metadata);
      return std::error_code();
    } catch (std::exception& e) {
      logger(Logging::WARNING) << "Error storing burn deposit secret: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::error_code WalletService::getBurnDepositSecret(
      const std::string& transactionHash,
      Crypto::SecretKey& secret,
      uint64_t& amount,
      std::vector<uint8_t>& metadata) {

    try {
      auto& walletGreen = static_cast<CryptoNote::WalletGreen&>(wallet);
      bool found = walletGreen.getBurnDepositSecret(transactionHash, secret, amount, metadata);
      if (!found) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      return std::error_code();
    } catch (std::exception& e) {
      logger(Logging::WARNING) << "Error retrieving burn deposit secret: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::string WalletService::getDefaultWalletPath() {
    // Return the default wallet directory path
    // This should match the wallet file location
    return config.walletFile.substr(0, config.walletFile.find_last_of("/\\"));
  }



  // Dynamic Supply Methods Implementation
  std::error_code WalletService::getBaseTotalSupply(GetBaseTotalSupply::Response &response)
  {
    try
    {
      // baseTotalSupply = All XFG created (base money supply)
      response.baseTotalSupply = currency.getBaseMoneySupply();

      // Format amount for display
      response.formattedAmount = formatAmount(response.baseTotalSupply);

      return std::error_code();
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting base total supply: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::error_code WalletService::getRealTotalSupply(GetRealTotalSupply::Response &response)
  {
    try
    {
      // realTotalSupply = baseTotalSupply - ethereal_xfg
      uint64_t baseTotalSupply = currency.getBaseMoneySupply();
      uint64_t ethereal_xfg = currency.getEternalFlame();

      response.baseTotalSupply = baseTotalSupply;
      response.ethereal_xfg = ethereal_xfg;
      response.realTotalSupply = baseTotalSupply - ethereal_xfg;

      // Format amount for display
      response.formattedAmount = formatAmount(response.realTotalSupply);

      return std::error_code();
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting real total supply: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::error_code WalletService::getTotalDepositAmount(GetTotalDepositAmount::Response &response)
  {
    try
    {
      // totalDepositAmount = currentAmount in deposits - ethereal_xfg
      uint64_t currentDepositAmount = wallet.getLockedDepositBalance();
      uint64_t ethereal_xfg = currency.getEternalFlame();

      response.currentDepositAmount = currentDepositAmount;
      response.ethereal_xfg = ethereal_xfg;
      response.totalDepositAmount = currentDepositAmount - ethereal_xfg;

      // Format amount for display
      response.formattedAmount = formatAmount(response.totalDepositAmount);

      return std::error_code();
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting total deposit amount: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::error_code WalletService::getCirculatingSupply(GetCirculatingSupply::Response &response)
  {
    try
    {
      // circulatingSupply = realTotalSupply - totalDepositAmount
      uint64_t baseTotalSupply = currency.getBaseMoneySupply();
      uint64_t ethereal_xfg = currency.getEternalFlame();
      uint64_t currentDepositAmount = wallet.getLockedDepositBalance();

      uint64_t realTotalSupply = baseTotalSupply - ethereal_xfg;
      uint64_t totalDepositAmount = currentDepositAmount - ethereal_xfg;
      uint64_t circulatingSupply = realTotalSupply - totalDepositAmount;

      response.realTotalSupply = realTotalSupply;
      response.totalDepositAmount = totalDepositAmount;
      response.circulatingSupply = circulatingSupply;

      // Format amount for display
      response.formattedAmount = formatAmount(response.circulatingSupply);

      return std::error_code();
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting circulating supply: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::error_code WalletService::getEternalFlame(GetEthernalXFG::Response &response)
  {
    try
    {
      // ethereal_xfg = Total burned XFG
      response.ethereal_xfg = currency.getEternalFlame();

      // Format amount for display
      response.formattedAmount = formatAmount(response.ethereal_xfg);

      return std::error_code();
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting total burned XFG: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::error_code WalletService::getDynamicSupplyOverview(GetDynamicSupplyOverview::Response &response)
  {
    try
    {
      // Get all supply components
      uint64_t baseTotalSupply = currency.getBaseMoneySupply();
      uint64_t ethereal_xfg = currency.getEternalFlame();
      uint64_t currentDepositAmount = wallet.getLockedDepositBalance();

      // Calculate derived values
      uint64_t realTotalSupply = baseTotalSupply - ethereal_xfg;
      uint64_t totalDepositAmount = currentDepositAmount - ethereal_xfg;
      uint64_t circulatingSupply = realTotalSupply - totalDepositAmount;

      // Set raw values
      response.baseTotalSupply = baseTotalSupply;
      response.realTotalSupply = realTotalSupply;
      response.totalDepositAmount = totalDepositAmount;
      response.circulatingSupply = circulatingSupply;
      response.ethereal_xfg = ethereal_xfg;
      response.currentDepositAmount = currentDepositAmount;

      // Format amounts for display
      response.baseTotalSupplyFormatted = formatAmount(baseTotalSupply);
      response.realTotalSupplyFormatted = formatAmount(realTotalSupply);
      response.totalDepositAmountFormatted = formatAmount(totalDepositAmount);
      response.circulatingSupplyFormatted = formatAmount(circulatingSupply);
      response.ethereal_xfgFormatted = formatAmount(ethereal_xfg);
      response.currentDepositAmountFormatted = formatAmount(currentDepositAmount);

      // Calculate percentages
      response.burnPercentage = (baseTotalSupply > 0) ? (ethereal_xfg * 100.0 / baseTotalSupply) : 0.0;
      response.depositPercentage = (realTotalSupply > 0) ? (totalDepositAmount * 100.0 / realTotalSupply) : 0.0;
      response.circulatingPercentage = (realTotalSupply > 0) ? (circulatingSupply * 100.0 / realTotalSupply) : 0.0;

      return std::error_code();
    }
    catch (std::exception &e)
    {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Error getting dynamic supply overview: " << e.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
  }

  std::string WalletService::formatAmount(uint64_t amount)
  {
    // Convert atomic units to XFG with 8 decimal places
    double xfgAmount = static_cast<double>(amount) / 100000000.0;

    std::stringstream ss;
    ss << std::fixed << std::setprecision(8) << xfgAmount << " XFG";
    return ss.str();
  }

  std::error_code WalletService::mintHeatV10(
      uint64_t xfgBurned,
      uint64_t heatMinted,
      uint64_t mixin,
      std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      uint64_t fee = currency.minimumFee();
      wallet.mintHeatV10(xfgBurned, heatMinted, fee, mixin, transactionHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Failed to mint HEAT: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Failed to mint HEAT: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::sendHeatV10(
      const std::string &recipient,
      uint64_t amount,
      uint64_t mixin,
      std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      uint64_t fee = currency.minimumFee();
      wallet.sendHeatV10(recipient, amount, fee, mixin, transactionHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Failed to send HEAT: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Failed to send HEAT: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::heatDeposit(
      uint64_t amount,
      uint32_t termEpochs,
      uint64_t bankingFee,
      uint64_t mixin,
      const std::string &/*sourceAddress*/,
      std::string &transactionHash)
  {
    // Spend unlocked HEAT (HEAT_TERM) → finite-term HEAT CD. Must NOT use createDeposit
    // (createDeposit spends XFG and enforces DEPOSIT_MIN_TERM block terms).
    if (amount == 0 || termEpochs == 0) {
      return make_error_code(CryptoNote::error::WRONG_PARAMETERS);
    }
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      uint64_t fee = currency.minimumFee();
      green->heatDepositV10(amount, termEpochs, bankingFee, fee, mixin, transactionHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "heat_deposit failed: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "heat_deposit failed: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::ammSwap(
      uint8_t direction,
      uint64_t inputAmount,
      uint64_t expectedOutput,
      uint64_t minOutput,
      uint64_t mixin,
      std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      uint64_t fee = currency.minimumFee();
      green->ammSwapV10(direction, inputAmount, expectedOutput, minOutput, fee, mixin, transactionHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Failed amm_swap: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Failed amm_swap: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::placeLimitOrder(
      uint8_t side,
      uint64_t amount,
      uint64_t targetPrice,
      uint32_t expiration,
      uint64_t mixin,
      std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      uint64_t fee = currency.minimumFee();
      green->placeLimitOrderV13(side, amount, targetPrice, expiration, fee, mixin, transactionHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Failed place_limit_order: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Failed place_limit_order: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::cancelLimitOrder(
      const std::string &orderIdHex,
      uint64_t mixin,
      bool stopOnly,
      std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      Crypto::Hash orderId{};
      if (!Common::podFromHex(orderIdHex, orderId)) {
        return make_error_code(CryptoNote::error::WRONG_PARAMETERS);
      }
      uint64_t fee = currency.minimumFee();
      green->cancelLimitOrderV13(orderId, fee, mixin, transactionHash, stopOnly);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "Failed cancel_limit_order: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "Failed cancel_limit_order: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  std::error_code WalletService::getLimitOrders(std::vector<GetLimitOrders::LimitOrderInfo> &orders)
  {
    try
    {
      System::EventLock lk(readyEvent);
      std::vector<CryptoNote::INode::LimitDepositRpcEntry> all;
      std::error_code ec = node.getLimitDeposits(all);
      if (ec) {
        // Soft-fail empty book if daemon lacks endpoint
        logger(Logging::WARNING) << "getLimitDeposits failed: " << ec.message();
        orders.clear();
        return std::error_code();
      }
      orders.clear();
      for (const auto &dep : all) {
        if (!placedByWallet(wallet, dep)) {
          continue;
        }
        GetLimitOrders::LimitOrderInfo info;
        info.order_id = dep.order_id;
        info.side = dep.side;
        info.amount = dep.amount;
        info.target_price = dep.target_price;
        info.expiration = dep.expiration;
        info.withdrawn = dep.withdrawn || dep.expired;
        orders.push_back(info);
      }
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "getLimitOrders: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  void WalletService::withdrawEndedLimitOrders()
  {
    const bool walletBusyWithRequest = !readyEvent.get();
    if (walletBusyWithRequest) {
      return;
    }
    try {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green || wallet.getAddressCount() == 0 || walletIsViewOnly()) {
        return;
      }
      const uint32_t nextHeight = node.getLastKnownBlockHeight() + 1;
      const std::vector<Crypto::Hash> ordersToTry = limitOrdersToTryWithdrawing(nextHeight);
      if (ordersToTry.empty()) {
        return;
      }
      std::unordered_set<std::string> nodeOrderIds;
      if (!fetchNodeLimitOrderIds(nodeOrderIds)) {
        return;
      }
      for (const Crypto::Hash &orderId : ordersToTry) {
        const std::string orderIdHex = Common::podToHex(orderId);
        if (nodeOrderIds.count(orderIdHex) == 0) {
          limitOrdersUnknownToNode.insert(orderIdHex);
          logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Ended limit order " << orderIdHex
                                                           << " is not known to the node; withdraw it manually";
          continue;
        }
        limitOrderWithdrawRetryHeight[orderIdHex] = nextHeight + CryptoNote::parameters::LIMIT_ORDER_WITHDRAW_RETRY_BLOCKS;
        withdrawEndedLimitOrder(*green, orderId);
      }
    } catch (std::exception &x) {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Ended limit order withdrawals skipped: " << x.what();
    }
  }

  bool WalletService::walletIsViewOnly()
  {
    CryptoNote::KeyPair spendKeys = wallet.getAddressSpendKey(0);
    const bool viewOnly = spendKeys.secretKey == CryptoNote::NULL_SECRET_KEY;
    CryptoNote::wipeSecretKey(spendKeys.secretKey);
    return viewOnly;
  }

  std::vector<Crypto::Hash> WalletService::limitOrdersToTryWithdrawing(uint32_t nextHeight)
  {
    const std::vector<CryptoNote::WalletOrderTransaction> history = CryptoNote::walletOrderHistory(wallet);
    std::vector<Crypto::Hash> ordersToTry;
    for (const Crypto::Hash &orderId : CryptoNote::limitOrdersDueForWithdraw(history, nextHeight)) {
      const std::string orderIdHex = Common::podToHex(orderId);
      const auto retry = limitOrderWithdrawRetryHeight.find(orderIdHex);
      const bool waitingToRetry = retry != limitOrderWithdrawRetryHeight.end() && retry->second > nextHeight;
      if (!waitingToRetry && limitOrdersUnknownToNode.count(orderIdHex) == 0) {
        ordersToTry.push_back(orderId);
      }
    }
    return ordersToTry;
  }

  bool WalletService::fetchNodeLimitOrderIds(std::unordered_set<std::string> &orderIds)
  {
    std::vector<CryptoNote::INode::LimitDepositRpcEntry> deposits;
    const std::error_code lookupError = node.getLimitDeposits(deposits);
    if (lookupError) {
      logger(Logging::DEBUGGING) << "Limit order lookup failed: " << lookupError.message();
      return false;
    }
    for (const auto &deposit : deposits) {
      orderIds.insert(deposit.order_id);
    }
    return true;
  }

  void WalletService::withdrawEndedLimitOrder(CryptoNote::WalletGreen &green, const Crypto::Hash &orderId)
  {
    const std::string orderIdHex = Common::podToHex(orderId);
    try {
      std::string transactionHash;
      green.cancelLimitOrderV13(orderId, currency.minimumFee(), CryptoNote::parameters::MIN_TX_MIXIN_SIZE,
                                transactionHash, false);
      logger(Logging::INFO) << "Withdrawing ended limit order " << orderIdHex << " in transaction " << transactionHash;
    } catch (std::exception &x) {
      logger(Logging::WARNING, Logging::BRIGHT_YELLOW) << "Could not withdraw ended limit order " << orderIdHex
                                                       << ": " << x.what();
    }
  }

  std::error_code WalletService::devDonate(uint64_t amount, std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      Crypto::Hash txHash{};
      std::error_code ec = green->devDonate(amount, txHash);
      if (ec) {
        return ec;
      }
      transactionHash = Common::podToHex(txHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "dev_donate: " << x.what();
      return x.code();
    }
    return std::error_code();
  }

  std::error_code WalletService::payAuntPolFee(uint64_t amount, const std::string &bindingHex, std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      Crypto::Hash binding{};
      if (bindingHex.empty()) {
        binding = Crypto::rand<Crypto::Hash>();
      } else if (!Common::podFromHex(bindingHex, binding)) {
        return make_error_code(CryptoNote::error::INVALID_ARGUMENT);
      }
      Crypto::Hash txHash{};
      std::error_code ec = green->payAuntPolFee(amount, binding, txHash);
      if (ec) {
        return ec;
      }
      transactionHash = Common::podToHex(txHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "pay_auntpol_fee: " << x.what();
      return x.code();
    }
    return std::error_code();
  }

  std::error_code WalletService::registerAlias(
      const std::string &alias,
      const std::string &ownerAddress,
      std::string &transactionHash)
  {
    try
    {
      System::EventLock lk(readyEvent);
      auto *green = dynamic_cast<CryptoNote::WalletGreen *>(&wallet);
      if (!green) {
        return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
      }
      std::string addr = ownerAddress;
      if (addr.empty() && wallet.getAddressCount() > 0) {
        addr = wallet.getAddress(0);
      }
      Crypto::Hash txHash{};
      std::error_code ec = green->registerAlias(alias, addr, txHash);
      // The alias owner subaddress joined the container; save it even when the
      // relay reported an error, as the node may hold the registration. A save
      // that fails is logged and never replaces the registration's result.
      try {
        saveWallet();
      } catch (const std::exception& saveError) {
        logger(Logging::WARNING) << "register_alias: wallet not saved: " << saveError.what();
      }
      if (ec) {
        return ec;
      }
      transactionHash = Common::podToHex(txHash);
    }
    catch (std::system_error &x)
    {
      logger(Logging::WARNING) << "register_alias: " << x.what();
      return x.code();
    }
    catch (std::exception &x)
    {
      logger(Logging::WARNING) << "register_alias: " << x.what();
      return make_error_code(CryptoNote::error::INTERNAL_WALLET_ERROR);
    }
    return std::error_code();
  }

  } //namespace PaymentService
