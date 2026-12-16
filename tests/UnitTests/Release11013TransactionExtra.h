// Vendored from the Fuego 1.10.13 release, tag 1.10.13, commit
// b8e8400af770118b9b8438ab96019f16147be51f (src/CryptoNoteCore/TransactionExtra.h
// and ProofStructures.h): the field types parseTransactionExtra produces, under
// the Release11013 namespace. The parity test compares the pre-v11 parser with it.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <boost/variant.hpp>

#include "crypto/crypto.h"
#include "crypto/hash.h"
#include "Serialization/ISerializer.h"

namespace Release11013 {

using CryptoNote::ISerializer;

struct TransactionExtraPadding {
  size_t size;
};

struct TransactionExtraPublicKey {
  Crypto::PublicKey publicKey;
};

struct TransactionExtraNonce {
  std::vector<uint8_t> nonce;
};

struct TransactionExtraMergeMiningTag {
  size_t depth;
  Crypto::Hash merkleRoot;
};

struct tx_extra_message {
  std::string data;
};

struct TransactionExtraTTL {
  uint64_t ttl;
};

struct TransactionExtraHeatCommitment {
  Crypto::Hash commitment;
  uint64_t amount;
  std::vector<uint8_t> metadata;
};

struct TransactionExtraBurnReceipt {
  Crypto::PublicKey proof_pubkey;
  std::string tx_hash;
  uint64_t timestamp;
};

struct TransactionExtraAliasRelease {
  uint8_t version = 1;
  std::string alias;
  Crypto::Hash aliasHash;
  std::string ownerAddress;
  Crypto::Signature proof;
  bool serialize(ISerializer& serializer);
};

struct TransactionExtraAliasTransfer {
  uint8_t version = 1;
  std::string alias;
  Crypto::Hash aliasHash;
  std::string oldOwnerAddress;
  std::string newOwnerAddress;
  Crypto::Hash newAddressHash;
  Crypto::Signature proof;
  bool serialize(ISerializer& serializer);
};

struct TransactionExtraColdMigration {
  Crypto::Hash originalTxHash;
  Crypto::Hash commitment;
  uint64_t amount;
  uint32_t term;
  uint8_t targetChainId;
};

struct TransactionExtraLegacyBond {
  Crypto::Hash originalTxHash;
  uint64_t amount;
  uint32_t originalCreationHeight;
};

struct TransactionExtraLegacyBondClaim {
  uint64_t claimedInterest;
};

struct TransactionExtraAmmSwap {
  uint8_t  direction;
  uint64_t inputAmount;
  uint64_t minOutput;
};

struct TransactionExtraAmmAddLiquidity {
  uint64_t amountXfg;
  uint64_t amountHeat;
};

struct TransactionExtraAmmRemoveLiquidity {
  uint64_t lpSharesBurned;
  uint64_t minAmountXfg;
  uint64_t minAmountHeat;
};

struct TransactionExtraAmmCompound {
};

struct TransactionExtraAmmClaim {
  uint64_t lpShares;
  uint64_t minAmountXfg;
  uint64_t minAmountHeat;
};

struct TransactionExtraHeatMintAuth {
  uint64_t xfgBurned;
  uint64_t heatMinted;
};

struct TransactionExtraHeatSendAuth {
  uint64_t heatAmount;
};

struct TransactionExtraAmmSwapAuth {
  uint8_t  direction;
  uint64_t inputAmount;
  uint64_t outputAmount;
  uint64_t minOutput;
};

struct TransactionExtraLpAddAuth {
  uint64_t amountXfg;
  uint64_t amountHeat;
  uint64_t lpShares;
};

struct TransactionExtraLpRemoveAuth {
  uint64_t lpSharesBurned;
  uint64_t minAmountXfg;
  uint64_t minAmountHeat;
};

struct TransactionExtraOrderPlace {
  uint8_t  side;
  uint64_t price;
  uint32_t expiration;
};

struct TransactionExtraOrderCancel {
  Crypto::Hash orderId;
};

struct TransactionExtraMarketBuyAuth {
  uint64_t xfgWanted;
  uint64_t maxHeatCost;
};

struct TransactionExtraMarketSellAuth {
  uint64_t xfgToSell;
  uint64_t minHeatReceive;
};

struct TransactionExtraLimitDeposit {
  uint8_t  side;
  uint64_t amount;
  uint64_t targetPrice;
  uint32_t expiration;
  Crypto::Hash orderId;
  Crypto::Hash addressHash;
};

struct TransactionExtraLimitWithdraw {
  Crypto::Hash orderId;
};

typedef boost::variant<TransactionExtraPadding, TransactionExtraPublicKey, TransactionExtraNonce, TransactionExtraMergeMiningTag, tx_extra_message, TransactionExtraTTL, TransactionExtraAliasRelease, TransactionExtraAliasTransfer, TransactionExtraHeatCommitment, TransactionExtraColdMigration, TransactionExtraBurnReceipt, TransactionExtraLegacyBond, TransactionExtraLegacyBondClaim, TransactionExtraAmmSwap, TransactionExtraAmmAddLiquidity, TransactionExtraAmmRemoveLiquidity, TransactionExtraAmmCompound, TransactionExtraAmmClaim, TransactionExtraHeatMintAuth, TransactionExtraHeatSendAuth, TransactionExtraAmmSwapAuth, TransactionExtraLpAddAuth, TransactionExtraLpRemoveAuth, TransactionExtraOrderPlace, TransactionExtraOrderCancel, TransactionExtraMarketBuyAuth, TransactionExtraMarketSellAuth, TransactionExtraLimitDeposit, TransactionExtraLimitWithdraw> TransactionExtraField;

template<typename T>
bool findTransactionExtraFieldByType(const std::vector<TransactionExtraField>& tx_extra_fields, T& field) {
  auto it = std::find_if(tx_extra_fields.begin(), tx_extra_fields.end(),
    [](const TransactionExtraField& f) { return typeid(T) == f.type(); });

  if (tx_extra_fields.end() == it)
    return false;

  field = boost::get<T>(*it);
  return true;
}

bool parseTransactionExtra(const std::vector<uint8_t>& transactionExtra, std::vector<TransactionExtraField>& transactionExtraFields);
bool getMergeMiningTagFromExtra(const std::vector<uint8_t>& tx_extra, TransactionExtraMergeMiningTag& mm_tag);

}
