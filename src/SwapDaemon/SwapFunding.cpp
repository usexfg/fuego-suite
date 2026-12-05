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

#include "SwapFunding.h"
#include "FuegoRpcClient.h"
#include "Common/StringTools.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteCore/CryptoNoteBasic.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/TransactionExtra.h"

#include <openssl/crypto.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

namespace XfgSwap {

WalletOutput::~WalletOutput() {
  OPENSSL_cleanse(&outputSecret, sizeof(outputSecret));
}

namespace SwapFunding {

bool isOutputSpendable(uint64_t txBlockHeight, uint64_t unlockTime, uint64_t chainHeight,
                       uint64_t nowUnixSeconds) {
  if (chainHeight == 0) return false;
  if (txBlockHeight > UINT64_MAX - CryptoNote::parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE ||
      txBlockHeight + CryptoNote::parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE > chainHeight) {
    return false;
  }
  if (unlockTime == 0) return true;
  if (unlockTime < CryptoNote::parameters::CRYPTONOTE_MAX_BLOCK_NUMBER) {
    return unlockTime <= chainHeight - 1;
  }
  return unlockTime <= nowUnixSeconds;
}

bool selectFundingInputs(std::vector<WalletOutput> candidates, uint64_t required,
                         std::vector<WalletOutput>& selected, std::string& error) {
  selected.clear();
  std::sort(candidates.begin(), candidates.end(), [](const WalletOutput& a, const WalletOutput& b) {
    if (a.amount != b.amount) return a.amount > b.amount;
    const int byHash = std::memcmp(a.txHash.data, b.txHash.data, sizeof(a.txHash.data));
    if (byHash != 0) return byHash < 0;
    return a.outputIndex < b.outputIndex;
  });

  uint64_t covered = 0;
  uint64_t totalAvailable = 0;
  for (const WalletOutput& candidate : candidates) {
    totalAvailable = candidate.amount > UINT64_MAX - totalAvailable ? UINT64_MAX : totalAvailable + candidate.amount;
  }
  for (const WalletOutput& candidate : candidates) {
    if (covered >= required) break;
    if (selected.size() == MAX_FUNDING_INPUTS) {
      error = "funding needs more than " + std::to_string(MAX_FUNDING_INPUTS) +
              " inputs to reach " + std::to_string(required) +
              " atomic units; consolidate the wallet's outputs first";
      selected.clear();
      return false;
    }
    selected.push_back(candidate);
    covered = candidate.amount > UINT64_MAX - covered ? UINT64_MAX : covered + candidate.amount;
  }
  if (covered < required) {
    error = "insufficient spendable XFG: need " + std::to_string(required) +
            " atomic units (escrow plus network fee), the wallet has " + std::to_string(totalAvailable) +
            " in " + std::to_string(candidates.size()) + " unlocked, unspent outputs";
    selected.clear();
    return false;
  }
  error.clear();
  return true;
}

void dropOutputsSpentIn(std::vector<WalletOutput>& outputs, const KeyImageSet& spendingElsewhere) {
  outputs.erase(std::remove_if(outputs.begin(), outputs.end(),
                               [&](const WalletOutput& output) {
                                 return spendingElsewhere.count(output.keyImage) != 0;
                               }),
                outputs.end());
}

void dropOutputsWithoutRingPartners(std::vector<WalletOutput>& outputs,
                                    const std::function<bool(const WalletOutput&)>& hasRingPartners) {
  outputs.erase(std::remove_if(outputs.begin(), outputs.end(),
                               [&](const WalletOutput& output) { return !hasRingPartners(output); }),
                outputs.end());
}

void dropOutputsWithoutDecoys(FuegoRpcClient& rpc, std::vector<WalletOutput>& outputs) {
  std::map<uint64_t, std::vector<RandomOutputEntry>> partnersByAmount;
  dropOutputsWithoutRingPartners(outputs, [&](const WalletOutput& output) {
    auto cached = partnersByAmount.find(output.amount);
    if (cached == partnersByAmount.end()) {
      std::vector<RandomOutputEntry> fetched;
      if (!rpc.getRandomOutputs(output.amount, FUNDING_RING_SIZE, fetched)) fetched.clear();
      cached = partnersByAmount.emplace(output.amount, std::move(fetched)).first;
    }
    const auto others = std::count_if(cached->second.begin(), cached->second.end(),
                                      [&](const RandomOutputEntry& entry) { return entry.globalIndex != output.globalIndex; });
    return static_cast<size_t>(others) >= FUNDING_RING_SIZE - 1;
  });
}

bool InputReservations::selectAndReserve(std::vector<WalletOutput> candidates, uint64_t required,
                                         std::vector<WalletOutput>& selected, std::string& error) {
  std::lock_guard<std::mutex> lock(m_mutex);
  dropOutputsSpentIn(candidates, m_reserved);
  if (!selectFundingInputs(std::move(candidates), required, selected, error)) return false;
  for (const WalletOutput& input : selected) m_reserved.insert(input.keyImage);
  return true;
}

void InputReservations::release(const std::vector<WalletOutput>& inputs) {
  std::lock_guard<std::mutex> lock(m_mutex);
  for (const WalletOutput& input : inputs) m_reserved.erase(input.keyImage);
}

void InputReservations::reserveKeyImages(const KeyImageSet& keyImages) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_reserved.insert(keyImages.begin(), keyImages.end());
}

void InputReservations::releaseKeyImages(const KeyImageSet& keyImages) {
  std::lock_guard<std::mutex> lock(m_mutex);
  for (const Crypto::KeyImage& keyImage : keyImages) m_reserved.erase(keyImage);
}

size_t InputReservations::reservedCount() {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_reserved.size();
}

bool collectSpendableOutputs(FuegoRpcClient& rpc, const Crypto::SecretKey& spendSecret,
                             const Crypto::PublicKey& spendPublic,
                             const Crypto::SecretKey& viewSecret, uint64_t nowUnixSeconds,
                             std::vector<WalletOutput>& outputs, std::string& error) {
  outputs.clear();
  error.clear();
  std::vector<FuegoRpcWire::WalletTransferRef> refs;
  if (!rpc.getWalletTransfers(refs)) {
    error = "wallet RPC get_transfers failed";
    return false;
  }
  uint32_t chainHeight = 0;
  if (!rpc.getHeight(chainHeight)) {
    error = "node height unavailable";
    return false;
  }
  std::vector<Crypto::KeyImage> poolSpentImages;
  if (!rpc.getPoolSpentKeyImages(poolSpentImages)) {
    error = "node pool key images unavailable";
    return false;
  }
  const KeyImageSet poolSpent(poolSpentImages.begin(), poolSpentImages.end());

  std::set<std::string> seen;
  std::vector<std::string> spendableTxHashes;
  for (const FuegoRpcWire::WalletTransferRef& ref : refs) {
    if (!seen.insert(ref.txHashHex).second) continue;
    if (!isOutputSpendable(ref.blockHeight, ref.unlockTime, chainHeight, nowUnixSeconds)) continue;
    spendableTxHashes.push_back(ref.txHashHex);
  }
  const TransactionBatchFetcher fetchFromNode = [&rpc](const std::vector<std::string>& hashes,
                                                        std::map<std::string, CryptoNote::Transaction>& transactions) {
    return rpc.getTransactionsByHash(hashes, transactions);
  };
  const auto collectOwnedOutputs = [&](const std::string& txHashHex, const CryptoNote::Transaction& tx) {
    const Crypto::PublicKey txPublicKey = CryptoNote::getTransactionPublicKeyFromExtra(tx.extra);
    Crypto::KeyDerivation derivation;
    if (!Crypto::generate_key_derivation(txPublicKey, viewSecret, derivation)) return true;

    std::vector<uint64_t> globalIndexes;
    bool indexesFetched = false;
    for (size_t outputIndex = 0; outputIndex < tx.outputs.size(); ++outputIndex) {
      const CryptoNote::TransactionOutput& output = tx.outputs[outputIndex];
      if (output.target.type() != typeid(CryptoNote::KeyOutput)) continue;
      const Crypto::PublicKey& targetKey = boost::get<CryptoNote::KeyOutput>(output.target).key;
      Crypto::PublicKey expectedKey;
      if (!Crypto::derive_public_key(derivation, outputIndex, spendPublic, expectedKey) ||
          std::memcmp(&expectedKey, &targetKey, sizeof(expectedKey)) != 0) {
        continue;
      }

      WalletOutput owned;
      owned.amount = output.amount;
      owned.outputIndex = static_cast<uint32_t>(outputIndex);
      owned.outputKey = targetKey;
      if (!Common::podFromHex(txHashHex, owned.txHash)) continue;
      Crypto::derive_secret_key(derivation, outputIndex, spendSecret, owned.outputSecret);
      Crypto::generate_key_image(owned.outputKey, owned.outputSecret, owned.keyImage);

      if (poolSpent.count(owned.keyImage) != 0) continue;

      bool spent = false;
      if (!rpc.isKeyImageSpent(owned.keyImage, spent)) {
        error = "cannot check key image of " + txHashHex + ":" + std::to_string(outputIndex);
        return false;
      }
      if (spent) continue;

      if (!indexesFetched) {
        if (!rpc.getTransactionGlobalIndexes(txHashHex, globalIndexes)) {
          error = "cannot fetch global output indexes of " + txHashHex;
          return false;
        }
        indexesFetched = true;
      }
      if (outputIndex >= globalIndexes.size()) {
        error = "node returned too few global indexes for " + txHashHex;
        return false;
      }
      owned.globalIndex = globalIndexes[outputIndex];
      outputs.push_back(owned);
    }
    return true;
  };
  if (!visitTransactionsInBatches(spendableTxHashes, WALLET_TX_BATCH, fetchFromNode, collectOwnedOutputs)) {
    if (error.empty()) error = "cannot fetch the wallet's transactions from the node";
    return false;
  }
  dropOutputsSpentIn(outputs, poolSpent);
  error.clear();
  return true;
}

bool visitTransactionsInBatches(const std::vector<std::string>& txHashesHex, size_t maxBatch,
                                const TransactionBatchFetcher& fetch,
                                const std::function<bool(const std::string&, const CryptoNote::Transaction&)>& visit) {
  size_t next = 0;
  size_t limit = maxBatch;
  while (next < txHashesHex.size()) {
    size_t count = std::min(limit, txHashesHex.size() - next);
    std::map<std::string, CryptoNote::Transaction> batch;
    for (;;) {
      const std::vector<std::string> hashes(txHashesHex.begin() + next, txHashesHex.begin() + next + count);
      if (fetch(hashes, batch)) break;
      if (count == 1) return false;
      count = (count + 1) / 2;
      limit = count;
    }
    for (size_t i = next; i < next + count; ++i) {
      const auto found = batch.find(txHashesHex[i]);
      if (found == batch.end() || !visit(txHashesHex[i], found->second)) return false;
    }
    next += count;
  }
  return true;
}

bool buildFundingInput(FuegoRpcClient& rpc, const WalletOutput& owned,
                       SwapTxBuilder::FundingInput& input, std::string& error) {
  const size_t decoyCount = FUNDING_RING_SIZE - 1;
  std::vector<RandomOutputEntry> decoys;
  if (!rpc.getRandomOutputs(owned.amount, FUNDING_RING_SIZE, decoys)) {
    error = "decoy fetch failed for amount " + std::to_string(owned.amount);
    return false;
  }
  decoys.erase(std::remove_if(decoys.begin(), decoys.end(),
                              [&](const RandomOutputEntry& entry) { return entry.globalIndex == owned.globalIndex; }),
               decoys.end());
  if (decoys.size() < decoyCount) {
    error = "only " + std::to_string(decoys.size()) + " decoys exist for amount " +
            std::to_string(owned.amount) + ", need " + std::to_string(decoyCount);
    return false;
  }
  decoys.resize(decoyCount);

  struct RingMember {
    uint64_t globalIndex;
    Crypto::PublicKey key;
  };
  std::vector<RingMember> ring;
  ring.push_back({owned.globalIndex, owned.outputKey});
  for (const RandomOutputEntry& decoy : decoys) ring.push_back({decoy.globalIndex, decoy.outKey});
  std::sort(ring.begin(), ring.end(),
            [](const RingMember& a, const RingMember& b) { return a.globalIndex < b.globalIndex; });

  input = SwapTxBuilder::FundingInput{};
  input.amount = owned.amount;
  input.keyImage = owned.keyImage;
  input.secret = owned.outputSecret;
  for (size_t i = 0; i < ring.size(); ++i) {
    if (ring[i].globalIndex == owned.globalIndex) input.realIndex = i;
    input.ringGlobalIndices.push_back(static_cast<uint32_t>(ring[i].globalIndex));
    input.ringPubKeys.push_back(ring[i].key);
  }
  error.clear();
  return true;
}

PersistedBroadcast persistThenBroadcast(const std::function<bool()>& persist,
                                        const std::function<bool()>& broadcast) {
  if (!persist()) return PersistedBroadcast::NOT_PERSISTED;
  return broadcast() ? PersistedBroadcast::BROADCAST : PersistedBroadcast::REJECTED;
}

}  // namespace SwapFunding
}  // namespace XfgSwap

