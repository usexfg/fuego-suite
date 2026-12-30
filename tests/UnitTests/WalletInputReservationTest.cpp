// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// WalletLegacy input reservation: a send holds the inputs it selected until it is
// built, sent or fails, so sends started back to back never pick the same input.

#include <chrono>
#include <deque>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

#include "Common/StdInputStream.h"
#include "Common/StdOutputStream.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/TransactionApi.h"
#include "Logging/ConsoleLogger.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "NullNode.h"
#include "Transfers/TransfersContainer.h"
#include "WalletLegacy/WalletLegacy.h"
#include "WalletLegacy/WalletLegacyEvent.h"
#include "WalletLegacy/WalletSendTransactionContext.h"
#include "WalletLegacy/WalletTransactionSender.h"
#include "WalletLegacy/WalletUserTransactionsCache.h"
#include "Wallet/WalletErrors.h"

using namespace CryptoNote;

namespace {

const size_t kSpendableAge = 1;
const uint32_t kFundingHeight = 10;
const uint64_t kOutputAmount = 100000000;
const uint64_t kSendAmount = 1000000;

class WalletInputReservation : public ::testing::Test {
protected:
  WalletInputReservation()
      : logger(Logging::ERROR),
        currency(CurrencyBuilder(logger).currency()),
        container(currency, kSpendableAge),
        sender(currency, cache, walletKeys(), container, node) {
    fundWallet(2);
  }

  AccountKeys walletKeys() {
    account.generate();
    return account.getAccountKeys();
  }

  void fundWallet(size_t outputCount) {
    for (size_t i = 0; i < outputCount; ++i) {
      auto tx = createTransaction();
      KeyOutput out;
      Crypto::SecretKey unusedSecret;
      Crypto::generate_keys(out.key, unusedSecret);
      tx->addOutput(kOutputAmount, out);

      TransactionOutputInformationIn info{};
      info.type = TransactionTypes::OutputType::Key;
      info.amount = kOutputAmount;
      info.globalOutputIndex = static_cast<uint32_t>(i);
      info.outputInTransaction = 0;
      info.transactionPublicKey = tx->getTransactionPublicKey();
      info.outputKey = out.key;
      info.keyImage.data[0] = static_cast<uint8_t>(i + 1);

      TransactionBlockInfo block{kFundingHeight, 1000000};
      ASSERT_TRUE(container.addTransaction(block, *tx, {info}, {}, nullptr));
      funding.push_back(std::move(tx));
    }
    container.advanceHeight(kFundingHeight + 10);
  }

  struct StartedSend {
    TransactionId transactionId;
    std::vector<Crypto::Hash> inputs;
  };

  StartedSend startSend() {
    std::vector<WalletLegacyTransfer> transfers{{currency.accountAddressAsString(account), static_cast<int64_t>(kSendAmount)}};
    std::deque<std::unique_ptr<WalletLegacyEvent>> events;
    Crypto::SecretKey transactionSecret;
    StartedSend started{};
    auto request = sender.makeSendRequest(transactionSecret, false, started.transactionId, events, transfers,
                                          currency.minimumFee());
    EXPECT_NE(nullptr, request) << "the send waits for decoys, as it does on a live node";
    const auto& transaction = cache.getTransaction(started.transactionId);
    EXPECT_EQ(WalletLegacyTransactionState::Sending, transaction.state);
    for (const auto& out : spendableOutputs()) {
      if (cache.isUsed(out)) {
        started.inputs.push_back(out.transactionHash);
      }
    }
    return started;
  }

  std::vector<TransactionOutputInformation> spendableOutputs() {
    std::vector<TransactionOutputInformation> outputs;
    container.getOutputs(outputs, ITransfersContainer::IncludeKeyUnlocked);
    return outputs;
  }

  Logging::ConsoleLogger logger;
  Currency currency;
  AccountBase account;
  TransfersContainer container;
  WalletUserTransactionsCache cache;
  NullNode node;
  WalletTransactionSender sender;
  std::vector<std::unique_ptr<ITransaction>> funding;
};

} // namespace

