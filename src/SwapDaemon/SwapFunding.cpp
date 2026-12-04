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
#include "CryptoNoteCore/TransactionExtra.h"

#include <openssl/crypto.h>

#include <algorithm>
#include <cstring>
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

bool collectSpendableOutputs(FuegoRpcClient& rpc, const Crypto::SecretKey& spendSecret,
                             const Crypto::PublicKey& spendPublic,
                             const Crypto::SecretKey& viewSecret, uint64_t nowUnixSeconds,
                             std::vector<WalletOutput>& outputs, std::string& error) {
  outputs.clear();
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

  std::set<std::string> seen;
  for (const FuegoRpcWire::WalletTransferRef& ref : refs) {
    if (!seen.insert(ref.txHashHex).second) continue;
    if (!isOutputSpendable(ref.blockHeight, ref.unlockTime, chainHeight, nowUnixSeconds)) continue;

    CryptoNote::Transaction tx;
    if (!rpc.getTransaction(ref.txHashHex, tx)) {
      error = "cannot fetch wallet transaction " + ref.txHashHex;
      return false;
    }
    const Crypto::PublicKey txPublicKey = CryptoNote::getTransactionPublicKeyFromExtra(tx.extra);
    Crypto::KeyDerivation derivation;
    if (!Crypto::generate_key_derivation(txPublicKey, viewSecret, derivation)) continue;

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
      if (!Common::podFromHex(ref.txHashHex, owned.txHash)) continue;
      Crypto::derive_secret_key(derivation, outputIndex, spendSecret, owned.outputSecret);
      Crypto::generate_key_image(owned.outputKey, owned.outputSecret, owned.keyImage);

      bool spent = false;
      if (!rpc.isKeyImageSpent(owned.keyImage, spent)) {
        error = "cannot check key image of " + ref.txHashHex + ":" + std::to_string(outputIndex);
        return false;
      }
      if (spent) continue;

      if (!indexesFetched) {
        if (!rpc.getTransactionGlobalIndexes(ref.txHashHex, globalIndexes)) {
          error = "cannot fetch global output indexes of " + ref.txHashHex;
          return false;
        }
        indexesFetched = true;
      }
      if (outputIndex >= globalIndexes.size()) {
        error = "node returned too few global indexes for " + ref.txHashHex;
        return false;
      }
      owned.globalIndex = globalIndexes[outputIndex];
      outputs.push_back(owned);
    }
  }
  error.clear();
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
