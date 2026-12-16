// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// WalletLegacy unconfirmed spend accounting: the amount a built send records as
// unconfirmed is the XFG that leaves the wallet, fee raise included, so the
// pending balance equals the change the wallet gets back.

#include <deque>
#include <memory>
#include <vector>

#include "gtest/gtest.h"

#include "CryptoNoteCore/Account.h"
#include "CryptoNoteCore/CryptoNoteFormatUtils.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/OrderbookAuction.h"
#include "CryptoNoteCore/TransactionApi.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Logging/ConsoleLogger.h"
#include "NullNode.h"
#include "Transfers/TransfersContainer.h"
#include "WalletLegacy/WalletLegacyEvent.h"
#include "WalletLegacy/WalletRequest.h"
#include "WalletLegacy/WalletTransactionSender.h"
#include "WalletLegacy/WalletUserTransactionsCache.h"

using namespace CryptoNote;

namespace {

const size_t kSpendableAge = 1;
const uint32_t kFundingHeight = 10;
const uint32_t kCommitmentHeight = 30;
const uint64_t kWalletFunds = 98765432123456;
const uint64_t kXfgSpent = 12345678000;
const uint64_t kHeatMinted = 4000000000;
const uint64_t kRequestedFee = 1000;

class DecoylessNode : public NullNode {
public:
  void getRandomOutsByAmounts(std::vector<uint64_t>&& amounts, uint64_t, std::vector<COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount>& outs,
                              const Callback& cb) override {
    outs.clear();
    for (uint64_t amount : amounts) {
      COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount decoys;
      decoys.amount = amount;
      outs.push_back(decoys);
    }
    cb(std::error_code());
  }
};

class WalletPendingBalance : public ::testing::Test {
protected:
  WalletPendingBalance()
      : logger(Logging::ERROR),
        currency(CurrencyBuilder(logger).testnet(true).currency()),
        container(currency, kSpendableAge),
        sender(currency, cache, walletKeys(), container, node) {
    fundWallet();
  }

  AccountKeys walletKeys() {
    account.generate();
    return account.getAccountKeys();
  }

  void fundWallet() {
    const AccountKeys keys = account.getAccountKeys();
    auto tx = createTransaction();
    Crypto::KeyDerivation derivation;
    ASSERT_TRUE(Crypto::generate_key_derivation(tx->getTransactionPublicKey(), keys.viewSecretKey, derivation));
    KeyOutput out;
    ASSERT_TRUE(Crypto::derive_public_key(derivation, 0, keys.address.spendPublicKey, out.key));
    tx->addOutput(kWalletFunds, out);

    Crypto::SecretKey ephemeralSecret;
    Crypto::derive_secret_key(derivation, 0, keys.spendSecretKey, ephemeralSecret);

    TransactionOutputInformationIn info{};
    info.type = TransactionTypes::OutputType::Key;
    info.amount = kWalletFunds;
    info.globalOutputIndex = 0;
    info.outputInTransaction = 0;
    info.transactionPublicKey = tx->getTransactionPublicKey();
    info.outputKey = out.key;
    Crypto::generate_key_image(out.key, ephemeralSecret, info.keyImage);

    TransactionBlockInfo block{kFundingHeight, 1000000};
    ASSERT_TRUE(container.addTransaction(block, *tx, {info}, {}, nullptr));
    funding = std::move(tx);
    container.advanceHeight(kFundingHeight + 10);
  }

  void fundCommitment(uint32_t term, uint64_t amount) {
    const AccountKeys keys = account.getAccountKeys();
    auto tx = createTransaction();
    Crypto::KeyDerivation derivation = tx->outputDerivation(keys.address, false);
    TransactionOutputCommitment commitment;
    commitment.term = term;
    ASSERT_TRUE(deriveCommitmentOutputKey(derivation, 0, keys.address.spendPublicKey, commitment.commitKey));
    tx->addOutput(amount, commitment);

    TransactionOutputInformationIn info{};
    info.type = TransactionTypes::OutputType::Commitment;
    info.amount = amount;
    info.globalOutputIndex = 1;
    info.outputInTransaction = 0;
    info.transactionHash = tx->getTransactionHash();
    info.transactionPublicKey = tx->getTransactionPublicKey();
    info.term = term;
    info.commitmentKey = commitment.commitKey;

    TransactionBlockInfo block{kCommitmentHeight, 1000000};
    ASSERT_TRUE(container.addTransaction(block, *tx, {info}, {}, nullptr));
    container.advanceHeight(kCommitmentHeight + 10);
    const TransactionId creating = cache.addNewTransaction(0, 0, std::string(), {}, 0, {});
    cache.getTransaction(creating).hash = info.transactionHash;
    Deposit deposit;
    deposit.amount = amount;
    deposit.term = term;
    deposit.creatingTransactionId = creating;
    deposit.spendingTransactionId = WALLET_LEGACY_INVALID_TRANSACTION_ID;
    deposit.height = kCommitmentHeight;
    deposit.locked = false;
    deposit.outputInTransaction = 0;
    deposit.transactionHash = info.transactionHash;
    cache.insertDeposit(deposit, 0, info.transactionHash);
    funding = std::move(tx);
  }