// A send picks its inputs, then waits for decoys before it is built. A second
// send started in that window must not pick the same inputs.
TEST_F(WalletInputReservation, BackToBackSendsUseDisjointInputs) {
  ASSERT_EQ(2u, spendableOutputs().size());
  const StartedSend first = startSend();
  ASSERT_EQ(1u, first.inputs.size());

  const StartedSend second = startSend();
  ASSERT_EQ(2u, second.inputs.size()) << "the second send held the other output";
  EXPECT_NE(second.inputs[0], second.inputs[1]);
}

// A send that fails before it is built gives its inputs back.
TEST_F(WalletInputReservation, FailedSendReleasesItsInputs) {
  const StartedSend first = startSend();
  ASSERT_EQ(1u, first.inputs.size());

  cache.updateTransactionSendingState(first.transactionId, make_error_code(error::INTERNAL_WALLET_ERROR));
  for (const auto& out : spendableOutputs()) {
    EXPECT_FALSE(cache.isUsed(out));
  }

  const StartedSend retry = startSend();
  EXPECT_EQ(1u, retry.inputs.size());
}

// Once nothing is free, a further send is refused instead of reusing a held input.
TEST_F(WalletInputReservation, SendIsRefusedWhenEveryInputIsHeld) {
  startSend();
  startSend();
  std::vector<WalletLegacyTransfer> transfers{{currency.accountAddressAsString(account), static_cast<int64_t>(kSendAmount)}};
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  Crypto::SecretKey transactionSecret;
  TransactionId transactionId;
  EXPECT_THROW(sender.makeSendRequest(transactionSecret, false, transactionId, events, transfers, currency.minimumFee()),
               std::system_error);
}

// A second claim on an output that a send already holds is refused, so a later
// selection that skipped the held-output check (fusion did) cannot take it over.
TEST_F(WalletInputReservation, HeldInputCannotBeTakenOver) {
  const StartedSend first = startSend();
  ASSERT_EQ(1u, first.inputs.size());
  const TransactionId otherSend = cache.addNewTransaction(0, currency.minimumFee(), std::string(), {}, 0, {});
  EXPECT_FALSE(cache.reserveOutputs(otherSend, spendableOutputs()));

  cache.updateTransactionSendingState(otherSend, make_error_code(error::INTERNAL_WALLET_ERROR));
  size_t held = 0;
  for (const auto& out : spendableOutputs()) {
    held += cache.isUsed(out) ? 1 : 0;
  }
  EXPECT_EQ(1u, held) << "the refused claim released nothing that belongs to the first send";
}

// A send that completes without being recorded as unconfirmed (the multisig deposit
// withdraw) gives its reservation back.
TEST_F(WalletInputReservation, CompletedSendReleasesItsReservation) {
  const StartedSend first = startSend();
  ASSERT_EQ(1u, first.inputs.size());
  cache.updateTransactionSendingState(first.transactionId, std::error_code());
  for (const auto& out : spendableOutputs()) {
    EXPECT_FALSE(cache.isUsed(out));
  }
}

// The node answers one decoy set per selected input, for that input's amount.
TEST(WalletDecoyResponse, MustMatchTheSelectedInputs) {
  SendTransactionContext context;
  TransactionOutputInformation first{};
  first.amount = 7;
  TransactionOutputInformation second{};
  second.amount = 9;
  context.selectedTransfers = {first, second};

  COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount firstSet{};
  firstSet.amount = 7;
  COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount secondSet{};
  secondSet.amount = 9;

  context.outs = {firstSet};
  EXPECT_FALSE(WalletTransactionSender::decoysMatchSelectedInputs(context)) << "one set short";
  context.outs = {secondSet, firstSet};
  EXPECT_FALSE(WalletTransactionSender::decoysMatchSelectedInputs(context)) << "sets for other amounts";
  context.outs = {firstSet, secondSet};
  EXPECT_TRUE(WalletTransactionSender::decoysMatchSelectedInputs(context));
}

// A commitment spend is recorded under one hash in both the unconfirmed
// transactions and the spent deposits. Both go when it confirms or fails.
TEST(WalletUnconfirmedSpends, EraseRemovesTheSpentDepositRecordToo) {
  WalletUnconfirmedTransactions unconfirmed(60 * 60);
  Transaction tx{};
  tx.version = TRANSACTION_VERSION_2;
  const Crypto::Hash hash = getObjectHash(tx);
  unconfirmed.add(tx, 0, 0, {});
  unconfirmed.addDepositSpendingTransaction(hash, UnconfirmedSpentDepositDetails{0, 500, 10});
  ASSERT_EQ(490u, unconfirmed.countSpentDepositsProfit() + unconfirmed.countSpentDepositsTotalAmount() - 500);

  unconfirmed.erase(hash);
  EXPECT_EQ(0u, unconfirmed.countSpentDepositsTotalAmount());
  TransactionId id = 0;
  EXPECT_FALSE(unconfirmed.findTransactionId(hash, id));
}

