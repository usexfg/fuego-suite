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

#pragma once

#include "FuegoRpcClient.h"
#include "SwapTxBuilder.h"
#include "crypto/crypto.h"
#include "crypto/hash.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace XfgSwap {

// A key output the wallet owns and can spend, with everything a ring signature needs.
// The one-time secret is wiped when the object is destroyed.
struct WalletOutput {
  uint64_t amount = 0;
  uint64_t globalIndex = 0;
  Crypto::Hash txHash{};
  uint32_t outputIndex = 0;
  Crypto::PublicKey outputKey{};
  Crypto::SecretKey outputSecret{};
  Crypto::KeyImage keyImage{};

  WalletOutput() = default;
  WalletOutput(const WalletOutput&) = default;
  WalletOutput& operator=(const WalletOutput&) = default;
  ~WalletOutput();
};

namespace SwapFunding {

// Bounds the funding tx size: each input carries a full ring signature.
constexpr size_t MAX_FUNDING_INPUTS = 16;

// Real output plus decoys; the same ring size fundEscrow has always used.
constexpr size_t FUNDING_RING_SIZE = 9;

// Strict reading of the unlock rules: a height lock must already be passed by the chain tip
// (no allowance for the consensus +1 delta), a time lock by the wall clock, and the output
// needs the standard spendable age. chainHeight is the node's block count.
bool isOutputSpendable(uint64_t txBlockHeight, uint64_t unlockTime, uint64_t chainHeight,
                       uint64_t nowUnixSeconds);

// Fewest inputs whose sum covers `required`. Candidates are ordered by amount descending,
// then tx hash, then output index, so the same wallet state always yields the same set.
// Fails with a message naming the shortfall or the input cap.
bool selectFundingInputs(std::vector<WalletOutput> candidates, uint64_t required,
                         std::vector<WalletOutput>& selected, std::string& error);

// Largest number of transactions requested from the node in one reply. A transaction can be 4 MB
// (CRYPTONOTE_MAX_TX_SIZE, twice that as hex), so the batch shrinks when the node cannot answer.
constexpr size_t WALLET_TX_BATCH = 16;

using TransactionBatchFetcher = std::function<bool(const std::vector<std::string>& txHashesHex,
                                                   std::map<std::string, CryptoNote::Transaction>& transactions)>;

// Fetches the transactions in batches of at most `maxBatch`, hands each to `visit` and drops it
// before the next batch, so memory holds one batch whatever the history length. A batch the fetcher
// refuses is split in half down to one transaction, and later batches keep the size that worked; a
// single refused transaction fails the walk.
// `visit` returns false to stop with an error.
bool visitTransactionsInBatches(const std::vector<std::string>& txHashesHex, size_t maxBatch,
                                const TransactionBatchFetcher& fetch,
                                const std::function<bool(const std::string&, const CryptoNote::Transaction&)>& visit);

// Derives every output of the wallet's confirmed transactions that is unspent, unlocked and
// aged. The daemon already holds the spend and view secrets (setMakerKeys / xfgViewKeyHex),
// so the wallet RPC supplies only the transaction list.
bool collectSpendableOutputs(FuegoRpcClient& rpc, const Crypto::SecretKey& spendSecret,
                             const Crypto::PublicKey& spendPublic,
                             const Crypto::SecretKey& viewSecret, uint64_t nowUnixSeconds,
                             std::vector<WalletOutput>& outputs, std::string& error);

// Fetches decoys at the input's amount (ring of FUNDING_RING_SIZE with the real output
// included, sorted by global index) and fills the builder input.
bool buildFundingInput(FuegoRpcClient& rpc, const WalletOutput& owned,
                       SwapTxBuilder::FundingInput& input, std::string& error);

struct KeyImageLess {
  bool operator()(const Crypto::KeyImage& a, const Crypto::KeyImage& b) const {
    return std::memcmp(&a, &b, sizeof(Crypto::KeyImage)) < 0;
  }
};
using KeyImageSet = std::set<Crypto::KeyImage, KeyImageLess>;

// Removes every output whose key image is in `spendingElsewhere` (pool-pending spends).
void dropOutputsSpentIn(std::vector<WalletOutput>& outputs, const KeyImageSet& spendingElsewhere);

// An output can only be spent in a ring when FUNDING_RING_SIZE - 1 other outputs of its denomination
// exist. The chunks of a fresh claim or refund payout on a young chain often have none; they are
// not offered to input selection, so one rare chunk cannot block a funding the other outputs cover.
void dropOutputsWithoutRingPartners(std::vector<WalletOutput>& outputs,
                                    const std::function<bool(const WalletOutput&)>& hasRingPartners);
void dropOutputsWithoutDecoys(FuegoRpcClient& rpc, std::vector<WalletOutput>& outputs);

// Inputs chosen by fundings that have not reached the node's pool yet. Choosing and reserving
// happen under one lock, so two concurrent fundings never receive the same output.
class InputReservations {
public:
  bool selectAndReserve(std::vector<WalletOutput> candidates, uint64_t required,
                        std::vector<WalletOutput>& selected, std::string& error);
  void release(const std::vector<WalletOutput>& inputs);
  void reserveKeyImages(const KeyImageSet& keyImages);
  void releaseKeyImages(const KeyImageSet& keyImages);
  size_t reservedCount();

private:
  std::mutex m_mutex;
  KeyImageSet m_reserved;
};

// Key images of every input of a serialized funding tx.
bool fundingTxKeyImages(const std::string& txHex, KeyImageSet& keyImages);

// What the chain proves about a funding tx the node has not accepted. DEAD_DOUBLE_SPEND needs the
// tx absent from the main chain both before and after finding one of its key images spent on the
// main chain: that spend belongs to another tx, so this one can never confirm. A rejection
// without that proof stays UNPROVEN, because "Failed" alone also covers a full pool or a node
// that is not synced.
enum class FundingTxFate { LIVE, UNPROVEN, DEAD_DOUBLE_SPEND };
struct FundingTxProbe {
  std::function<TxPresence()> presence;
  std::function<bool(const Crypto::KeyImage&, bool&)> keyImageSpent;
};
FundingTxFate classifyRejectedFundingTx(const FundingTxProbe& probe, const KeyImageSet& keyImages);

enum class PersistedBroadcast { NOT_PERSISTED, REJECTED, BROADCAST };

// A funding tx is irreversible once the node has seen it, so its hash and hex are written
// first. If the write fails the tx is never sent.
PersistedBroadcast persistThenBroadcast(const std::function<bool()>& persist,
                                        const std::function<bool()>& broadcast);

}  // namespace SwapFunding
}  // namespace XfgSwap