namespace XfgSwap {
namespace SwapFunding {

bool fundingTxKeyImages(const std::string& txHex, KeyImageSet& keyImages) {
  keyImages.clear();
  std::vector<uint8_t> blob;
  CryptoNote::Transaction tx;
  if (!Common::fromHex(txHex, blob) || !CryptoNote::fromBinaryArray(tx, blob)) return false;
  for (const CryptoNote::TransactionInput& input : tx.inputs) {
    const CryptoNote::KeyInput* keyInput = boost::get<CryptoNote::KeyInput>(&input);
    if (!keyInput) return false;
    keyImages.insert(keyInput->keyImage);
  }
  return !keyImages.empty();
}

FundingTxFate classifyRejectedFundingTx(const FundingTxProbe& probe, const KeyImageSet& keyImages) {
  const TxPresence before = probe.presence();
  if (before == TxPresence::PRESENT) return FundingTxFate::LIVE;
  if (before == TxPresence::UNKNOWN) return FundingTxFate::UNPROVEN;
  for (const Crypto::KeyImage& keyImage : keyImages) {
    bool spent = false;
    if (!probe.keyImageSpent(keyImage, spent) || !spent) continue;
    return probe.presence() == TxPresence::ABSENT ? FundingTxFate::DEAD_DOUBLE_SPEND : FundingTxFate::UNPROVEN;
  }
  return FundingTxFate::UNPROVEN;
}

}
}