TEST(WalletSwapNoteSends, NamesUnconfirmedFailedAndConfirmedSends) {
  Crypto::PublicKey note, other;
  Crypto::SecretKey secret;
  Crypto::generate_keys(note, secret);
  Crypto::generate_keys(other, secret);
  const auto paying = [](const Crypto::PublicKey& key, uint64_t amount) {
    Transaction tx{};
    tx.version = TRANSACTION_VERSION_2;
    tx.outputs.push_back({amount, KeyOutput{key}});
    return tx;
  };
  WalletUserTransactionsCache cache(60 * 60);
  const std::vector<Crypto::PublicKey> asked{note};
  const auto send = [&](const Transaction& tx) {
    const TransactionId id = cache.addNewTransaction(1, 1, "", {}, 0, {});
    cache.updateTransaction(id, tx, 1, {});
    return id;
  };

  const Transaction waiting = paying(note, 1);
  send(waiting);
  EXPECT_EQ(std::vector<Crypto::Hash>{getObjectHash(waiting)}, cache.transactionsPaying(asked));
  EXPECT_TRUE(cache.transactionsPaying({other}).empty());

  cache.reset();
  const Transaction failed = paying(note, 2);
  const TransactionId id = send(failed);
  cache.rememberSwapNoteSend(id, asked);
  cache.updateTransactionSendingState(id, std::make_error_code(std::errc::io_error));
  EXPECT_EQ(std::vector<Crypto::Hash>{getObjectHash(failed)}, cache.transactionsPaying(asked));
  EXPECT_TRUE(cache.transactionsPaying({other}).empty());

  cache.reset();
  EXPECT_TRUE(cache.transactionsPaying(asked).empty());
}

// A send saved while it waited for decoys was never built. On load it is failed
// and the deposit it held is spendable again.
TEST(WalletCacheLoad, UnbuiltSendReleasesItsDeposit) {
  WalletUserTransactionsCache saved;
  Deposit deposit{};
  deposit.amount = 1000;
  deposit.term = 10;
  deposit.locked = false;
  deposit.spendingTransactionId = WALLET_LEGACY_INVALID_TRANSACTION_ID;
  const DepositId depositId = saved.insertDeposit(deposit, 0, Crypto::Hash{});
  const TransactionId unbuilt = saved.addNewTransaction(0, 10, std::string(), {}, 0, {});
  saved.getDeposit(depositId).spendingTransactionId = unbuilt;

  std::stringstream stream;
  {
    Common::StdOutputStream output(stream);
    BinaryOutputStreamSerializer serializer(output);
    ASSERT_TRUE(saved.serialize(serializer));
  }
  WalletUserTransactionsCache loaded;
  {
    Common::StdInputStream input(stream);
    BinaryInputStreamSerializer serializer(input);
    ASSERT_TRUE(loaded.serialize(serializer));
  }
  EXPECT_EQ(WalletLegacyTransactionState::Failed, loaded.getTransaction(unbuilt).state);
  EXPECT_EQ(WALLET_LEGACY_INVALID_TRANSACTION_ID, loaded.getDeposit(depositId).spendingTransactionId);
}

// A refused send leaves no transaction record behind.
TEST_F(WalletInputReservation, RefusedSendLeavesNoRecord) {
  const StartedSend first = startSend();
  ASSERT_EQ(1u, first.inputs.size());
  SendTransactionContext context;
  context.selectedTransfers = spendableOutputs();
  const size_t recordsBefore = cache.getTransactionCount();
  EXPECT_THROW(sender.recordSendHoldingInputs(context, [&] {
    return cache.addNewTransaction(0, currency.minimumFee(), std::string(), {}, 0, {});
  }), std::system_error);
  EXPECT_EQ(recordsBefore, cache.getTransactionCount());
}