  TransactionId buildUntilRelay(std::unique_ptr<WalletRequest> request, TransactionId transactionId) {
    std::deque<std::unique_ptr<WalletLegacyEvent>> events;
    while (request && !dynamic_cast<WalletRelayTransactionRequest*>(request.get())) {
      std::unique_ptr<WalletRequest> next;
      request->perform(node, [&](WalletRequest::Callback callback, std::error_code ec) { callback(events, next, ec); });
      request = std::move(next);
    }
    EXPECT_NE(nullptr, request) << "the build reached the relay step";
    EXPECT_NE(WalletLegacyTransactionState::Failed, recorded(transactionId).state);
    return transactionId;
  }

  const WalletLegacyTransaction& recorded(TransactionId id) { return cache.getTransaction(id); }

  uint64_t pendingChange() { return cache.unconfrimedOutsAmount() - cache.unconfirmedTransactionsAmount(); }

  void expectWalletFundedSpend(TransactionId id, uint64_t spendBeyondFee, const char* what) {
    const uint64_t finalFee = recorded(id).fee;
    ASSERT_GT(finalFee, kRequestedFee) << what << ": the fee was raised by the change notes";
    EXPECT_EQ(spendBeyondFee + finalFee, cache.unconfirmedTransactionsAmount()) << what;
    EXPECT_EQ(kWalletFunds - spendBeyondFee - finalFee, pendingChange()) << what;
  }

  Logging::ConsoleLogger logger;
  Currency currency;
  AccountBase account;
  TransfersContainer container;
  WalletUserTransactionsCache cache;
  DecoylessNode node;
  WalletTransactionSender sender;
  std::unique_ptr<ITransaction> funding;
};

} // namespace

TEST_F(WalletPendingBalance, HeatSellSpendsNoWalletXfgSoItsRaiseIsNotCounted) {
  fundCommitment(parameters::HEAT_TERM, kHeatMinted);
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  TransactionId id = 0;
  auto request = sender.makeAmmSwapV10Request(id, events, 1, kHeatMinted, kXfgSpent, 1, kRequestedFee, 0);
  buildUntilRelay(std::move(request), id);
  EXPECT_GT(recorded(id).fee, kRequestedFee) << "the proceeds paid a fee raise";
  EXPECT_EQ(0u, cache.unconfirmedTransactionsAmount());
  EXPECT_EQ(0u, pendingChange());
}

TEST_F(WalletPendingBalance, LpRemoveSpendsNoWalletXfgSoItsRaiseIsNotCounted) {
  fundCommitment(parameters::DEPOSIT_TERM_LP, kHeatMinted);
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  TransactionId id = 0;
  auto request = sender.makeLpRemoveV10Request(id, events, kHeatMinted, kXfgSpent, kHeatMinted, kRequestedFee, 0);
  buildUntilRelay(std::move(request), id);
  EXPECT_GT(recorded(id).fee, kRequestedFee) << "the proceeds paid a fee raise";
  EXPECT_EQ(0u, cache.unconfirmedTransactionsAmount());
  EXPECT_EQ(0u, pendingChange());
}

TEST_F(WalletPendingBalance, HeatMintCountsTheFeeAndItsRaise) {
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  TransactionId id = 0;
  auto request = sender.makeHeatMintV10Request(id, events, kXfgSpent, kHeatMinted, kRequestedFee, 0);
  buildUntilRelay(std::move(request), id);
  expectWalletFundedSpend(id, kXfgSpent, "heat mint");
}

TEST_F(WalletPendingBalance, XfgSwapCountsTheFeeAndItsRaise) {
  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  TransactionId id = 0;
  auto request = sender.makeAmmSwapV10Request(id, events, 0, kXfgSpent, kHeatMinted, 1, kRequestedFee, 0);
  buildUntilRelay(std::move(request), id);
  expectWalletFundedSpend(id, kXfgSpent, "xfg swap");
}

TEST_F(WalletPendingBalance, LimitCancelCountsTheFeeAndItsRaise) {
  const Crypto::Hash orderId = randomUserOrderId();
  INode::LimitDepositRpcEntry order{};
  order.order_id = Common::podToHex(orderId);
  order.address_hash = Common::podToHex(limitOrderAddressHash(account.getAccountKeys().spendSecretKey, orderId));
  order.side = 1;
  order.amount = kXfgSpent;

  std::deque<std::unique_ptr<WalletLegacyEvent>> events;
  TransactionId id = 0;
  auto request = sender.makeCancelOrderV13Request(id, events, orderId, order, kRequestedFee, 0, false);
  buildUntilRelay(std::move(request), id);
  expectWalletFundedSpend(id, 0, "limit cancel");
}