// A deposit spend the node dropped expires like any other send, and its deposit
// becomes spendable again instead of staying held for good.
TEST(WalletCacheExpiry, DroppedDepositSpendReleasesItsDeposit) {
  WalletUserTransactionsCache cache(0);
  Deposit deposit{};
  deposit.amount = 1000;
  deposit.spendingTransactionId = WALLET_LEGACY_INVALID_TRANSACTION_ID;
  const DepositId depositId = cache.insertDeposit(deposit, 0, Crypto::Hash{});
  const TransactionId withdraw = cache.addNewTransaction(0, 10, std::string(), {}, 0, {});
  cache.getDeposit(depositId).spendingTransactionId = withdraw;
  Crypto::Hash withdrawHash;
  withdrawHash.data[0] = 1;
  cache.addDepositSpendingTransaction(withdrawHash, UnconfirmedSpentDepositDetails{withdraw, 1000, 10});

  cache.deleteOutdatedTransactions();
  EXPECT_EQ(WalletLegacyTransactionState::Deleted, cache.getTransaction(withdraw).state);
  EXPECT_EQ(WALLET_LEGACY_INVALID_TRANSACTION_ID, cache.getDeposit(depositId).spendingTransactionId);
  EXPECT_EQ(0u, cache.countUnconfirmedSpentDepositsTotalAmount());
}

// A commitment withdraw is recorded twice under one hash: as an unconfirmed
// transaction (whose send time is saved) and as a pending deposit spend (whose
// time is not). After a reload the spend counts from that saved send time.
struct PendingWithdraw {
  explicit PendingWithdraw(uint64_t liveTime) : saved(liveTime), liveTime(liveTime) {
    Deposit deposit{};
    deposit.amount = 1000;
    deposit.spendingTransactionId = WALLET_LEGACY_INVALID_TRANSACTION_ID;
    depositId = saved.insertDeposit(deposit, 0, Crypto::Hash{});
    withdraw = saved.addNewTransaction(0, 10, std::string(), {}, 0, {});
    Transaction tx{};
    tx.version = TRANSACTION_VERSION_2;
    saved.updateTransaction(withdraw, tx, 0, {});
    saved.updateTransactionSendingState(withdraw, std::error_code());
    saved.getDeposit(depositId).spendingTransactionId = withdraw;
    saved.addDepositSpendingTransaction(getObjectHash(tx), UnconfirmedSpentDepositDetails{withdraw, 1000, 10});
  }

  void reloadInto(WalletUserTransactionsCache& loaded) {
    std::stringstream stream;
    {
      Common::StdOutputStream output(stream);
      BinaryOutputStreamSerializer serializer(output);
      EXPECT_TRUE(saved.serialize(serializer));
    }
    Common::StdInputStream input(stream);
    BinaryInputStreamSerializer serializer(input);
    EXPECT_TRUE(loaded.serialize(serializer));
  }

  WalletUserTransactionsCache saved;
  uint64_t liveTime;
  DepositId depositId = 0;
  TransactionId withdraw = 0;
};

TEST(WalletCacheExpiry, FreshPendingWithdrawSurvivesAReload) {
  PendingWithdraw pending(60 * 60);
  WalletUserTransactionsCache loaded(pending.liveTime);
  pending.reloadInto(loaded);
  EXPECT_EQ(WalletLegacyTransactionState::Active, loaded.getTransaction(pending.withdraw).state);
  EXPECT_EQ(pending.withdraw, loaded.getDeposit(pending.depositId).spendingTransactionId);
  EXPECT_EQ(1000u, loaded.countUnconfirmedSpentDepositsTotalAmount());
}

TEST(WalletCacheExpiry, ReloadedWithdrawPastItsLiveTimeExpires) {
  PendingWithdraw pending(1);
  std::this_thread::sleep_for(std::chrono::seconds(2));
  WalletUserTransactionsCache loaded(pending.liveTime);
  pending.reloadInto(loaded);
  EXPECT_EQ(WalletLegacyTransactionState::Deleted, loaded.getTransaction(pending.withdraw).state);
  EXPECT_EQ(WALLET_LEGACY_INVALID_TRANSACTION_ID, loaded.getDeposit(pending.depositId).spendingTransactionId);
  EXPECT_EQ(0u, loaded.countUnconfirmedSpentDepositsTotalAmount());
}

// A withdraw released after expiry that later confirms marks its deposit spent
// again when the wallet sees the block.
TEST(WalletCacheExpiry, ConfirmedOwnWithdrawMarksTheDepositSpent) {
  Logging::ConsoleLogger logger(Logging::ERROR);
  Currency currency = CurrencyBuilder(logger).currency();
  WalletUserTransactionsCache cache;
  Crypto::Hash depositTx;
  depositTx.data[0] = 3;
  Deposit deposit{};
  deposit.amount = 1000;
  deposit.spendingTransactionId = WALLET_LEGACY_INVALID_TRANSACTION_ID;
  const DepositId depositId = cache.insertDeposit(deposit, 0, depositTx);
  const TransactionId withdraw = cache.addNewTransaction(0, 10, std::string(), {}, 0, {});
  Crypto::Hash withdrawHash;
  withdrawHash.data[0] = 4;
  cache.getTransaction(withdraw).hash = withdrawHash;

  TransactionInformation confirmed{};
  confirmed.transactionHash = withdrawHash;
  confirmed.blockHeight = 10;
  confirmed.totalAmountIn = 1000;
  TransactionOutputInformation spentDeposit{};
  spentDeposit.type = TransactionTypes::OutputType::TermNote;
  spentDeposit.amount = 1000;
  spentDeposit.transactionHash = depositTx;
  spentDeposit.outputInTransaction = 0;
  cache.onTransactionUpdated(confirmed, 0, {}, {spentDeposit}, currency);
  EXPECT_EQ(withdraw, cache.getDeposit(depositId).spendingTransactionId);
}

// Reset leaves no pending deposit spend behind to expire against transactions
// that no longer exist.
TEST(WalletCacheExpiry, ResetClearsPendingDepositSpends) {
  WalletUserTransactionsCache cache(0);
  const TransactionId withdraw = cache.addNewTransaction(0, 10, std::string(), {}, 0, {});
  Crypto::Hash withdrawHash;
  withdrawHash.data[0] = 5;
  cache.addDepositSpendingTransaction(withdrawHash, UnconfirmedSpentDepositDetails{withdraw, 1000, 10});
  cache.reset();
  EXPECT_EQ(0u, cache.countUnconfirmedSpentDepositsTotalAmount());
  EXPECT_TRUE(cache.deleteOutdatedTransactions().empty());
}

// A legacy (multisig) deposit withdraw built by the sender carries an unconfirmed
// record, so after a reload it expires from when it was sent. Without one it was
// re-stamped on every load and, in a wallet restarted often, never released.
TEST_F(WalletInputReservation, LegacyDepositWithdrawExpiresFromItsSendTimeAfterReload) {
  const uint32_t term = static_cast<uint32_t>(currency.depositMinTerm());
  auto depositTx = createTransaction();
  MultisignatureOutput depositOut{{account.getAccountKeys().address.spendPublicKey}, 1, term};
  depositTx->addOutput(kOutputAmount, depositOut);
  TransactionOutputInformationIn info{};
  info.type = TransactionTypes::OutputType::Multisignature;
  info.amount = kOutputAmount;
  info.globalOutputIndex = 0;
  info.outputInTransaction = 0;
  info.transactionPublicKey = depositTx->getTransactionPublicKey();
  info.requiredSignatures = 1;
  info.term = term;
  const uint32_t depositHeight = kFundingHeight + 20;
  ASSERT_TRUE(container.addTransaction(TransactionBlockInfo{depositHeight, 1000000}, *depositTx, {info}, {}, nullptr));
  container.advanceHeight(depositHeight + term + 10);

  const TransactionId creating = cache.addNewTransaction(0, 0, std::string(), {}, 0, {});
  cache.getTransaction(creating).hash = depositTx->getTransactionHash();
  Deposit deposit{};
  deposit.creatingTransactionId = creating;
  deposit.spendingTransactionId = WALLET_LEGACY_INVALID_TRANSACTION_ID;
  deposit.amount = kOutputAmount;
  deposit.term = term;
  const DepositId depositId = cache.insertDeposit(deposit, 0, depositTx->getTransactionHash());

  TransactionId withdraw = WALLET_LEGACY_INVALID_TRANSACTION_ID;
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  auto relay = sender.makeWithdrawDepositRequest(withdraw, events, {depositId}, currency.minimumFee());
  ASSERT_NE(nullptr, relay) << "the withdraw was built and waits for relay";

  std::stringstream stream;
  {
    Common::StdOutputStream output(stream);
    BinaryOutputStreamSerializer serializer(output);
    ASSERT_TRUE(cache.serialize(serializer));
  }
  std::this_thread::sleep_for(std::chrono::seconds(2));
  WalletUserTransactionsCache loaded(1);
  {
    Common::StdInputStream input(stream);
    BinaryInputStreamSerializer serializer(input);
    ASSERT_TRUE(loaded.serialize(serializer));
  }
  EXPECT_EQ(WalletLegacyTransactionState::Deleted, loaded.getTransaction(withdraw).state);
  EXPECT_EQ(WALLET_LEGACY_INVALID_TRANSACTION_ID, loaded.getDeposit(depositId).spendingTransactionId);
}

TEST(WalletAuntPolDonation, XfgDonationIsRefusedAndPointsAtTheAuntPolFee) {
  Logging::ConsoleLogger logger(Logging::ERROR);
  Currency currency = CurrencyBuilder(logger).currency();
  NullNode node;
  WalletLegacy wallet(currency, node, logger);
  wallet.initAndGenerate("pass");
  Crypto::SecretKey transactionSK;
  try {
    wallet.donateToAuntPol(transactionSK, kSendAmount, currency.minimumFee(), 0);
    FAIL() << "an XFG donation was accepted";
  } catch (const std::runtime_error& refusal) {
    EXPECT_NE(std::string::npos, std::string(refusal.what()).find("pay_auntpol_fee"));
    EXPECT_NE(std::string::npos, std::string(refusal.what()).find("auntpol_fee"));
  }
  wallet.shutdown();
}

namespace {
struct NoteEraNode : public NullNode {
  uint32_t height = 0;
  uint32_t getLastKnownBlockHeight() const override { return height; }
};
}

// A large old output leaves change that needs far more notes than a split
// plans for, so the fee limit has to hold against the fee the sender arrives at.
TEST(WalletSplitFee, IsHeldAgainstTheFeeReallyPaid) {
  Logging::ConsoleLogger logger(Logging::ERROR);
  Currency currency = CurrencyBuilder(logger).currency();
  AccountBase account;
  account.generate();
  TransfersContainer container(currency, kSpendableAge);
  WalletUserTransactionsCache cache;
  NoteEraNode node;
  node.height = currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1000;
  WalletTransactionSender sender(currency, cache, account.getAccountKeys(), container, node);

  auto funding = createTransaction();
  KeyOutput out;
  Crypto::SecretKey unused;
  Crypto::generate_keys(out.key, unused);
  const uint64_t large = 9000000000000;
  funding->addOutput(large, out);
  TransactionOutputInformationIn info{};
  info.type = TransactionTypes::OutputType::Key;
  info.amount = large;
  info.transactionPublicKey = funding->getTransactionPublicKey();
  info.outputKey = out.key;
  info.keyImage.data[0] = 1;
  ASSERT_TRUE(container.addTransaction(TransactionBlockInfo{kFundingHeight, 1000000}, *funding, {info}, {}, nullptr));
  container.advanceHeight(kFundingHeight + 10);

  std::vector<WalletLegacyTransfer> transfers{{currency.accountAddressAsString(account), 10000000}};
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  Crypto::SecretKey secret;
  TransactionId id = 0;
  const auto send = [&](uint64_t maxFee) {
    return sender.makeSendRequest(secret, false, id, events, transfers, currency.minimumFee(), "", 0, 0, {}, 0, nullptr, 0,
                                  maxFee);
  };
  const uint64_t planned = currency.minimumFee() * 2;
  std::string refusal;
  try {
    send(planned);
  } catch (const std::system_error& e) {
    refusal = e.what();
  }
  const size_t at = refusal.find("would be ");
  ASSERT_NE(std::string::npos, at) << refusal;
  const uint64_t needed = std::stoull(refusal.substr(at + 9));
  EXPECT_GT(needed, planned);
  EXPECT_EQ(0u, cache.getTransactionCount()) << "a refused send left a record";
  try {
    send(needed - 1);
    FAIL() << "sent above the limit";
  } catch (const SplitFeeAboveMaximum& e) {
    EXPECT_EQ(needed, e.neededFee) << "the refusal does not carry the fee as a number";
  }
  EXPECT_NE(nullptr, send(needed));
}
