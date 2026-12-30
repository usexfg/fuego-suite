// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2012-2016 The CryptoNote developers, The Bytecoin developers, The Monero developers
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2018-2019 The Ryo Currency Developers
// Copyright (c) 2014-2017 XDN developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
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

#include "Blockchain.h"
#include "DigmMintEngine.h"
#include "HeatwaveRefusal.h"

#include <algorithm>
#include <cstring>
#include <numeric>
#include <cstdio>
#include <cmath>
#include <set>
#include <boost/foreach.hpp>
#include "../Common/MathUtils.h"
#include "../Common/int-util.h"
#include "../Common/ScopeExit.h"
#include "../Common/ShuffleGenerator.h"
#include "../Common/StdInputStream.h"
#include "../Common/StdOutputStream.h"
#include "../Rpc/CoreRpcServerCommandsDefinitions.h"
#include "../Serialization/BinarySerializationTools.h"
#include "../Serialization/SerializationOverloads.h"
#include "CryptoNoteTools.h"
#include "TransactionExtra.h"
#include "AliasOwnerRule.h"
#include "SubaddressTx.h"
#include "../crypto/crypto.h"
#include "../crypto/SwapNote.h"
#include "../Common/StringTools.h"
#include "CommitmentIndex.h"
#include "NoteDenominations.h"
#include "CryptoNoteConfig.h"
#include "OutputTargets.h"
#include "OrderbookIndex.h"
#include "OrderbookMempool.h"
#include "OrderbookAuction.h"
#include "OrderbookTypes.h"
#include "MarketOrderExecutor.h"
#include "PoolOrderOrchestrator.h"
#include "parallel_hashmap/phmap_dump.h"

using namespace Logging;
using namespace Common;

namespace {

std::string appendPath(const std::string& path, const std::string& fileName) {
  std::string result = path;
  if (!result.empty()) {
    result += '/';
  }

  result += fileName;
  return result;
}

}

namespace std {
bool operator<(const Crypto::Hash& hash1, const Crypto::Hash& hash2) {
  return memcmp(&hash1, &hash2, Crypto::HASH_SIZE) < 0;
}

bool operator<(const Crypto::KeyImage& keyImage1, const Crypto::KeyImage& keyImage2) {
  return memcmp(&keyImage1, &keyImage2, 32) < 0;
}
}

#define CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER 32  // v32: the usable ring outputs of the v11 ring minimum (a cache built before has none). v31: HEAT notes, CDs, LP shares and pool markers are tag 0x8 note outputs and v11 blocks refuse tag 0x4 (a cache built before holds v11 commitment outputs). v30: the epoch swap-fee counters (current_epoch_swap_fees, total_swap_fees_collected) were fed by an RPC no block carries, so a cache built with a nonzero value replays. v29: the legacy spend cap keeps retired commitments and spends before the heatwave (a v28 cache counts retired burns as ring-spendable). v28: Phase 0 note rules: the legacy spend cap keeps spent and ring-spendable counts per index and counts commitment transfers (a cache built before has no counts or undercounts them), and HEAT dust is credited to the AuntPoLHearth HEAT reserve. v27: 0xFF AuntPoL fund carries HEAT only (a cache built before may hold XFG fund credits). v26: AuntPoL fee carry (auntpol_fee_carry_xfg) in state and epoch snapshots. v25: vault UTXOs no longer carry an output key (vault keys removed). v24: alias tags in v11 blocks are not applied (a cache built before keeps them). v23: re-mint burns are a generic tag (remint_burned_xfg, reminted_xfg, remint_by_height). v22: quarterly alias re-mint to the dev fund (reminted_xfg, remint_by_height). v21: alias registration fees burned from v11 (remint_burned_xfg). v20: HEAT supply counts only XFG-valued CD fees as new (cd_fee_heat_from_xfg). v19: limit deposits carry withdrawnHeight; orderbook snapshots carry pruned deposits. v18: v18: orderbook auction state and its rollback records are cached (forces replay: a v17 cache has none, and a node restarted from one re-entered bootstrap and forked)
#define CURRENT_BLOCKCHAININDICES_STORAGE_ARCHIVE_VER 1

namespace CryptoNote {
class BlockCacheSerializer;
class BlockchainIndicesSerializer;
} // namespace CryptoNote

namespace CryptoNote {

namespace {

bool addChecked(uint64_t& sum, uint64_t value) {
  if (sum > UINT64_MAX - value) return false;
  sum += value;
  return true;
}

// A v11 swap's Hearth fee, reconstructed from the net output the taker
// declared: gross = output ÷ 99%, fee = gross − output. Settlement debits the
// CD share from the reserves; the maker share, and anything the taker left
// below the curve, stays with the LPs. The split is versioned — v11 gives the
// maker 70%, v12 the CD pool — so the block's own major version must be passed
// through. It depends only on the declared output, so a reversal recomputes it
// exactly.
uint64_t swapCdFeeOut(uint64_t output, uint8_t majorVersion) {
  const uint64_t div = parameters::HEARTH_FEE_DIVISOR;
  const uint64_t bps = parameters::HEARTH_FEE_BPS;
  const uint64_t gross = static_cast<uint64_t>(((uint128_t)output * div) / (div - bps));
  const uint64_t fee = gross > output ? gross - output : 0;
  return static_cast<uint64_t>(
      ((uint128_t)fee * hearthCdSharePct(majorVersion)) / 100);
}

// The CD share enters cdHearthFeeAccumulator in HEAT. A HEAT→XFG swap's fee is
// XFG, valued at the TWAP of the blocks before this one. At the post-swap spot
// price, a swap that spiked the price credited many times the fee's worth to
// CD yield — unbacked HEAT at the next epoch mint. With no TWAP yet the XFG
// share stays in the reserves. The TWAP excludes the swap's own block, so a
// reversal computes the same share.
struct SwapCdShare {
  uint64_t fromReserve = 0;  // leaves the output reserve
  uint64_t heat = 0;         // credited to cdHearthFeeAccumulator
};

SwapCdShare swapCdShare(uint8_t direction, uint64_t output, uint64_t twap,
                        uint8_t majorVersion) {
  SwapCdShare share;
  const uint64_t cdFeeOut = swapCdFeeOut(output, majorVersion);
  if (direction == 0) {
    share.fromReserve = cdFeeOut;
    share.heat = cdFeeOut;
    return share;
  }
  const uint128_t heat = ((uint128_t)cdFeeOut * twap) / parameters::COIN;
  if (twap == 0 || heat > UINT64_MAX) {
    return share;
  }
  share.fromReserve = cdFeeOut;
  share.heat = static_cast<uint64_t>(heat);
  return share;
}

// Tags with no place before v11: HEAT and Hearth settlement, the retired legacy
// AMM LP tags, and the 0x08 burn tag.
}  // namespace

// Declared in TransactionExtra.h so prevalidate_miner_transaction and the tests
// share ONE settlement-tag list. See the comment there: the previous hand-written
// coinbase blacklist had drifted from this function and let the retired legacy LP
// tags through, which a miner could use to set AMM reserves network-wide.
bool isHeatwaveTag(const TransactionExtraField& f) {
  using namespace CryptoNote;
  return f.type() == typeid(TransactionExtraHeatCommitment) ||
         f.type() == typeid(TransactionExtraHeatMintAuth) ||
         f.type() == typeid(TransactionExtraHeatSendAuth) ||
         f.type() == typeid(TransactionExtraAmmSwapAuth) ||
         f.type() == typeid(TransactionExtraAmmSwap) ||
         f.type() == typeid(TransactionExtraAmmAddLiquidity) ||
         f.type() == typeid(TransactionExtraAmmRemoveLiquidity) ||
         f.type() == typeid(TransactionExtraAmmCompound) ||
         f.type() == typeid(TransactionExtraAmmClaim) ||
         f.type() == typeid(TransactionExtraLpAddAuth) ||
         f.type() == typeid(TransactionExtraLpRemoveAuth) ||
         f.type() == typeid(TransactionExtraOrderPlace) ||
         f.type() == typeid(TransactionExtraOrderCancel) ||
         f.type() == typeid(TransactionExtraMarketBuyAuth) ||
         f.type() == typeid(TransactionExtraMarketSellAuth) ||
         f.type() == typeid(TransactionExtraLimitDeposit) ||
         f.type() == typeid(TransactionExtraLimitWithdraw) ||
         f.type() == typeid(TransactionExtraAuntPolFund) ||
         f.type() == typeid(TransactionExtraCdCreationFee) ||
         f.type() == typeid(TransactionExtraRemintBurn) ||
         f.type() == typeid(TransactionExtraAuntPolFee) ||
         f.type() == typeid(TransactionExtraHeatDust) ||
         f.type() == typeid(TransactionExtraCdBonusClaim);
}

bool carriesHeatwaveTagAt(const Transaction& tx, uint8_t blockMajorVersion) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtraAt(tx.extra, fields, blockMajorVersion)) return false;
  for (const auto& f : fields) {
    if (isHeatwaveTag(f)) return true;
  }
  return false;
}

bool carriesHeatwaveTag(const Transaction& tx) {
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) return false;
  for (const auto& f : fields) {
    if (isHeatwaveTag(f)) return true;
  }
  return false;
}

namespace {

// Alias owners are parsed by every node; a funsa owner is a v11 address form.
bool parseAliasOwnerAddress(const CryptoNote::Currency& currency, const std::string& owner,
                            uint8_t blockMajorVersion, CryptoNote::AccountPublicAddress& address) {
  bool isSubaddress = false;
  if (!currency.parseAccountAddressString(owner, address, isSubaddress)) {
    return false;
  }
  return !isSubaddress || CryptoNote::funsaSubaddressActivated(blockMajorVersion);
}

// The owner signs cn_fast_hash(alias || ownerHash || [newOwnerHash] || operation).
Crypto::Hash aliasOwnershipChallenge(const std::string& alias, const Crypto::Hash& ownerHash,
                                     const Crypto::Hash* newOwnerHash, uint8_t operation) {
  std::vector<uint8_t> preimage(alias.begin(), alias.begin() + 8);
  preimage.insert(preimage.end(), ownerHash.data, ownerHash.data + sizeof(ownerHash.data));
  if (newOwnerHash) {
    preimage.insert(preimage.end(), newOwnerHash->data, newOwnerHash->data + sizeof(newOwnerHash->data));
  }
  preimage.push_back(operation);
  Crypto::Hash challenge;
  Crypto::cn_fast_hash(preimage.data(), preimage.size(), challenge);
  return challenge;
}

const uint8_t ALIAS_RELEASE_OPERATION = 0x00;
const uint8_t ALIAS_TRANSFER_OPERATION = 0x01;

// XFG a block's transaction burns into the banking index: a 0x08 tag's
// amount (historical), or from v11 a HEAT mint's declared burn, which
// validateSettlement holds to the XFG the transaction destroys. Every burn is
// routed alike — all of it to the burn tally, MINT_BURN_EF_PCT to the Eternal
// Flame (which the block reward re-emits), MINT_BURN_PWR_PCT to the PWR.
//
// The v11 mint premium is not a burn. It is withheld from the minter inside
// the declared burn and credited to the AuntPoLHearth XFG leg, paired with the HEAT
// it mints for the HEAT leg. Only the remainder is destroyed, so only the
// remainder may feed the burn tallies, the Eternal Flame, or the PWR.
uint64_t bankedBurn(const CryptoNote::TransactionExtraField& f, uint8_t blockMajorVersion) {
  using namespace CryptoNote;
  if (f.type() == typeid(TransactionExtraHeatCommitment)) {
    return boost::get<TransactionExtraHeatCommitment>(f).amount;
  }
  if (blockMajorVersion >= BLOCK_MAJOR_VERSION_11 && f.type() == typeid(TransactionExtraHeatMintAuth)) {
    const auto& auth = boost::get<TransactionExtraHeatMintAuth>(f);
    if (!mintPremiumFundsXfgLeg(blockMajorVersion)) return auth.xfgBurned;
    const uint64_t premiumXfg = heatMintPremiumXfg(auth.xfgBurned, blockMajorVersion);
    return (auth.xfgBurned > premiumXfg) ? (auth.xfgBurned - premiumXfg) : 0;
  }
  return 0;
}

// A commitment output that is a CD, the only time-locked commitment. LP,
// swap-receive, DIGM and pool markers and plain HEAT are not CDs and never earn.
bool isCdOutputTerm(uint32_t term) {
  return CryptoNote::isCdCommitmentTerm(term);
}

// XFG a transaction's alias registrations owe from v11: the fee for every
// registration except reserved ones (aliasType 0), paid by a re-mint burn in
// the same transaction. Testnet registers free, as it did when the fee went to
// the dev fund.
uint64_t aliasRegistrationFees(const std::vector<CryptoNote::TransactionExtraField>& fields, bool testnet) {
  using namespace CryptoNote;
  if (testnet) return 0;
  uint64_t burn = 0;
  for (const auto& f : fields) {
    if (f.type() != typeid(TransactionExtraAliasRegistration)) continue;
    const auto& reg = boost::get<TransactionExtraAliasRegistration>(f);
    if (reg.isValid() && reg.aliasType != 0) burn += parameters::ALIAS_REGISTRATION_FEE;
  }
  return burn;
}

bool carriesAliasTag(const std::vector<CryptoNote::TransactionExtraField>& fields) {
  using namespace CryptoNote;
  return std::any_of(fields.begin(), fields.end(), [](const TransactionExtraField& f) {
    return f.type() == typeid(TransactionExtraAliasRegistration) ||
           f.type() == typeid(TransactionExtraAliasRelease) ||
           f.type() == typeid(TransactionExtraAliasTransfer);
  });
}

uint64_t declaredRemintBurn(const CryptoNote::Transaction& tx) {
  using namespace CryptoNote;
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) return 0;
  for (const auto& f : fields) {
    if (f.type() == typeid(TransactionExtraRemintBurn)) return boost::get<TransactionExtraRemintBurn>(f).amountXfg;
  }
  return 0;
}

// Hearth, AuntPoLHearth, PWR and limit-order tags change state from v11 on.
// pushTransaction and popTransaction both ask this, so a tag in an earlier
// block is neither applied nor reversed.
bool heatwaveStateTagsApply(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11;
}

// XFG per HEAT as released 1.10.x nodes price a v10 mint: the pool's reserve
// ratio, or 1 while the pool is empty.
CryptoNote::FixedPoint64 v10PoolRate(const CryptoNote::AmmPoolState& pool) {
  return (!pool.isEmpty() && pool.reserveHeat > 0)
      ? CryptoNote::FixedPoint64::fromRatio(pool.reserveXfg, pool.reserveHeat)
      : CryptoNote::FixedPoint64::fromUint64(1);
}

uint64_t declaredAuntPolFee(const CryptoNote::Transaction& tx) {
  using namespace CryptoNote;
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) return 0;
  for (const auto& f : fields) {
    if (f.type() == typeid(TransactionExtraAuntPolFee)) return boost::get<TransactionExtraAuntPolFee>(f).amount;
  }
  return 0;
}

// From v11 an output later spent in a ring of its amount is a note of its
// asset. CD terms, LP shares and DIGM are ring-spendable by amount but are
// positions that keep exact amounts by design, as are markers and escrows.
bool followsNoteRule(const CryptoNote::Currency& currency, const CryptoNote::TransactionOutput& out) {
  using namespace CryptoNote;
  const auto& type = out.target.type();
  if (type == typeid(KeyOutput)) return isCanonicalNote(AssetType::XFG, out.amount);
  if (type == typeid(MultisignatureOutput) || type == typeid(TransactionOutputSwapEscrow)) return true;
  const auto termOutput = termOf(out.target);
  if (!termOutput) return false;
  const uint32_t term = *termOutput;
  if (term == parameters::HEAT_TERM || term == parameters::TERM_REGULAR) return isCanonicalNote(AssetType::HEAT, out.amount);
  if (term == parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG) return isCanonicalNote(AssetType::XFG, out.amount);
  return term == parameters::DEPOSIT_TERM_LP || term == parameters::DEPOSIT_TERM_POOL_XFG ||
         term == parameters::DEPOSIT_TERM_POOL_HEAT || term == parameters::DIGM_TERM ||
         (term >= currency.depositMinTerm() && term <= currency.depositMaxTerm());
}

uint64_t declaredHeatDust(const CryptoNote::Transaction& tx) {
  using namespace CryptoNote;
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) return 0;
  for (const auto& f : fields) {
    if (f.type() == typeid(TransactionExtraHeatDust)) return boost::get<TransactionExtraHeatDust>(f).amountHeat;
  }
  return 0;
}

uint64_t declaredCdCreationFee(const CryptoNote::Transaction& tx) {
  using namespace CryptoNote;
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) return 0;
  for (const auto& f : fields) {
    if (f.type() == typeid(TransactionExtraCdCreationFee)) return boost::get<TransactionExtraCdCreationFee>(f).amountXfg;
  }
  return 0;
}

bool isSettlementTag(const CryptoNote::TransactionExtraField& f) {
  using namespace CryptoNote;
  return f.type() == typeid(TransactionExtraHeatMintAuth) ||
         f.type() == typeid(TransactionExtraHeatSendAuth) ||
         f.type() == typeid(TransactionExtraAmmSwapAuth) ||
         f.type() == typeid(TransactionExtraMarketBuyAuth) ||
         f.type() == typeid(TransactionExtraMarketSellAuth) ||
         f.type() == typeid(TransactionExtraLimitDeposit) ||
         f.type() == typeid(TransactionExtraLimitWithdraw) ||
         f.type() == typeid(TransactionExtraOrderCancel) ||
         f.type() == typeid(TransactionExtraLpAddAuth) ||
         f.type() == typeid(TransactionExtraLpRemoveAuth) ||
         f.type() == typeid(TransactionExtraAuntPolFund);
}

}  // namespace

// custom serialization to speedup cache loading
bool serialize(std::vector<std::pair<TxIndex, uint16_t>>& value, Common::StringView name, CryptoNote::ISerializer& s) {
  const size_t elementSize = sizeof(std::pair<TxIndex, uint16_t>);
  size_t size = value.size() * elementSize;

  if (!s.beginArray(size, name)) {
    return false;
  }

  if (s.type() == CryptoNote::ISerializer::INPUT) {
    if (size % elementSize != 0) {
      throw std::runtime_error("Invalid vector size");
    }
    value.resize(size / elementSize);
  }

  if (s.type() == CryptoNote::ISerializer::OUTPUT && size) {
    // The raw dump below writes struct padding bytes, which are uninitialized
    // memory. Zero them so the cache file is deterministic and never leaks
    // stale heap/stack content.
    for (auto& p : value) {
      memset(reinterpret_cast<char*>(&p) + offsetof(TxIndex, transaction) + sizeof(uint16_t), 0, 2);
      memset(reinterpret_cast<char*>(&p) + sizeof(TxIndex) + sizeof(uint16_t), 0, 2);
    }
  }

  if (size) {
    s.binary(value.data(), size, "");
  }

  s.endArray();
  return true;
}

void serialize(TxIndex& value, ISerializer& s) {
  s(value.block, "block");
  s(value.transaction, "tx");
}

void serialize(Blockchain::LimitDepositInfo& value, ISerializer& s) {
  s(value.side, "side");
  s(value.amount, "amount");
  s(value.targetPrice, "targetPrice");
  s(value.expiration, "expiration");
  s(value.addressHash, "addressHash");
  s(value.proceedsXfg, "proceedsXfg");
  s(value.proceedsHeat, "proceedsHeat");
  s(value.depositedAmount, "depositedAmount");
  s(value.withdrawnAmount, "withdrawnAmount");
  s(value.createdHeight, "createdHeight");
  s(value.withdrawnHeight, "withdrawnHeight");
  s(value.withdrawn, "withdrawn");
  s(value.expired, "expired");
}

class BlockCacheSerializer {

public:
  BlockCacheSerializer(Blockchain& bs, const Crypto::Hash lastBlockHash, ILogger& logger) :
    m_bs(bs), m_lastBlockHash(lastBlockHash), m_loaded(false), logger(logger, "BlockCacheSerializer") {
  }

  void load(const std::string& filename) {
    try {
      std::ifstream stdStream(filename, std::ios::binary);
      if (!stdStream) {
        return;
      }

      StdInputStream stream(stdStream);
      BinaryInputStreamSerializer s(stream);
      CryptoNote::serialize(*this, s);
    } catch (std::exception& e) {
      logger(WARNING) << "loading failed: " << e.what();
    }
  }

  bool save(const std::string& filename) {
    try {
      std::ofstream file(filename, std::ios::binary);
      if (!file) {
        return false;
      }

      StdOutputStream stream(file);
      BinaryOutputStreamSerializer s(stream);
      CryptoNote::serialize(*this, s);
    } catch (std::exception&) {
      return false;
    }

    return true;
  }

  void serialize(ISerializer& s) {
    auto start = std::chrono::steady_clock::now();

    uint8_t version = CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER;
    s(version, "version");

    // Ignore versions this binary does not understand (old or newer than the
    // current archive schema); rebuild instead of parsing an unknown layout
    // under the current one.
    if (version != CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER) {
      return;
    }

    std::string operation;
    if (s.type() == ISerializer::INPUT) {
      operation = "- loading ";
      Crypto::Hash blockHash;
      s(blockHash, "last_block");

      if (blockHash != m_lastBlockHash) {
        return;
      }

    } else {
      operation = "- saving ";
      s(m_lastBlockHash, "last_block");
    }

    logger(INFO) << operation << "block index...";
    s(m_bs.m_blockIndex, "block_index");

      logger(INFO) << operation << "transaction map";
      if (s.type() == ISerializer::INPUT)
      {
        phmap::BinaryInputArchive ar_in(appendPath(m_bs.m_config_folder, "transactionsmap.dat").c_str());
        m_bs.m_indexManager.transactionMap().load(ar_in);
      }
      else
      {
        phmap::BinaryOutputArchive ar_out(appendPath(m_bs.m_config_folder, "transactionsmap.dat").c_str());
        m_bs.m_indexManager.transactionMap().dump(ar_out);
      }

      logger(INFO) << operation << "spent keys";
      if (s.type() == ISerializer::INPUT)
      {
        phmap::BinaryInputArchive ar_in(appendPath(m_bs.m_config_folder, "spentkeys.dat").c_str());
        m_bs.m_indexManager.spentKeys().load(ar_in);
      }
      else
      {
        phmap::BinaryOutputArchive ar_out(appendPath(m_bs.m_config_folder, "spentkeys.dat").c_str());
        m_bs.m_indexManager.spentKeys().dump(ar_out);
      }

      logger(INFO) << operation << "outputs";
      s(m_bs.m_indexManager.outputs().data(), "outputs");

      logger(INFO) << operation << "multi-signature outputs";
      s(m_bs.m_indexManager.multisigOutputs().data(), "multisig_outputs");

      logger(INFO) << operation << "banking index";
      s(m_bs.m_bankingIndex, "banking_index");

      logger(INFO) << operation << "commitment index";
      s(m_bs.m_commitmentIndex, "commitment_index");

      logger(INFO) << operation << "commitment outputs";
      s(m_bs.m_indexManager.commitmentOutputs().data(), "commitment_outputs");

      logger(INFO) << operation << "legacy spend cap";
      s(m_bs.m_legacySpendCap, "legacy_spend_cap");

      logger(INFO) << operation << "usable ring outputs";
      s(m_bs.m_usableRingOutputs, "usable_ring_outputs");

      logger(INFO) << operation << "fee pool state";
      s(m_bs.m_feePoolBalance, "fee_pool_balance");
      s(m_bs.m_currentEpochAuntPolFees, "current_epoch_auntpol_fees");
      s(m_bs.m_totalCdLocked, "total_cd_locked");
      s(m_bs.m_auntPolBalance, "auntpol_balance");
      s(m_bs.m_auntPolHearthHeatReserve, "auntpol_hearth_heat_reserve");
      s(m_bs.m_auntPolHearthXfgReserve, "auntpol_hearth_xfg_reserve");
      s(m_bs.m_auntPolHearthReserve, "auntpol_hearth_reserve");
      s(m_bs.m_auntPolSwapFeeXfg, "auntpol_swap_fee_xfg");
      s(m_bs.m_auntPolHearthPendingXfg, "auntpol_hearth_counter_xfg");
       s(m_bs.m_pwrBurnedXfgPendingHeat, "pwr_balance");
       s(m_bs.m_pwrHeatBalance, "pwr_heat_balance");
      s(m_bs.m_bonusVaultBalance, "rollover_vault_balance");
      s(m_bs.m_bonusVaultPendingXfg, "bonus_vault_pending_xfg");
      s(m_bs.m_auntPolFeeCarryXfg, "auntpol_fee_carry_xfg");
      s(m_bs.m_totalAuntPolFeesCollected, "total_auntpol_fees_collected");
      s(m_bs.m_totalCdInterestPaid, "total_cd_interest_paid");
      s(m_bs.m_totalAuntPolAccrued, "total_auntpol_accrued");
      s(m_bs.m_totalRolloverAccrued, "total_rollover_accrued");
      s(m_bs.m_vault, "auntpol_vault");
      s(m_bs.m_vaultUtxoCounter, "vault_utxo_counter");

      logger(INFO) << operation << "HEAT/AMM/PI state";
      s(m_bs.m_heatSupply, "heat_supply");
      s(m_bs.m_cdFeeHeatFromXfg, "cd_fee_heat_from_xfg");
      s(m_bs.m_remintBurnedXfg, "remint_burned_xfg");
      s(m_bs.m_remintedXfg, "reminted_xfg");
      s(m_bs.m_remintByHeight, "remint_by_height");
      s(m_bs.m_heatOnDeposit, "heat_on_deposit");
      s(m_bs.m_cdExpiryByEpoch, "cd_expiry_by_epoch");
      s(m_bs.m_digmSupply, "digm_supply");
      s(m_bs.m_ammPool, "amm_pool");
      s(m_bs.m_seedLpShares, "seed_lp_shares");
      s(m_bs.m_poolLockedXfg, "pool_locked_xfg");
      s(m_bs.m_poolLockedHeat, "pool_locked_heat");
      s(m_bs.m_lpCommitmentShares, "lp_commitment_shares");
      s(m_bs.m_twapBlockCount, "twap_block_count");
      {
        std::vector<std::pair<uint32_t, uint64_t>> spots(m_bs.m_blockSpotHistory.begin(),
                                                         m_bs.m_blockSpotHistory.end());
        s(spots, "block_spot_history");
        if (s.type() == ISerializer::INPUT)
          m_bs.m_blockSpotHistory.assign(spots.begin(), spots.end());
      }
      {
        uint64_t twap_lo = (uint64_t)(m_bs.m_twapAccumulator & 0xFFFFFFFFFFFFFFFFULL);
        uint64_t twap_hi = (uint64_t)(m_bs.m_twapAccumulator >> 64);
        s(twap_lo, "twap_lo");
        s(twap_hi, "twap_hi");
        if (s.type() == ISerializer::INPUT)
          m_bs.m_twapAccumulator = ((uint128_t)twap_hi << 64) | twap_lo;
      }
      s(m_bs.m_cdYieldPool, "cd_yield_pool");
      s(m_bs.m_cdReserve, "cd_reserve");
      s(m_bs.m_heatCdFeePool, "heat_cd_fee_pool");
      s(m_bs.m_protocolLpShares, "protocol_lp_shares");
      s(m_bs.m_auntPolHearthYield, "auntpol_hearth_yield");
      s(m_bs.m_bootstrapRepaid, "bootstrap_repaid");
      s(m_bs.m_bootstrapXfgOwed, "bootstrap_xfg_owed");
      s(m_bs.m_bootstrapHeatOwed, "bootstrap_heat_owed");
      s(m_bs.m_bootstrapRepaymentVault, "bootstrap_repayment_vault");

      // Resting limit-order deposits are consensus escrow state: without
      // persistence, a daemon restart orphans the pending reserves (funds
      // become permanently unclaimable). Appended at the end of the archive
      // so older caches load unchanged; tolerate EOF from pre-v12 caches.
      try {
        s(m_bs.m_limitDeposits, "limit_deposits");
      } catch (std::exception&) {
        if (s.type() == ISerializer::INPUT) {
          m_bs.m_limitDeposits.clear();
        } else {
          throw;
        }
      }
      if (s.type() == ISerializer::INPUT) {
        m_bs.rebuildLimitOrderIndex();
      }

      // Alias registry: without persistence, every registered/released/
      // transferred alias was wiped on every normal daemon restart (only
      // rebuildCache(), which runs on cache-load failure, ever repopulated
      // it). Appended at the end so older caches load unchanged; on a
      // pre-this-fix cache the index just stays at its constructor-seeded
      // reserved-alias-only state, same as before.
      try {
        s(m_bs.m_aliasIndex, "alias_index");
      } catch (std::exception&) {
        if (s.type() != ISerializer::INPUT) {
          throw;
        }
      }

      // Rollback history. Without these a pop after a clean restart silently
      // skips its reversal: the epoch branch is guarded on m_epochSnapshots
      // being non-empty, and the vault branch on finding the transaction in
      // m_vaultSpentByTx. init() reaches popBlock with provably-empty deques
      // via rollbackBlockchainTo() on a checkpoint or upgrade-height mismatch,
      // so this is deterministic rather than a rare race. A crash was already
      // safe only because it forces rebuildCache(), which replays and rebuilds
      // them; a clean shutdown is the case that reproduced the corruption.
      try {
        // std::deque has no serializer overload; round-trip through vectors.
        std::vector<uint32_t> epochHeights;
        std::vector<Blockchain::EpochStateSnapshot> epochSnaps;
        if (s.type() != ISerializer::INPUT) {
          for (const auto& kv : m_bs.m_epochSnapshots) {
            epochHeights.push_back(kv.first);
            epochSnaps.push_back(kv.second);
          }
        }
        s(epochHeights, "epoch_snapshot_heights");
        s(epochSnaps, "epoch_snapshots");
        if (s.type() == ISerializer::INPUT) {
          m_bs.m_epochSnapshots.clear();
          size_t n = std::min(epochHeights.size(), epochSnaps.size());
          for (size_t i = 0; i < n; ++i) {
            m_bs.m_epochSnapshots.emplace_back(epochHeights[i], epochSnaps[i]);
          }
        }
        s(m_bs.m_vaultSpentByTx, "vault_spent_by_tx");
        // Mint-premium credits share the vault rollback contract: without
        // them a pop after a clean restart cannot debit the reserve it
        // credited.
        s(m_bs.m_mintPremiumHeatByTx, "mint_premium_heat_by_tx");
      } catch (std::exception&) {
        if (s.type() == ISerializer::INPUT) {
          m_bs.m_epochSnapshots.clear();
          m_bs.m_vaultSpentByTx.clear();
          m_bs.m_mintPremiumHeatByTx.clear();
        } else {
          throw;
        }
      }

      // Alias rollback history must survive a clean restart just like the
      // alias index. Cache v13 forces replay of older caches so previously
      // transferred aliases also pick up their current resolved address.
      std::vector<uint32_t> aliasUndoHeights;
      std::vector<std::vector<AliasUndoOp>> aliasUndoOps;
      if (s.type() != ISerializer::INPUT) {
        for (const auto& kv : m_bs.m_aliasUndoLog) {
          aliasUndoHeights.push_back(kv.first);
          aliasUndoOps.push_back(kv.second);
        }
      }
      s(aliasUndoHeights, "alias_undo_heights");
      s(aliasUndoOps, "alias_undo_ops");
      if (s.type() == ISerializer::INPUT) {
        if (aliasUndoHeights.size() != aliasUndoOps.size()) {
          throw std::runtime_error("Invalid alias undo cache");
        }
        m_bs.m_aliasUndoLog.clear();
        for (size_t i = 0; i < aliasUndoHeights.size(); ++i) {
          m_bs.m_aliasUndoLog.emplace_back(aliasUndoHeights[i], std::move(aliasUndoOps[i]));
        }
      }

      m_bs.serializeOrderbookState(s);

    auto dur = std::chrono::steady_clock::now() - start;

    logger(INFO) << "Serialization time: " << std::chrono::duration_cast<std::chrono::milliseconds>(dur).count() << "ms";

    m_loaded = true;
  }

  bool loaded() const {
    return m_loaded;
  }

private:

  LoggerRef logger;
  bool m_loaded;
  Blockchain& m_bs;
  Crypto::Hash m_lastBlockHash;
};

class BlockchainIndicesSerializer {

public:
  BlockchainIndicesSerializer(Blockchain& bs, const Crypto::Hash lastBlockHash, ILogger& logger) :
    m_bs(bs), m_lastBlockHash(lastBlockHash), m_loaded(false), logger(logger, "BlockchainIndicesSerializer") {
  }

  void serialize(ISerializer& s) {

    uint8_t version = CURRENT_BLOCKCHAININDICES_STORAGE_ARCHIVE_VER;

    KV_MEMBER(version);

    // ignore old versions, do rebuild
    if (version != CURRENT_BLOCKCHAININDICES_STORAGE_ARCHIVE_VER) {
      return;
    }

    std::string operation;

      if (s.type() == ISerializer::INPUT)
      {
        operation = "loading ";

        Crypto::Hash blockHash;
        s(blockHash, "blockHash");

        if (blockHash != m_lastBlockHash)
        {
          return;
        }
      }
      else
      {
        operation = "- saving ";
        s(m_lastBlockHash, "blockHash");
      }

      logger(INFO) << operation << "paymentID index";
      s(m_bs.m_paymentIdIndex, "paymentIdIndex");

      logger(INFO) << operation << "timestamp index";
      s(m_bs.m_timestampIndex, "timestampIndex");

      logger(INFO) << operation << "generated transactions index";
      s(m_bs.m_generatedTransactionsIndex, "generatedTransactionsIndex");

    m_loaded = true;
  }

  template<class Archive> void serialize(Archive& ar, unsigned int version) {

    // ignore old versions, do rebuild
    if (version < CURRENT_BLOCKCHAININDICES_STORAGE_ARCHIVE_VER)
      return;

      std::string operation;
      if (Archive::is_loading::value)
      {
        operation = "loading ";
        Crypto::Hash blockHash;
        ar &blockHash;

        if (blockHash != m_lastBlockHash)
        {
          return;
        }
      }
      else
      {
        operation = "- saving ";
        ar &m_lastBlockHash;
      }

      logger(INFO) << operation << "paymentID index";
      ar &m_bs.m_paymentIdIndex;

      logger(INFO) << operation << "timestamp index";
      ar &m_bs.m_timestampIndex;

      logger(INFO) << operation << "generated transactions index";
      ar &m_bs.m_generatedTransactionsIndex;

    m_loaded = true;
  }

  bool loaded() const {
    return m_loaded;
  }

private:

  LoggerRef logger;
  bool m_loaded;
  Blockchain& m_bs;
  Crypto::Hash m_lastBlockHash;
};

  CryptoNote::Blockchain::Blockchain(const Currency &currency, tx_memory_pool &tx_pool, ILogger &logger, bool blockchainIndexesEnabled, bool blockchainAutosaveEnabled) :
    logger(logger, "Blockchain"),
                         m_currency(currency),
                         m_tx_pool(tx_pool),
                         m_current_block_cumul_sz_limit(0),
			 m_checkpoints(logger, &currency),
			 m_blockchainIndexesEnabled(blockchainIndexesEnabled),
			 m_blockchainAutosaveEnabled(blockchainAutosaveEnabled),
                         m_upgradeDetectorV2(currency, m_blocks, BLOCK_MAJOR_VERSION_2, logger),
                         m_upgradeDetectorV3(currency, m_blocks, BLOCK_MAJOR_VERSION_3, logger),
                         m_upgradeDetectorV4(currency, m_blocks, BLOCK_MAJOR_VERSION_4, logger),
                         m_upgradeDetectorV5(currency, m_blocks, BLOCK_MAJOR_VERSION_5, logger),
                         m_upgradeDetectorV6(currency, m_blocks, BLOCK_MAJOR_VERSION_6, logger),
			                   m_upgradeDetectorV7(currency, m_blocks, BLOCK_MAJOR_VERSION_7, logger),
			                   m_upgradeDetectorV8(currency, m_blocks, BLOCK_MAJOR_VERSION_8, logger),
                         m_upgradeDetectorV9(currency, m_blocks, BLOCK_MAJOR_VERSION_9, logger),
                        m_upgradeDetectorV10(currency, m_blocks, BLOCK_MAJOR_VERSION_10, logger),
                        m_upgradeDetectorV11(currency, m_blocks, BLOCK_MAJOR_VERSION_11, logger),
                        m_upgradeDetectorV12(currency, m_blocks, BLOCK_MAJOR_VERSION_12, logger),
                         m_commitmentIndex(currency),
                          m_aliasIndex() {
  seedHearthPool();
  resetOrderbookState();
} // upgradekit

// The Hearth pool starts from a fixed seed, not from any transaction, so the
// seed is part of the initial consensus state. Every path that starts from
// scratch must apply it: the constructor (fresh sync) and rebuildCache()
// (replay). A replay that skipped it ran the whole chain against an empty
// pool — no spot price, so every v11+ epoch deferred its CD yield and
// recorded a zero fee rate — and diverged from nodes that synced normally.
void CryptoNote::Blockchain::seedHearthPool() {
  m_ammPool.reserveXfg = parameters::HEARTH_POOL_SEED_XFG * parameters::COIN;
  m_ammPool.reserveHeat = parameters::HEARTH_POOL_SEED_HEAT * parameters::COIN;
  // The seed is its provider's liquidity and carries LP shares like any
  // first deposit. With none, the first LP to deposit anything owned every
  // share, and so the whole pool; and the AuntPoL's first provisioning did,
  // which made the bootstrap-repaid check pass at once.
  m_seedLpShares = ammInitialLpShares(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
  m_ammPool.totalLpShares = m_seedLpShares;
  // Bootstrap: protocol owes the seed provider in both legs (XFG and HEAT).
  m_bootstrapXfgOwed = m_ammPool.reserveXfg;
  m_bootstrapHeatOwed = m_ammPool.reserveHeat;
}

namespace {

  CryptoNote::OrderbookMempool g_orderbookMempool(100, 10000);
  CryptoNote::PoolOrderOrchestrator g_poolOrchestrator;
  uint64_t g_orderbookLastClearingPrice = 0;
  uint32_t g_orderbookLastNumMatches = 0;
  bool g_orderbookIsInBootstrap = true;
  uint32_t g_orderbookBootstrapBlocksRemaining = BOOTSTRAP_BLOCKS;
  uint64_t g_poolBandFilledLastBlock = 0;

} // namespace

// The first v11 block is upgradeHeight + 1; its first bootstrapBlocks() blocks
// clear at the pool ratio and the call auction runs from the block after.
uint32_t CryptoNote::Blockchain::callAuctionStartHeight() const {
  return m_currency.upgradeHeight(BLOCK_MAJOR_VERSION_11) + 1 + m_currency.bootstrapBlocks();
}

// The order book's process-wide state starts as for a fresh sync whenever a
// chain starts from scratch, so it never carries over from another chain.
void CryptoNote::Blockchain::resetOrderbookState() {
  g_orderbookMempool.clear();
  g_poolOrchestrator = PoolOrderOrchestrator();
  g_orderbookLastClearingPrice = 0;
  g_orderbookLastNumMatches = 0;
  g_orderbookIsInBootstrap = true;
  g_orderbookBootstrapBlocksRemaining = m_currency.bootstrapBlocks();
  g_poolBandFilledLastBlock = 0;
}

// A withdrawn deposit only answers "is this orderId taken" and a pop of its
// withdraw. Past the rollback window no pop can reach it, so it leaves the set
// every block scans; the block's snapshot keeps it for a pop of this block.
std::vector<std::pair<Crypto::Hash, CryptoNote::Blockchain::LimitDepositInfo>>
CryptoNote::Blockchain::pruneSettledLimitDeposits(uint32_t height) {
  std::vector<std::pair<Crypto::Hash, LimitDepositInfo>> pruned;
  for (const Crypto::Hash& orderId : m_withdrawnLimitOrders) {
    const LimitDepositInfo& deposit = m_limitDeposits.at(orderId);
    if (deposit.withdrawnHeight + MAX_ROLLBACK_HISTORY < height) pruned.emplace_back(orderId, deposit);
  }
  for (const auto& entry : pruned) {
    m_limitDeposits.erase(entry.first);
    indexLimitOrder(entry.first);
  }
  return pruned;
}

void CryptoNote::Blockchain::indexLimitOrder(const Crypto::Hash& orderId) {
  m_restingLimitOrders.erase(orderId);
  m_withdrawnLimitOrders.erase(orderId);
  const auto it = m_limitDeposits.find(orderId);
  if (it == m_limitDeposits.end()) return;
  if (it->second.withdrawn) {
    m_withdrawnLimitOrders.insert(orderId);
  } else if (!it->second.expired) {
    m_restingLimitOrders.insert(orderId);
  }
}

void CryptoNote::Blockchain::rebuildLimitOrderIndex() {
  m_restingLimitOrders.clear();
  m_withdrawnLimitOrders.clear();
  for (const auto& kv : m_limitDeposits) indexLimitOrder(kv.first);
}

// Every fill of an auction moves two parties. Settling some and skipping
// others moves value one way only, so the auction settles whole or not at all.
bool CryptoNote::Blockchain::auctionFillsSettle(const AuctionResult& auction) const {
  uint128_t poolXfgOut = 0, poolHeatOut = 0, escrowXfg = 0, escrowHeat = 0;
  for (const auto& fill : auction.fills) {
    if (fill.orderId.data[0] == POOL_ORDER_ID_PREFIX) {
      if (fill.side == 1) poolXfgOut += fill.fillXfg;
      else if (fill.rebateHeat > fill.heat) return false;
      else poolHeatOut += fill.heat - fill.rebateHeat;
      continue;
    }
    auto it = m_limitDeposits.find(fill.orderId);
    if (it == m_limitDeposits.end()) return false;
    const LimitDepositInfo& dep = it->second;
    if (dep.withdrawn || dep.expired || dep.side != fill.side) return false;
    const bool isTaker = auction.hasTaker && fill.side == (auction.takerIsBid ? 0 : 1);
    if (fill.side == 1) {
      if (fill.fillXfg > dep.amount) return false;
      escrowXfg += fill.fillXfg;
    } else {
      const uint128_t heatCost = isTaker
          ? (uint128_t)fill.heat + fill.cdFeeHeat + fill.rebateHeat : (uint128_t)fill.heat;
      if (heatCost > dep.amount) return false;
      escrowHeat += heatCost;
    }
  }
  return poolXfgOut <= m_ammPool.reserveXfg && poolHeatOut <= m_ammPool.reserveHeat &&
         escrowXfg <= m_ammPool.pendingXfg && escrowHeat <= m_ammPool.pendingHeat;
}

void CryptoNote::Blockchain::restoreOrderbookSnapshotFor(uint32_t poppedHeight) {
  if (!m_orderbookSnapshots.empty() && m_orderbookSnapshots.back().first == poppedHeight) {
    const auto& snap = m_orderbookSnapshots.back().second;
    g_orderbookLastClearingPrice = snap.lastClearingPrice;
    g_orderbookIsInBootstrap = snap.isInBootstrap;
    g_orderbookBootstrapBlocksRemaining = snap.bootstrapBlocksRemaining;
    g_orderbookLastNumMatches = snap.lastNumMatches;
    g_poolBandFilledLastBlock = snap.poolBandFilledLastBlock;
    g_poolOrchestrator.restorePriceHistory(snap.priceHistory);
    g_orderbookMempool.clear();
    // Restore user orders
    for (const auto& o : snap.orders)
      g_orderbookMempool.addOrder(o);
    // Restore pool orders
    g_orderbookMempool.setPoolOrders(snap.poolOrders);
    for (const auto& pruned : snap.prunedDeposits) {
      m_limitDeposits.insert(pruned);
      indexLimitOrder(pruned.first);
    }
    m_orderbookSnapshots.pop_back();
  }
}

void CryptoNote::Blockchain::serializeOrderbookState(ISerializer& s) {
  const bool loading = s.type() == ISerializer::INPUT;

  s(g_orderbookLastClearingPrice, "orderbook_last_clearing_price");
  s(g_orderbookLastNumMatches, "orderbook_last_num_matches");
  s(g_orderbookIsInBootstrap, "orderbook_is_in_bootstrap");
  s(g_orderbookBootstrapBlocksRemaining, "orderbook_bootstrap_blocks_remaining");
  s(g_poolBandFilledLastBlock, "pool_band_filled_last_block");

  std::vector<uint64_t> priceHistory(g_poolOrchestrator.priceHistory().begin(),
                                     g_poolOrchestrator.priceHistory().end());
  s(priceHistory, "pool_price_history");
  std::vector<Order> poolOrders = loading ? std::vector<Order>() : g_orderbookMempool.getAllPoolOrders();
  s(poolOrders, "pool_orders");

  std::vector<uint32_t> snapshotHeights, fillHeights;
  std::vector<OrderbookRollbackSnapshot> snapshots;
  std::vector<std::vector<OrderFillRecord>> fills;
  if (!loading) {
    for (const auto& kv : m_orderbookSnapshots) {
      snapshotHeights.push_back(kv.first);
      snapshots.push_back(kv.second);
    }
    for (const auto& kv : m_blockOrderFills) {
      fillHeights.push_back(kv.first);
      fills.push_back(kv.second);
    }
  }
  s(snapshotHeights, "orderbook_snapshot_heights");
  s(snapshots, "orderbook_snapshots");
  s(fillHeights, "order_fill_heights");
  s(fills, "order_fills");
  if (!loading) return;

  if (snapshotHeights.size() != snapshots.size() || fillHeights.size() != fills.size()) {
    throw std::runtime_error("Invalid orderbook state cache");
  }
  g_poolOrchestrator.restorePriceHistory(std::deque<uint64_t>(priceHistory.begin(), priceHistory.end()));
  g_orderbookMempool.clear();
  g_orderbookMempool.setPoolOrders(poolOrders);
  m_orderbookSnapshots.clear();
  for (size_t i = 0; i < snapshots.size(); ++i) {
    m_orderbookSnapshots.emplace_back(snapshotHeights[i], std::move(snapshots[i]));
  }
  m_blockOrderFills.clear();
  for (size_t i = 0; i < fills.size(); ++i) {
    m_blockOrderFills.emplace_back(fillHeights[i], std::move(fills[i]));
  }
}

bool CryptoNote::Blockchain::addObserver(IBlockchainStorageObserver* observer) {
  return m_observerManager.add(observer);
}

bool CryptoNote::Blockchain::removeObserver(IBlockchainStorageObserver* observer) {
  return m_observerManager.remove(observer);
}

bool CryptoNote::Blockchain::checkTransactionInputs(const CryptoNote::Transaction& tx, BlockInfo& maxUsedBlock) {
  // Outputs are judged by the rules of the block the transaction would enter,
  // not by the height of its youngest input (maxUsedBlock.height): height-gated
  // output rules otherwise misfire in the mempool — a CD built from old inputs
  // would be refused after activation. The block-template path never
  // re-checks outputs, so this is the only mempool check they get.
  return checkTransactionInputs(tx, maxUsedBlock.height, maxUsedBlock.id) &&
         check_tx_outputs(tx, getCurrentBlockchainHeight(), getBlockMajorVersionForHeight(getCurrentBlockchainHeight()));
}

bool CryptoNote::Blockchain::checkTransactionInputs(const CryptoNote::Transaction& tx, BlockInfo& maxUsedBlock, BlockInfo& lastFailed) {

  BlockInfo tail;

  //not the best implementation at this time, sorry :(
  //check is ring_signature already checked ?
  if (maxUsedBlock.empty()) {
    //not checked, lets try to check
    if (!lastFailed.empty() && getCurrentBlockchainHeight() > lastFailed.height && getBlockIdByHeight(lastFailed.height) == lastFailed.id) {
      return false; //we already sure that this tx is broken for this height
    }

      if (!checkTransactionInputs(tx, maxUsedBlock.height, maxUsedBlock.id, &tail))
      {
        lastFailed = tail;
        return false;
      }
    }
    else
    {
      if (maxUsedBlock.height >= getCurrentBlockchainHeight())
      {
        return false;
      }

    if (getBlockIdByHeight(maxUsedBlock.height) != maxUsedBlock.id) {
      //if we already failed on this height and id, skip actual ring signature check
      if (lastFailed.id == getBlockIdByHeight(lastFailed.height)) {
        return false;
      }

      //check ring signature again, it is possible (with very small chance) that this transaction become again valid
      if (!checkTransactionInputs(tx, maxUsedBlock.height, maxUsedBlock.id, &tail)) {
        lastFailed = tail;
        return false;
      }
    }
  }

  // Outside the cache above: a later block can raise the number of usable outputs.
  return ringsMeetMinimum(tx, nextBlockMajorVersion());
}

bool CryptoNote::Blockchain::ringsStillMeetMinimum(const CryptoNote::Transaction& tx) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return ringsMeetMinimum(tx, nextBlockMajorVersion());
}

bool CryptoNote::Blockchain::haveSpentKeyImages(const CryptoNote::Transaction& tx) {
  return this->haveTransactionKeyImagesAsSpent(tx);
}

// pre m_blockchain_lock is locked

bool CryptoNote::Blockchain::checkTransactionSize(size_t blobSize) {
  if (blobSize > getCurrentCumulativeBlocksizeLimit() - m_currency.minerTxBlobReservedSize()) {
    logger(ERROR) << "transaction is too big " << blobSize << ", maximum allowed size is " <<
      (getCurrentCumulativeBlocksizeLimit() - m_currency.minerTxBlobReservedSize());
    return false;
  }

  return true;
}

bool CryptoNote::Blockchain::haveTransaction(const Crypto::Hash &id) {
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_indexManager.transactionMap().find(id) != m_indexManager.transactionMap().end();
}

bool CryptoNote::Blockchain::have_tx_keyimg_as_spent(const Crypto::KeyImage &key_im) {
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_indexManager.spentKeys().find(key_im) != m_indexManager.spentKeys().end();
}

uint32_t CryptoNote::Blockchain::getCurrentBlockchainHeight() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return static_cast<uint32_t>(m_blocks.size());
}

// @ Alias system proxies (delegated to standalone AliasIndex)
bool CryptoNote::Blockchain::aliasExists(const std::string& alias) const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_aliasIndex.aliasExists(alias);
}

std::optional<AliasEntry> CryptoNote::Blockchain::getAliasByName(const std::string& alias) const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_aliasIndex.getAliasByName(alias);
}

// Registrations store cn_fast_hash(spendKey || viewKey) of the owner, a funsa
// subaddress from v11 or a standard address before it, so a lookup hashes the
// same parsed keys.
std::optional<AliasEntry> CryptoNote::Blockchain::getAliasByAddress(const std::string& address) const {
  CryptoNote::AccountPublicAddress owner;
  bool ownerIsSubaddress = false;
  if (!m_currency.parseAccountAddressString(address, owner, ownerIsSubaddress)) {
    return std::nullopt;
  }
  uint8_t preimage[64];
  memcpy(preimage, &owner.spendPublicKey, 32);
  memcpy(preimage + 32, &owner.viewPublicKey, 32);
  Crypto::Hash ownerHash;
  Crypto::cn_fast_hash(preimage, sizeof(preimage), ownerHash);
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_aliasIndex.getAliasByAddressHash(ownerHash);
}

std::vector<AliasEntry> CryptoNote::Blockchain::getAllAliases() const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_aliasIndex.getAllAliases();
}

bool CryptoNote::Blockchain::removeAlias(const std::string& alias) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_aliasIndex.removeAlias(alias);
}

bool CryptoNote::Blockchain::replaceAliasOwnership(const std::string& alias,
                                                   const Crypto::Hash& newAddressHash,
                                                   const std::string& newOwnerAddress) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_aliasIndex.replaceAliasOwnership(alias, newAddressHash, newOwnerAddress);
}

bool CryptoNote::Blockchain::init(const std::string& config_folder, bool load_existing) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  if (!config_folder.empty() && !Tools::create_directories_if_necessary(config_folder)) {
    logger(ERROR, BRIGHT_RED) << "Failed to create data directory: " << m_config_folder;
    return false;
  }

  m_config_folder = config_folder;

  if (!m_blocks.open(appendPath(config_folder, m_currency.blocksFileName()), appendPath(config_folder, m_currency.blockIndexesFileName()), 1024)) {
    return false;
  }

  if (load_existing && !m_blocks.empty()) {
    logger(INFO, BRIGHT_WHITE) << "Loading blockchain...";
    BlockCacheSerializer loader(*this, get_block_hash(m_blocks.back().bl), logger.getLogger());
    loader.load(appendPath(config_folder, m_currency.blocksCacheFileName()));

    if (!loader.loaded()) {
      logger(WARNING, BRIGHT_YELLOW) << "No actual blockchain cache found, rebuilding internal structures...";
      rebuildCache();
    } else {
      m_indexManager.setReady(true);
    }

      /* Load (or generate) indices only if Explorer mode is enabled */
      if (m_blockchainIndexesEnabled)
      {
        loadBlockchainIndices();
      }

    }
    else
    {
      m_blocks.clear();
      m_indexManager.setReady(true);
    }

  // Load checkpoints for mainnet only (testnet has no checkpoints)
  if (!m_currency.isTestnet()) {
    m_checkpoints.load_checkpoints();
    logger(Logging::INFO) << "Loaded mainnet checkpoints";
  } else {
    logger(Logging::INFO) << "Testnet doesn't use or recognize checkpoints";
  }

  if (m_blocks.empty()) {
    logger(INFO, BRIGHT_WHITE)
      << "Blockchain not loaded, generating genesis block.";
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    pushBlock(m_currency.genesisBlock(), get_block_hash(m_currency.genesisBlock()), bvc, 0);
    if (bvc.m_verification_failed) {
      logger(ERROR, BRIGHT_RED) << "Failed to add genesis block to blockchain";
      return false;
    }
  } else {
    Crypto::Hash firstBlockHash = get_block_hash(m_blocks[0].bl);
    if (!(firstBlockHash == m_currency.genesisBlockHash())) {
      logger(ERROR, BRIGHT_RED) << "Failed to init: genesis block mismatch. "
        "You've probably set --testnet flag and are "
        "using a data dir with non-test blockchain "
        "or another network.";
      return false;
    }
  }

  rebuildFciState(static_cast<uint32_t>(m_blocks.size()));

  uint32_t lastValidCheckpointHeight = 0;
  if (!checkCheckpoints(lastValidCheckpointHeight)) {
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid checkpoint found. Rollback blockchain to height=" << lastValidCheckpointHeight;
    rollbackBlockchainTo(lastValidCheckpointHeight);
  }

if (!m_upgradeDetectorV2.init() || !m_upgradeDetectorV3.init() || !m_upgradeDetectorV4.init() || !m_upgradeDetectorV5.init() || !m_upgradeDetectorV6.init() || !m_upgradeDetectorV7.init() || !m_upgradeDetectorV8.init() || !m_upgradeDetectorV9.init() || !m_upgradeDetectorV10.init()) {
    logger(ERROR, BRIGHT_RED) << "Failed to initialize upgrade detector. Trying self-healing procedure.";
}

 bool reinitUpgradeDetectors = false;
  if (!checkUpgradeHeight(m_upgradeDetectorV2)) {
    uint32_t upgradeHeight = m_upgradeDetectorV2.upgradeHeight();
    assert(upgradeHeight != UpgradeDetectorBase::UNDEF_HEIGHT);
    logger(WARNING, BRIGHT_YELLOW) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV2.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV3)) {
    uint32_t upgradeHeight = m_upgradeDetectorV3.upgradeHeight();
    logger(WARNING, BRIGHT_YELLOW) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV3.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV4)) {
    uint32_t upgradeHeight = m_upgradeDetectorV4.upgradeHeight();
    logger(WARNING, BRIGHT_YELLOW) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV4.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV5)) {
    uint32_t upgradeHeight = m_upgradeDetectorV5.upgradeHeight();
    logger(WARNING, BRIGHT_YELLOW) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV5.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV6)) {
    uint32_t upgradeHeight = m_upgradeDetectorV6.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV6.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV7)) {
    uint32_t upgradeHeight = m_upgradeDetectorV7.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV7.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV8)) {
    uint32_t upgradeHeight = m_upgradeDetectorV8.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV8.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV9)) {
    uint32_t upgradeHeight = m_upgradeDetectorV9.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV9.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV10)) {
    uint32_t upgradeHeight = m_upgradeDetectorV10.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV10.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV11)) {
    uint32_t upgradeHeight = m_upgradeDetectorV11.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV11.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  } else if (!checkUpgradeHeight(m_upgradeDetectorV12)) {
    uint32_t upgradeHeight = m_upgradeDetectorV12.upgradeHeight();
    logger(WARNING, BRIGHT_MAGENTA) << "Invalid block version at " << upgradeHeight + 1 << ": real=" << static_cast<int>(m_blocks[upgradeHeight + 1].bl.majorVersion) <<
    " expected=" << static_cast<int>(m_upgradeDetectorV12.targetVersion()) << ". Rollback blockchain to height=" << upgradeHeight;
    rollbackBlockchainTo(upgradeHeight);
    reinitUpgradeDetectors = true;
  }
  // The checks above look at one block per upgrade height. A chain stored under
  // a different upgrade schedule (a testnet node upgraded across a height change
  // without wiping its data) can match at those heights and still hold blocks of
  // the wrong version between them.
  const uint32_t firstWrongVersionHeight = firstBlockWithWrongMajorVersion();
  // Undo data covers only the last MAX_ROLLBACK_HISTORY blocks; a deeper rollback
  // would leave HEAT, Hearth and alias state that matches no block.
  if (firstWrongVersionHeight < m_blocks.size() && m_blocks.size() - firstWrongVersionHeight > MAX_ROLLBACK_HISTORY) {
    logger(ERROR, BRIGHT_RED) << "Block " << firstWrongVersionHeight << " has version "
      << static_cast<int>(m_blocks[firstWrongVersionHeight].bl.majorVersion) << ", the upgrade schedule expects "
      << static_cast<int>(m_currency.blockMajorVersionAtHeight(firstWrongVersionHeight)) << ", "
      << m_blocks.size() - firstWrongVersionHeight << " blocks back. The data directory was written under another "
      << "upgrade schedule; delete its blockchain files and resync.";
    return false;
  }
  if (firstWrongVersionHeight < m_blocks.size()) {
    logger(WARNING, BRIGHT_YELLOW) << "Block " << firstWrongVersionHeight << " has version "
      << static_cast<int>(m_blocks[firstWrongVersionHeight].bl.majorVersion) << ", the upgrade schedule expects "
      << static_cast<int>(m_currency.blockMajorVersionAtHeight(firstWrongVersionHeight))
      << ". Rollback blockchain to height=" << firstWrongVersionHeight - 1;
    rollbackBlockchainTo(firstWrongVersionHeight - 1);
    reinitUpgradeDetectors = true;
  }

  // V11 and V12 were previously missing from this list, so a rollback triggered
  // by any version left their detectors stale.
  if (reinitUpgradeDetectors && (!m_upgradeDetectorV2.init() || !m_upgradeDetectorV3.init() || !m_upgradeDetectorV4.init() || !m_upgradeDetectorV5.init() || !m_upgradeDetectorV6.init() || !m_upgradeDetectorV7.init() || !m_upgradeDetectorV8.init() || !m_upgradeDetectorV9.init() || !m_upgradeDetectorV10.init() || !m_upgradeDetectorV11.init() || !m_upgradeDetectorV12.init())) {
    logger(ERROR, BRIGHT_RED) << "Failed again to initialize upgrade detector";
    return false;
  }

  update_next_comulative_size_limit();

  // If no burned data in BankingIndex, rescan blockchain for HEAT burns
  // Handles cases where chain was synced before burn tracking was added
  uint64_t currentBurned = m_bankingIndex.getBurnedXfgAmount();
  uint64_t currentTotalBurned = m_bankingIndex.getTotalBurnedXfg();
  if ((currentBurned == 0 || currentTotalBurned == 0) && m_blocks.size() > 1) {
    logger(INFO, BRIGHT_YELLOW) << "No burn data found in BankingIndex, rescanning " << m_blocks.size() << " blocks for HEAT commitments...";
    uint64_t totalRescannedBurns = 0;
    for (uint32_t b = 0; b < m_blocks.size(); ++b) {
      const BlockEntry &block = m_blocks[b];
      for (const auto &tx : block.transactions) {
        std::vector<TransactionExtraField> extraFields;
        if (parseTransactionExtraAt(tx.tx.extra, extraFields, block.bl.majorVersion)) {
          for (const auto& field : extraFields) {
            // Same burns, same routing as pushToBankingIndex.
            const uint64_t burned = bankedBurn(field, block.bl.majorVersion);
            if (burned > 0) {
              totalRescannedBurns += burned;
              // Overall tally: 100% of the burn. EF bucket: its 50% routing share.
              m_bankingIndex.addTotalBurn(burned, b);
              uint64_t efShare = static_cast<uint64_t>(
                  ((uint128_t)burned * CryptoNote::parameters::MINT_BURN_EF_PCT) / 100);
              m_bankingIndex.addForeverDeposit(efShare, b);
            }
        }
      }

      // Limit-deposit expiry is handled deterministically per block in
      // processOrderbookForBlock (height-based); no mempool-based auto-return.
    }
  }
    if (totalRescannedBurns > 0) {
      logger(INFO, BRIGHT_GREEN) << "Rescan found " << m_currency.formatAmount(totalRescannedBurns)
                                 << " burned " << (m_currency.isTestnet() ? "TEST" : "XFG") << " across blockchain";
    } else {
      logger(INFO) << "Rescan complete - no HEAT burns found in blockchain";
    }
  }

  // Sync Currency from BankingIndex (single source of truth for burned amounts)
  const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());
  logger(DEBUGGING) << "EternalFlame synced from BankingIndex: " << m_bankingIndex.getBurnedXfgAmount();

  uint64_t timestamp_diff = time(NULL) - m_blocks.back().bl.timestamp;
  if (!m_blocks.back().bl.timestamp) {
    timestamp_diff = time(NULL) - 1341378000;
  }

  logger(INFO, BRIGHT_BLUE)
    << "Blockchain initialized. last block: " << m_blocks.size() - 1 << ", "
    << Common::timeIntervalToString(timestamp_diff)
    << " time ago, current difficulty: " << getDifficultyForNextBlock();
  return true;
}

  bool CryptoNote::Blockchain::checkCheckpoints(uint32_t &lastValidCheckpointHeight)
  {
    std::vector<uint32_t> checkpointHeights = m_checkpoints.getCheckpointHeights();
    for (const auto &checkpointHeight : checkpointHeights)
    {

      if (m_blocks.size() <= checkpointHeight)
      {
        return true;
      }

      // Use get_block_hash directly instead of getBlockIdByHeight to avoid asserting
      // on m_blockIndex.size() when running async rebuildCache in the background.
      Crypto::Hash blockHash = get_block_hash(m_blocks[checkpointHeight].bl);
      if (m_checkpoints.check_block(checkpointHeight, blockHash))
      {
        lastValidCheckpointHeight = checkpointHeight;
      }
      else
      {
        return false;
      }
    }
    logger(INFO, BRIGHT_WHITE) << "Checkpoints passed";
    return true;
  }

  void CryptoNote::Blockchain::rebuildCache()
  {
    logger(INFO, BRIGHT_WHITE) << "Rebuilding cache";

    std::chrono::steady_clock::time_point timePoint = std::chrono::steady_clock::now();
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    std::lock_guard<std::mutex> rebuildLock(m_indexManager.rebuildMutex());

    m_indexManager.setReady(false);
    m_indexManager.clear();
    m_legacySpendCap.clear();
    m_usableRingOutputs.clear();
    m_blockIndex.clear();
    m_commitmentIndex.clear();
    m_bankingIndex = BankingIndex(static_cast<BankingIndex::DepositHeight>(m_blocks.size()));

    // Reset ALL consensus-derived state: pass 2 replays settlement through the
    // production code paths (pushTransaction, orderbook fills, epoch work, TWAP,
    // banking index), so every field below is rebuilt bit-exactly from the chain.
    m_ammPool = AmmPoolState{};
    m_poolLockedXfg = 0;
    m_poolLockedHeat = 0;
    m_twapAccumulator = 0;
    m_twapBlockCount = 0;
    m_blockSpotHistory.clear();
    m_cdYieldPool = 0;
    m_cdReserve = 0;
    m_heatCdFeePool = 0;
    m_protocolLpShares = 0;
    m_auntPolHearthYield = 0;
    m_bootstrapRepaid = false;
    m_bootstrapXfgOwed = 0;
    m_bootstrapHeatOwed = 0;
    m_bootstrapRepaymentVault = 0;
    seedHearthPool();  // same initial pool as a fresh sync (see seedHearthPool)
    m_bonusVaultBalance = 0;
    m_bonusVaultPendingXfg = 0;
    m_auntPolFeeCarryXfg = 0;
    m_pwrBurnedXfgPendingHeat = 0;
    m_pwrHeatBalance = 0;
    m_auntPolHearthHeatReserve = 0;
    m_auntPolHearthXfgReserve = 0;
    m_auntPolHearthReserve = 0;
    m_auntPolSwapFeeXfg = 0;
    m_auntPolHearthPendingXfg = 0;
    m_auntPolBalance = 0;
    m_feePoolBalance = 0;
    m_currentEpochAuntPolFees = 0;
    m_totalAuntPolFeesCollected = 0;
    m_totalCdInterestPaid = 0;
    m_totalAuntPolAccrued = 0;
    m_totalRolloverAccrued = 0;
    m_totalCdLocked = 0;
    m_heatSupply = 0;
    m_cdFeeHeatFromXfg = 0;
    m_remintBurnedXfg = 0;
    m_remintedXfg = 0;
    m_remintByHeight.clear();
    m_heatOnDeposit = 0;
    m_cdExpiryByEpoch.clear();
    m_blockCdCreatedHeat = 0;
    m_digmSupply = 0;
    m_lpCommitmentShares.clear();
    m_lpCommitTxGidx.clear();
    m_vault.clear();
    m_vaultUtxoCounter = 0;
    m_vaultSpentByTx.clear();
    m_mintPremiumHeatByTx.clear();
    m_blockOrderFills.clear();
    m_blockLpRemoveAmounts.clear();
    m_epochSnapshots.clear();
    m_fciEpochSnapshots.clear();
    m_fuegoCostIndex.reset();
    m_orderbookSnapshots.clear();
    m_blockTwapContributions.clear();
    m_blockAuntPolFeeContributions.clear();
    m_aliasIndex.reset();
    m_aliasUndoLog.clear();
    m_blockEpochDistributions.clear();
    m_limitDeposits.clear();
    rebuildLimitOrderIndex();

    resetOrderbookState();

    // Pass 1: block metadata indices + commitment index from tx extras.
    // Transaction/output/spent-key indices are NOT built here — pass 2 runs
    // pushTransaction, which rebuilds them through the production code path.
    for (uint32_t b = 0; b < m_blocks.size(); ++b)
    {
      if (b % 1000 == 0)
      {
        logger(INFO, BRIGHT_WHITE) << "Rebuilding Cache (pass 1) for Height " << b << " of " << m_blocks.size();
      }

      const BlockEntry &block = m_blocks[b];
      Crypto::Hash blockHash = get_block_hash(block.bl);
      m_blockIndex.push(blockHash);
      m_timestampIndex.add(block.bl.timestamp, blockHash);
      m_generatedTransactionsIndex.add(block.bl);
      for (uint16_t t = 0; t < block.transactions.size(); ++t)
      {
        const TransactionEntry &transaction = block.transactions[t];
        // REMOVED: 0x08 HEAT commitment indexing (STARK off-chain data with
        // chainID). Historical 0x08 burns stay tallied in the banking index
        // (see pushToBankingIndex rescan); no new commitment entries are made.
        (void)transaction;
      }
    }

    logger(INFO, BRIGHT_WHITE) << "Commitment index rebuilt: "
      << m_commitmentIndex.size() << " commitments.";

    // Pass 2: replay per-block settlement through the production code paths,
    // mirroring the push order: miner tx → epoch snapshot → regular txs →
    // orderbook fills → epoch work → banking index → TWAP.
    uint64_t epochDuration = m_currency.isTestnet()
        ? CryptoNote::parameters::TESTNET_EPOCH_DURATION_BLOCKS
        : CryptoNote::parameters::EPOCH_DURATION_BLOCKS;
    for (uint32_t b = 0; b < m_blocks.size(); ++b)
    {
      if (b % 1000 == 0)
      {
        logger(INFO, BRIGHT_WHITE) << "Rebuilding Cache (pass 2) for Height " << b << " of " << m_blocks.size();
      }

      // m_blocks entries are immutable (SwappedVector const access) — replay
      // on a per-block working copy; the stored header fields were written by
      // the original push and are identical for a correct replay.
      BlockEntry block = m_blocks[b];
      Crypto::Hash blockHash = get_block_hash(block.bl);

      Crypto::Hash minerTransactionHash = getObjectHash(block.bl.baseTransaction);
      const uint64_t remint = remintDue(b, block.bl.majorVersion);
      if (!pushTransaction(block, minerTransactionHash, TxIndex{b, static_cast<uint16_t>(0)})) {
        logger(ERROR, BRIGHT_RED) << "Cache rebuild replay failed at miner tx, height " << b;
        return;
      }

      if (b > 0 && b % epochDuration == 0) {
        recordEpochSnapshot(b);
      }

      for (uint16_t t = 1; t < block.transactions.size(); ++t)
      {
        Crypto::Hash transactionHash = getObjectHash(block.transactions[t].tx);
        if (!pushTransaction(block, transactionHash, TxIndex{b, t})) {
          logger(ERROR, BRIGHT_RED) << "Cache rebuild replay failed at height " << b << " tx " << t;
          return;
        }
      }

      if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11) {
        std::vector<Transaction> transactions(block.transactions.size() - 1);
        for (size_t i = 0; i < block.transactions.size() - 1; ++i) {
          transactions[i] = block.transactions[1 + i].tx;
        }
        processOrderbookForBlock(block.bl, transactions, block.height);
      }

      if (!processBlockEpochWork(block.bl, block.height, blockHash, auntPolFeesInBlock(block))) {
        logger(ERROR, BRIGHT_RED) << "Cache rebuild replay epoch work failed at height " << b;
        return;
      }

      uint64_t interest = 0;
      for (const auto &transaction : block.transactions) {
        interest += m_currency.calculateTotalTransactionInterest(transaction.tx, b);
      }
      pushToBankingIndex(block, interest);

      accumulateTwap(block.bl, block.height);
      recordRemint(b, remint);
    }

    m_indexManager.setReady(true);

    std::chrono::duration<double> duration = std::chrono::steady_clock::now() - timePoint;
    logger(INFO, BRIGHT_WHITE) << "Rebuilding internal structures took: " << duration.count();
  }


bool CryptoNote::Blockchain::storeCache() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  logger(INFO, BRIGHT_WHITE) << "Saving blockchain...";
  BlockCacheSerializer ser(*this, getTailId(), logger.getLogger());
  if (!ser.save(appendPath(m_config_folder, m_currency.blocksCacheFileName()))) {
    logger(ERROR, BRIGHT_RED) << "Failed to save blockchain cache";
    return false;
  }
    logger(INFO, BRIGHT_GREEN) << "Fuego blockchain was successfully saved.";
  return true;
}

bool CryptoNote::Blockchain::deinit() {
  storeCache();
  if (m_blockchainIndexesEnabled) {
    storeBlockchainIndices();
  }
  assert(m_messageQueueList.empty());
  return true;
}

bool CryptoNote::Blockchain::resetAndSetGenesisBlock(const Block& b) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  m_blocks.clear();
  m_fciEpochSnapshots.clear();
  m_fuegoCostIndex.reset();
  m_blockIndex.clear();
  m_indexManager.setReady(false);
  m_indexManager.clear();
  m_legacySpendCap.clear();
  m_usableRingOutputs.clear();

  m_indexManager.spentKeys().clear();
  m_alternative_chains.clear();
  m_indexManager.outputs().clear();

  m_paymentIdIndex.clear();
  m_timestampIndex.clear();
  m_generatedTransactionsIndex.clear();
  m_orthanBlocksIndex.clear();

  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  addNewBlock(b, bvc);
  m_indexManager.setReady(true);
  return bvc.m_added_to_main_chain && !bvc.m_verification_failed;
}

Crypto::Hash CryptoNote::Blockchain::getTailId(uint32_t& height) {
  assert(!m_blocks.empty());
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  height = getCurrentBlockchainHeight() - 1;
  return getTailId();
}

Crypto::Hash CryptoNote::Blockchain::getTailId() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_blocks.empty() ? NULL_HASH : m_blockIndex.getTailId();
}

std::vector<Crypto::Hash> CryptoNote::Blockchain::buildSparseChain() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  assert(m_blockIndex.size() != 0);
  return doBuildSparseChain(m_blockIndex.getTailId());
}

std::vector<Crypto::Hash> CryptoNote::Blockchain::buildSparseChain(const Crypto::Hash& startBlockId) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  assert(haveBlock(startBlockId));
  return doBuildSparseChain(startBlockId);
}

std::vector<Crypto::Hash> CryptoNote::Blockchain::doBuildSparseChain(const Crypto::Hash& startBlockId) const {
  assert(m_blockIndex.size() != 0);

  std::vector<Crypto::Hash> sparseChain;

  if (m_blockIndex.hasBlock(startBlockId)) {
    sparseChain = m_blockIndex.buildSparseChain(startBlockId);
  } else {
    assert(m_alternative_chains.count(startBlockId) > 0);

    std::vector<Crypto::Hash> alternativeChain;
    Crypto::Hash blockchainAncestor;
    for (auto it = m_alternative_chains.find(startBlockId); it != m_alternative_chains.end(); it = m_alternative_chains.find(blockchainAncestor)) {
      alternativeChain.emplace_back(it->first);
      blockchainAncestor = it->second.bl.previousBlockHash;
    }

    for (size_t i = 1; i <= alternativeChain.size(); i *= 2) {
      sparseChain.emplace_back(alternativeChain[i - 1]);
    }

    assert(!sparseChain.empty());
    assert(m_blockIndex.hasBlock(blockchainAncestor));
    std::vector<Crypto::Hash> sparseMainChain = m_blockIndex.buildSparseChain(blockchainAncestor);
    sparseChain.reserve(sparseChain.size() + sparseMainChain.size());
    std::copy(sparseMainChain.begin(), sparseMainChain.end(), std::back_inserter(sparseChain));
  }

  return sparseChain;
}

Crypto::Hash CryptoNote::Blockchain::getBlockIdByHeight(uint32_t height) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  assert(height < m_blockIndex.size());
  return m_blockIndex.getBlockId(height);
}

bool CryptoNote::Blockchain::getBlockByHash(const Crypto::Hash& blockHash, Block& b) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  uint32_t height = 0;

  if (m_blockIndex.getBlockHeight(blockHash, height)) {
    b = m_blocks[height].bl;
    return true;
  }

  logger(WARNING) << blockHash;

  auto blockByHashIterator = m_alternative_chains.find(blockHash);
  if (blockByHashIterator != m_alternative_chains.end()) {
    b = blockByHashIterator->second.bl;
    return true;
  }

  return false;
}

bool CryptoNote::Blockchain::getBlockHeight(const Crypto::Hash& blockId, uint32_t& blockHeight) {
  std::lock_guard<decltype(m_blockchain_lock)> lock(m_blockchain_lock);
  return m_blockIndex.getBlockHeight(blockId, blockHeight);
}

difficulty_type CryptoNote::Blockchain::getDifficultyForNextBlock() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  uint32_t currentHeight = static_cast<uint32_t>(m_blocks.size());
  uint8_t BlockMajorVersion = getBlockMajorVersionForHeight(currentHeight);
  size_t difficultyWindow = m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion);

  // Get the last checkpoint height to detect checkpoint zone transition
  std::vector<uint32_t> checkpointHeights = m_checkpoints.getCheckpointHeights();
  uint32_t lastCheckpointHeight = checkpointHeights.empty() ? 0 : checkpointHeights.back();

  std::vector<uint64_t> timestamps;
  std::vector<difficulty_type> cumulative_difficulties;
  size_t offset;
  offset = m_blocks.size() - std::min(m_blocks.size(), static_cast<uint64_t>(difficultyWindow));

  if (offset == 0) {
    ++offset;
  }
  for (; offset < m_blocks.size(); offset++) {
    timestamps.push_back(m_blocks[offset].bl.timestamp);
    cumulative_difficulties.push_back(m_blocks[offset].cumulative_difficulty);
  }
  return m_currency.nextDifficulty(currentHeight, BlockMajorVersion, timestamps, cumulative_difficulties);
}

uint64_t CryptoNote::Blockchain::getBlockTimestamp(uint32_t height) {
  assert(height < m_blocks.size());
  return m_blocks[height].bl.timestamp;
}

uint64_t CryptoNote::Blockchain::getCoinsInCirculation() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (m_blocks.empty()) {
    return 0;
  } else {
    return m_blocks.back().already_generated_coins;
  }
}

uint64_t CryptoNote::Blockchain::coinsEmittedAtHeight(uint64_t height) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  const auto& block = m_blocks[height];
  return block.already_generated_coins;
}

  difficulty_type CryptoNote::Blockchain::difficultyAtHeight(uint64_t height)
  {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    const auto &current = m_blocks[height];
    if (height < 1)
    {
      return current.cumulative_difficulty;
    }

    const auto &previous = m_blocks[height - 1];
    return current.cumulative_difficulty - previous.cumulative_difficulty;
  }

uint8_t CryptoNote::Blockchain::getBlockMajorVersionForHeight(uint32_t height) const {
  // Highest version first. V12 must be checked before V11: m_upgradeDetectorV12
  // is constructed with UPGRADE_HEIGHT_V12, and if V11 is tested first a height
  // above UPGRADE_HEIGHT_V12 would return BLOCK_MAJOR_VERSION_11 forever, so
  // checkBlockVersion would reject every v12 block. That is the bug this
  // ordering now prevents -- V12 was previously absent from this function
  // entirely while Currency::blockMajorVersionAtHeight already returned 12.
  if (height > m_upgradeDetectorV12.upgradeHeight()) {
    return m_upgradeDetectorV12.targetVersion();
  } else if (height > m_upgradeDetectorV11.upgradeHeight()) {
    return m_upgradeDetectorV11.targetVersion();
  } else if (height > m_upgradeDetectorV10.upgradeHeight()) {
    return m_upgradeDetectorV10.targetVersion();
  } else if (height > m_upgradeDetectorV9.upgradeHeight()) {
    return m_upgradeDetectorV9.targetVersion();
  } else if (height > m_upgradeDetectorV8.upgradeHeight()) {
    return m_upgradeDetectorV8.targetVersion();
  } else if (height > m_upgradeDetectorV7.upgradeHeight()) {
    return m_upgradeDetectorV7.targetVersion();
  } else if (height > m_upgradeDetectorV6.upgradeHeight()) {
    return m_upgradeDetectorV6.targetVersion();
  } else if (height > m_upgradeDetectorV5.upgradeHeight()) {
    return m_upgradeDetectorV5.targetVersion();
  } else if (height > m_upgradeDetectorV4.upgradeHeight()) {
    return m_upgradeDetectorV4.targetVersion();
  } else if (height > m_upgradeDetectorV3.upgradeHeight()) {
    return m_upgradeDetectorV3.targetVersion();
  } else if (height > m_upgradeDetectorV2.upgradeHeight()) {
    return m_upgradeDetectorV2.targetVersion();
  } else {
    return BLOCK_MAJOR_VERSION_1;
  }
}

bool CryptoNote::Blockchain::rollback_blockchain_switching(std::list<Block> &original_chain, size_t rollback_height) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  // remove failed subchain
  for (size_t i = m_blocks.size() - 1; i >= rollback_height; i--) {
    popBlock(get_block_hash(m_blocks.back().bl));
  }

    uint32_t height = static_cast<uint32_t>(rollback_height - 1);

  // return back original chain
  for (auto &bl : original_chain) {
    block_verification_context bvc =
      boost::value_initialized<block_verification_context>();
    bool r = pushBlock(bl, get_block_hash(bl), bvc, ++height);
    if (!(r && bvc.m_added_to_main_chain)) {
      logger(ERROR, BRIGHT_RED) << "PANIC!!! failed to add block (again) while "
        "chain switching during the rollback!";
      return false;
    }
  }

  logger(INFO, BRIGHT_YELLOW) << "Rollback success.";
  return true;
}
//------------------------------------------------------------------
// Calculate ln(p) of Poisson distribution
// Original idea : https://stackoverflow.com/questions/30156803/implementing-poisson-distribution-in-c
// Using logarithms avoids dealing with very large (k!) and very small (p < 10^-44) numbers
// lam     - lambda parameter - in our case, how many blocks, on average, you would expect to see in the interval
// k       - k parameter - in our case, how many blocks we have actually seen
//           !!! k must not be zero
// return  - ln(p)
double calc_poisson_ln(double lam, uint64_t k)
{
  double logx = -lam + k * log(lam);
  do
  {
    logx -= log(k); // This can be tabulated
  } while (--k > 0);
  return logx;
}

std::vector<Crypto::Hash> CryptoNote::Blockchain::alternativeChainIds(const std::list<blocks_ext_by_hash::iterator>& altChain) {
  std::vector<Crypto::Hash> ids;
  ids.reserve(altChain.size());
  for (const auto& entry : altChain) ids.push_back(entry->first);
  return ids;
}

// m_alternative_chains is a flat hash map: an insert may resize it and move
// every element, so iterators taken before an insert are re-found by key.
std::list<CryptoNote::Blockchain::blocks_ext_by_hash::iterator>
CryptoNote::Blockchain::findAlternativeChainEntries(const std::vector<Crypto::Hash>& ids) {
  std::list<blocks_ext_by_hash::iterator> entries;
  for (const auto& id : ids) entries.push_back(m_alternative_chains.find(id));
  return entries;
}

bool CryptoNote::Blockchain::switch_to_alternative_blockchain(std::list<blocks_ext_by_hash::iterator>& alt_chain, bool discard_disconnected_chain) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  if (!(alt_chain.size())) {
    logger(ERROR, BRIGHT_RED) << "switch_to_alternative_blockchain: empty chain passed";
    return false;
  }

  size_t split_height = alt_chain.front()->second.height;

  if (!(m_blocks.size() > split_height)) {
    logger(ERROR, BRIGHT_RED) << "switch_to_alternative_blockchain: blockchain size is lower than split height";
    return false;
  }

   //-------------------------------------------------------------------------------------------------
  // For longer reorgs, check if the timestamps are probable - if they aren't the diff algo has failed
  // This check is meant to detect an offline bypass of timestamp < time() + ftl check
  // It doesn't need to be very strict as it synergises with the median check
  if (alt_chain.size() >= CryptoNote::parameters::POISSON_CHECK_TRIGGER)
  {
	  uint64_t alt_chain_size = alt_chain.size();
	  uint64_t high_timestamp = alt_chain.back()->second.bl.timestamp;
	  Crypto::Hash low_block = alt_chain.front()->second.bl.previousBlockHash;
	  //Make sure that the high_timestamp is really highest
	  for (const blocks_ext_by_hash::iterator &it : alt_chain)
	  {
		  if (high_timestamp < it->second.bl.timestamp)
			  high_timestamp = it->second.bl.timestamp;
	  }
	  uint64_t block_ftl = CryptoNote::parameters::CRYPTONOTE_BLOCK_FUTURE_TIME_LIMIT;
	  // This would fail later anyway
	  if (high_timestamp > get_adjusted_time() + block_ftl)
	  {
		  logger(ERROR, BRIGHT_RED) << "Attempting to move to an alternate chain, but it failed FTL check! timestamp: " << high_timestamp << " limit: " << get_adjusted_time() + block_ftl;
		  return false;
	  }
	  logger(INFO) << "Poisson check triggered by reorg size of " << alt_chain_size;
	  uint64_t failed_checks = 0, i = 1;
	  constexpr Crypto::Hash zero_hash = { 0 };
	  for (; i <= CryptoNote::parameters::POISSON_CHECK_DEPTH; i++)
	  {
		  // This means we reached the genesis block
		  if (low_block == zero_hash)
			  break;
		  Block blk;
		  getBlockByHash(low_block, blk);
		  uint64_t low_timestamp = blk.timestamp;
		  low_block = blk.previousBlockHash;
		  if (low_timestamp >= high_timestamp)
		  {
			  logger(INFO) << "Skipping check at depth " << i << " due to tampered timestamp on main chain.";
			  failed_checks++;
			  continue;
		  }
		  double lam = double(high_timestamp - low_timestamp) / double(CryptoNote::parameters::DIFFICULTY_TARGET);
		  if (calc_poisson_ln(lam, alt_chain_size + i) < CryptoNote::parameters::POISSON_LOG_P_REJECT)
		  {
			  logger(INFO) << "Poisson check at depth " << i << " failed! delta_t: " << (high_timestamp - low_timestamp) << " size: " << alt_chain_size + i;
			  failed_checks++;
  }

  }

  i--; //Convert to number of checks
	  logger(INFO) << "Poisson check result " << failed_checks << " fails out of " << i;
	  if (failed_checks > i / 2)
	  {
		  logger(ERROR, BRIGHT_RED) << "Attempting to move to an alternate chain, but it failed Poisson check! " << failed_checks << " fails out of " << i << " alt_chain_size: " << alt_chain_size;
		  return false;
	  }
	  }

   // Compare transactions in proposed alt chain vs current main chain and reject if some transaction is missing in the alt chain
  std::vector<Crypto::Hash> mainChainTxHashes, altChainTxHashes;
  for (size_t i = m_blocks.size() - 1; i >= split_height; i--) {
    Block b = m_blocks[i].bl;
    std::copy(b.transactionHashes.begin(), b.transactionHashes.end(), std::inserter(mainChainTxHashes, mainChainTxHashes.end()));
  }
  for (auto alt_ch_iter = alt_chain.begin(); alt_ch_iter != alt_chain.end(); alt_ch_iter++) {
    auto ch_ent = *alt_ch_iter;
    Block b = ch_ent->second.bl;
    std::copy(b.transactionHashes.begin(), b.transactionHashes.end(), std::inserter(altChainTxHashes, altChainTxHashes.end()));
  }
  for (auto main_ch_it = mainChainTxHashes.begin(); main_ch_it != mainChainTxHashes.end(); main_ch_it++) {
    auto tx_hash = *main_ch_it;
    if (std::find(altChainTxHashes.begin(), altChainTxHashes.end(), tx_hash) == altChainTxHashes.end()) {
      logger(ERROR, BRIGHT_RED) << "Attempting to switch to an alternate chain, but it lacks transaction " << Common::podToHex(tx_hash) << " from main chain, rejected";
      mainChainTxHashes.clear();
      mainChainTxHashes.shrink_to_fit();
      altChainTxHashes.clear();
      altChainTxHashes.shrink_to_fit();
      return false;
    }
  }

  //disconnecting old chain
  std::list<Block> disconnected_chain;
  for (size_t i = m_blocks.size() - 1; i >= split_height; i--) {
    Block b = m_blocks[i].bl;
    popBlock(get_block_hash(b));
    //if (!(r)) { logger(ERROR, BRIGHT_RED) << "failed to remove block on chain switching"; return false; }
    disconnected_chain.push_front(b);
  }

    uint32_t height = static_cast<uint32_t>(split_height - 1);

  //connecting new alternative chain
  for (auto alt_ch_iter = alt_chain.begin(); alt_ch_iter != alt_chain.end(); alt_ch_iter++) {
    auto ch_ent = *alt_ch_iter;
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    bool r = pushBlock(ch_ent->second.bl, get_block_hash(ch_ent->second.bl), bvc, ++height);
    if (!r || !bvc.m_added_to_main_chain) {
      logger(INFO, BRIGHT_WHITE) << "Failed to switch to alternative blockchain";
      rollback_blockchain_switching(disconnected_chain, split_height);
      //add_block_as_invalid(ch_ent->second, get_block_hash(ch_ent->second.bl));
      logger(INFO, BRIGHT_WHITE) << "The block was inserted as invalid while connecting new alternative chain,  block_id: " << get_block_hash(ch_ent->second.bl);
      m_orthanBlocksIndex.remove(ch_ent->second.bl);
      m_alternative_chains.erase(ch_ent);

      for (auto alt_ch_to_orph_iter = ++alt_ch_iter; alt_ch_to_orph_iter != alt_chain.end(); alt_ch_to_orph_iter++) {
        //block_verification_context bvc = boost::value_initialized<block_verification_context>();
        //add_block_as_invalid((*alt_ch_iter)->second, (*alt_ch_iter)->first);
        m_orthanBlocksIndex.remove((*alt_ch_to_orph_iter)->second.bl);
        m_alternative_chains.erase(*alt_ch_to_orph_iter);
      }

      return false;
    }
  }

  // The switched-in blocks leave the alternative map before the old chain
  // enters it: inserting can resize the flat map and invalidate alt_chain.
  std::vector<Crypto::Hash> blocksFromCommonRoot;
  blocksFromCommonRoot.reserve(alt_chain.size() + 1);
  blocksFromCommonRoot.push_back(alt_chain.front()->second.bl.previousBlockHash);

  //removing all_chain entries from alternative chain
  for (auto ch_ent : alt_chain) {
    blocksFromCommonRoot.push_back(get_block_hash(ch_ent->second.bl));
    m_orthanBlocksIndex.remove(ch_ent->second.bl);
    m_alternative_chains.erase(ch_ent);
  }

  if (!discard_disconnected_chain) {
    //pushing old chain as alternative chain
    for (auto& old_ch_ent : disconnected_chain) {
      block_verification_context bvc = boost::value_initialized<block_verification_context>();
      bool r = handle_alternative_block(old_ch_ent, get_block_hash(old_ch_ent), bvc, false);
      if (!r) {
        logger(WARNING, BRIGHT_MAGENTA) << ("Failed to push ex-main chain blocks to alternative chain ");
        break;
      }
    }
  }

  sendMessage(BlockchainMessage(ChainSwitchMessage(std::move(blocksFromCommonRoot))));

  logger(INFO, BRIGHT_BLUE) << "REORGANIZE SUCCESS! on height: " << split_height << ", new blockchain size: " << m_blocks.size();
  return true;
}

//------------------------------------------------------------------
// This function calculates the difficulty target for the block being added to an alternate chain.
difficulty_type CryptoNote::Blockchain::get_next_difficulty_for_alternative_chain(const std::list<blocks_ext_by_hash::iterator>& alt_chain, BlockEntry& bei) {
  std::vector<uint64_t> timestamps;
  std::vector<difficulty_type> cumulative_difficulties;
  uint8_t BlockMajorVersion = getBlockMajorVersionForHeight(static_cast<uint32_t>(m_blocks.size()));

  // if the alt chain isn't long enough to calculate the difficulty target
  // based on its blocks alone, need to get more blocks from the main chain
  if (alt_chain.size() < m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion)) {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    size_t main_chain_stop_offset = alt_chain.size() ? alt_chain.front()->second.height : bei.height;
    size_t main_chain_count = m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion) - std::min(m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion), alt_chain.size());
    main_chain_count = std::min(main_chain_count, main_chain_stop_offset);
    size_t main_chain_start_offset = main_chain_stop_offset - main_chain_count;

    if (!main_chain_start_offset)
      ++main_chain_start_offset; //skip genesis block

    // get difficulties and timestamps from relevant main chain blocks
    for (; main_chain_start_offset < main_chain_stop_offset; ++main_chain_start_offset) {
      timestamps.push_back(m_blocks[main_chain_start_offset].bl.timestamp);
      cumulative_difficulties.push_back(m_blocks[main_chain_start_offset].cumulative_difficulty);
    }

    // make sure we haven't accidentally grabbed too many blocks... ???
    if (!((alt_chain.size() + timestamps.size()) <= m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion))) {
      logger(ERROR, BRIGHT_RED) << "Internal error, alt_chain.size()[" << alt_chain.size() << "] + timestamps.size()[" << timestamps.size() <<
        "] NOT <= m_currency.difficultyBlocksCount()[" << m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion) << ']'; return false;
    }
    for (auto it : alt_chain) {
      timestamps.push_back(it->second.bl.timestamp);
      cumulative_difficulties.push_back(it->second.cumulative_difficulty);
    }
  // if the alt chain is long enough for the difficulty calc, grab difficulties
  // and timestamps from it alone
  } else {
    timestamps.resize(std::min(alt_chain.size(), m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion)));
	cumulative_difficulties.resize(std::min(alt_chain.size(), m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion)));
    size_t count = 0;
    size_t max_i = timestamps.size() - 1;
    // get difficulties and timestamps from most recent blocks in alt chain
    BOOST_REVERSE_FOREACH(auto it, alt_chain) {
      timestamps[max_i - count] = it->second.bl.timestamp;
      cumulative_difficulties[max_i - count] = it->second.cumulative_difficulty;
      count++;
      if (count >= m_currency.difficultyBlocksCountByBlockVersion(BlockMajorVersion)) {
        break;
      }
    }
  }

  return m_currency.nextDifficulty(static_cast<uint32_t>(m_blocks.size()), BlockMajorVersion, timestamps, cumulative_difficulties);
}

static bool keyOutputsAreDistinct(const CryptoNote::Transaction& tx) {
  std::set<std::string> keys;
  for (const CryptoNote::TransactionOutput& out : tx.outputs) {
    const CryptoNote::KeyOutput* keyOutput = boost::get<CryptoNote::KeyOutput>(&out.target);
    if (keyOutput != nullptr &&
        !keys.insert(std::string(reinterpret_cast<const char*>(keyOutput->key.data), sizeof(keyOutput->key.data))).second) {
      return false;
    }
  }
  return true;
}

static bool outputKeysArePrimeOrder(const CryptoNote::TransactionPrefix& tx) {
  for (const CryptoNote::TransactionOutput& out : tx.outputs) {
    std::vector<Crypto::PublicKey> keys;
    if (const auto* key = boost::get<CryptoNote::KeyOutput>(&out.target)) {
      keys = {key->key};
    } else if (const auto term = CryptoNote::termKeyOutputOf(out.target)) {
      keys = {term->key};
    } else if (const auto* multisignature = boost::get<CryptoNote::MultisignatureOutput>(&out.target)) {
      keys = multisignature->keys;
    } else if (const auto* escrow = boost::get<CryptoNote::TransactionOutputSwapEscrow>(&out.target)) {
      keys = {escrow->claimKey, escrow->refundKey, escrow->adaptorPoint};
    } else if (const auto* unified = boost::get<CryptoNote::TransactionOutputUnified>(&out.target)) {
      keys = {unified->key};
    } else if (const auto* order = boost::get<CryptoNote::TransactionOutputOrder>(&out.target)) {
      keys = {order->spendKey, order->viewKey};
    } else {
      return false;
    }
    if (!std::all_of(keys.begin(), keys.end(),
                     [](const Crypto::PublicKey& point) { return Crypto::isPrimeOrderPoint(point); })) {
      return false;
    }
  }
  return true;
}

// From v11 every key an output carries is a point of the prime-order subgroup.
static bool outputKeysAreValid(const CryptoNote::TransactionPrefix& tx, uint8_t blockMajorVersion,
                               std::optional<bool>* known = nullptr) {
  if (blockMajorVersion < CryptoNote::BLOCK_MAJOR_VERSION_11) return true;
  if (known != nullptr && known->has_value()) return **known;
  const bool valid = outputKeysArePrimeOrder(tx);
  if (known != nullptr) *known = valid;
  return valid;
}

static bool paysOnlyKeyOutputs(const CryptoNote::Transaction& tx) {
  return std::all_of(tx.outputs.begin(), tx.outputs.end(), [](const CryptoNote::TransactionOutput& out) {
    return out.target.type() == typeid(CryptoNote::KeyOutput);
  });
}

bool CryptoNote::Blockchain::prevalidate_miner_transaction(const Block& b, uint32_t height) {

  if (!(b.baseTransaction.inputs.size() == 1)) {
    logger(ERROR, BRIGHT_RED)
      << "coinbase transaction in block has no inputs";
    return false;
  }

  if (!(b.baseTransaction.inputs[0].type() == typeid(BaseInput))) {
    logger(ERROR, BRIGHT_RED)
      << "coinbase transaction in block has wrong type";
    return false;
  }

  if (boost::get<BaseInput>(b.baseTransaction.inputs[0]).blockIndex != height) {
    logger(INFO, BRIGHT_RED) << "The miner transaction in block has invalid height: " <<
      boost::get<BaseInput>(b.baseTransaction.inputs[0]).blockIndex << ", expected: " << height;
    return false;
  }

  if (!(b.baseTransaction.unlockTime == height + m_currency.minedMoneyUnlockWindow())) {
    logger(ERROR, BRIGHT_RED)
      << "coinbase transaction has the wrong unlock time="
      << b.baseTransaction.unlockTime << ", expected "
      << height + m_currency.minedMoneyUnlockWindow();
    return false;
  }

  if (!check_outs_valid(b.baseTransaction, nullptr, m_currency.depositMinTerm(), m_currency.depositMaxTerm())) {
    logger(INFO, BRIGHT_RED) << "miner transaction have invalid outputs";
    return false;
  }

  if (!transactionOutputsAllowedAt(b.baseTransaction, b.majorVersion)) {
    logger(INFO, BRIGHT_RED) << "miner transaction carries an output type or scheme that block version "
                             << static_cast<int>(b.majorVersion) << " refuses";
    return false;
  }

  if (!outputKeysAreValid(b.baseTransaction, b.majorVersion)) {
    logger(INFO, BRIGHT_RED) << "miner transaction has an output key outside the prime-order subgroup";
    return false;
  }

  if (!check_outs_overflow(b.baseTransaction)) {
    logger(INFO, BRIGHT_RED) << "miner transaction has money overflow in block " << get_block_hash(b);
    return false;
  }

  // Coinbase transactions are settled before regular transaction validation.
  // Reject all v11 settlement tags here so a miner cannot create AuntPoL,
  // pool, or orderbook state without a spendable input backing it.
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    // The coinbase skips check_tx_outputs and validateSettlement, so any other
    // output type would be HEAT, CD principal or LP shares with nothing burned.
    if (!paysOnlyKeyOutputs(b.baseTransaction)) {
      logger(INFO, BRIGHT_RED) << "coinbase transaction pays a non-key output";
      return false;
    }
    std::vector<TransactionExtraField> extraFields;
    if (!parseTransactionExtraAt(b.baseTransaction.extra, extraFields, b.majorVersion)) {
      logger(INFO, BRIGHT_RED) << "coinbase transaction has malformed extra";
      return false;
    }
    for (const auto& field : extraFields) {
      // Derived from isHeatwaveTag rather than restated as its own list. The two
      // lists had already drifted: isHeatwaveTag names 19 settlement tags while
      // this hand-maintained blacklist named 10, and it omitted the two RETIRED
      // legacy LP tags (TransactionExtraAmmAddLiquidity / AmmRemoveLiquidity).
      //
      // That omission was exploitable. The coinbase is pushed at ~3569, BEFORE the
      // settlement loop at ~3796, so validateSettlement -- which rejects the
      // legacy tags for regular transactions -- never sees it. The legacy branch
      // in pushTransaction then adds the tag's self-asserted amounts straight into
      // m_ammPool.reserveXfg/reserveHeat/totalLpShares with no input backing and no
      // overflow guard, letting one miner set AMM reserves for the whole network.
      // m_ammPool IS serialized ("amm_pool"), so a corrupted cache persists those
      // reserves.
      //
      // Deriving the set means any tag added to isHeatwaveTag is rejected here too,
      // so the two lists cannot drift apart again.
      if (isHeatwaveTag(field)) {
        logger(INFO, BRIGHT_RED) << "coinbase transaction carries a v11 settlement tag";
        return false;
      }
      // The coinbase skips settlement and is applied first in its block, so an
      // alias tag there would register without burning the fee, or release or
      // transfer an alias ahead of registrations settlement already admitted.
      if (field.type() == typeid(TransactionExtraAliasRegistration) ||
          field.type() == typeid(TransactionExtraAliasRelease) ||
          field.type() == typeid(TransactionExtraAliasTransfer)) {
        logger(INFO, BRIGHT_RED) << "coinbase transaction carries an alias tag";
        return false;
      }
    }
  }

  if (m_currency.heatwaveRefusalActive(height, b.majorVersion) && !coinbaseIsPlainBeforeV11(b.baseTransaction)) {
    logger(INFO, BRIGHT_RED) << "miner transaction in block " << get_block_hash(b)
                             << " carries a Heatwave item refused below v11";
    return false;
  }

  return true;
}

bool CryptoNote::Blockchain::validate_miner_transaction(const Block& b, uint32_t height, size_t cumulativeBlockSize,
  uint64_t alreadyGeneratedCoins, uint64_t fee, uint64_t& reward, int64_t& emissionChange, const std::vector<Transaction>& blockTransactions,
  uint64_t remint) {

  const uint8_t blockMajorVersion = getBlockMajorVersionForHeight(height);
  if (blockMajorVersion >= BLOCK_MAJOR_VERSION_11 && !coinbasePaysMinerNoteSplit(b.baseTransaction, remint)) {
    logger(ERROR, BRIGHT_RED) << "Coinbase at height " << height << " does not pay the miner the note split of its reward";
    return false;
  }

  uint64_t coinbaseTotal = 0;
  for (auto& o : b.baseTransaction.outputs) {
    coinbaseTotal += o.amount;
  }
  // The quarterly re-mint returns coins generated once already: it is
  // outside the block reward and outside emission.
  if (remint > 0) {
    if (!coinbasePaysRemint(b.baseTransaction, remint, blockMajorVersion)) {
      logger(ERROR, BRIGHT_RED) << "Coinbase at height " << height << " does not re-mint the "
                                << m_currency.formatAmount(remint) << " XFG of re-mint burns to the dev fund";
      return false;
    }
    coinbaseTotal -= remint;
  }

  // For blocks in the checkpoint zone, the checkpoint hash already guarantees the block
  // is valid. Skip reward validation since the penalty calculation depends on a moving
  // median that may differ during re-sync vs original validation. Accept the miner's
  // actual reward as the true emission.
  if (m_checkpoints.is_in_checkpoint_zone(height)) {
    reward = coinbaseTotal;
    emissionChange = coinbaseTotal - fee;
    logger(DEBUGGING) << "Checkpoint zone block at height " << height
      << ", accepting miner reward: " << m_currency.formatAmount(coinbaseTotal);
    return true;
  }

  std::vector<size_t> lastBlocksSizes;
  get_last_n_blocks_sizes(lastBlocksSizes, m_currency.rewardBlocksWindow());
  size_t blocksSizeMedian = Common::medianValue(lastBlocksSizes);

  // Use deterministic height-indexed burn amount for reward calculation
  // Burns through block N-1 determine the reward for block N
  uint64_t burnedAtPrevHeight = (height > 0) ? m_bankingIndex.getBurnedXfgAtHeight(height - 1) : 0;

  if (!m_currency.getBlockReward(blockMajorVersion, blocksSizeMedian, cumulativeBlockSize, alreadyGeneratedCoins, fee, height, reward, emissionChange, burnedAtPrevHeight)) {
    logger(DEBUGGING) << "block size " << cumulativeBlockSize << " is bigger than what is currently allowed on Fuego's blockchain";
    return false;
  }

  if (blockMajorVersion >= CryptoNote::BLOCK_MAJOR_VERSION_10) {
    // V10+: Validate coinbase matches expected reward
    if (coinbaseTotal != reward) {
      logger(ERROR, BRIGHT_RED) << "Coinbase mismatch at height " << height << ": "
        << m_currency.formatAmount(coinbaseTotal) << " (actual) vs "
        << m_currency.formatAmount(reward) << " (expected)";
      return false;
    }
  } else {
    // Pre-v10: only reject if miner claims MORE than the calculated reward.
    // Miners may legitimately claim less (underspend just reduces emission).
    if (coinbaseTotal > reward) {
      logger(ERROR, BRIGHT_RED) << "Coinbase transaction spends too much at height " << height << ": "
        << m_currency.formatAmount(coinbaseTotal) << " (actual) vs "
        << m_currency.formatAmount(reward) << " (expected)";
      return false;
    }

    if (coinbaseTotal != reward) {
      // Miner underspent — use actual miner reward for emission tracking
      reward = coinbaseTotal;
      emissionChange = coinbaseTotal - fee;
    }
  }

  return true;
}


bool CryptoNote::Blockchain::getBackwardBlocksSize(size_t from_height, std::vector<size_t>& sz, size_t count) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (!(from_height < m_blocks.size())) {
    logger(ERROR, BRIGHT_RED)
      << "Internal error: get_backward_blocks_sizes called with from_height="
      << from_height << ", blockchain height = " << m_blocks.size();
    return false;
  }
  size_t start_offset = (from_height + 1) - std::min((from_height + 1), count);
  for (size_t i = start_offset; i <= from_height && i < m_blocks.size(); i++) {
    sz.push_back(m_blocks[i].block_cumulative_size);
  }

  return true;
}


bool CryptoNote::Blockchain::get_last_n_blocks_sizes(std::vector<size_t>& sz, size_t count) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (!m_blocks.size()) {
    return true;
  }

  size_t height = m_blocks.size() - 1;
  if (height >= m_blocks.size()) {
    logger(ERROR, BRIGHT_RED) << "Invalid height calculation in get_last_n_blocks_sizes";
    return false;
  }
  return getBackwardBlocksSize(height, sz, count);
}

uint64_t CryptoNote::Blockchain::getCurrentCumulativeBlocksizeLimit() const {
  return m_current_block_cumul_sz_limit;
}

bool CryptoNote::Blockchain::complete_timestamps_vector(uint8_t blockMajorVersion, uint64_t start_top_height, std::vector<uint64_t>& timestamps) {
  if (m_blocks.empty()) {
    logger(WARNING, BRIGHT_YELLOW) << "Cannot complete timestamps vector: blockchain is empty";
    return false;
  }
   if (timestamps.size() >= m_currency.timestampCheckWindow(blockMajorVersion))
    return true;

  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  size_t need_elements = m_currency.timestampCheckWindow(blockMajorVersion) - timestamps.size();
  if (!(start_top_height < m_blocks.size())) { logger(ERROR, BRIGHT_RED) << "internal error: passed start_height = " << start_top_height << " not less then m_blocks.size()=" << m_blocks.size(); return false; }
  size_t stop_offset = start_top_height > need_elements ? start_top_height - need_elements : 0;
  do {
    timestamps.push_back(m_blocks[start_top_height].bl.timestamp);
    if (start_top_height == 0)
      break;
    --start_top_height;
  } while (start_top_height != stop_offset);
  return true;
}

bool CryptoNote::Blockchain::handle_alternative_block(const Block& b, const Crypto::Hash& id, block_verification_context& bvc, bool sendNewAlternativeBlockMessage) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  auto block_height = get_block_height(b);
  if (block_height == 0) {
    logger(ERROR, BRIGHT_RED) <<
      "Block with id: " << Common::podToHex(id) << " (as alternative) has wrong miner transaction";
    bvc.m_verification_failed = true;
    return false;
  }

  if (!m_checkpoints.is_alternative_block_allowed(getCurrentBlockchainHeight(), block_height)) {
    logger(TRACE) << "Block with id: " << id << std::endl <<
      " can't be accepted for alternative chain, block height: " << block_height << std::endl <<
      " blockchain height: " << getCurrentBlockchainHeight();
    bvc.m_verification_failed = true;
    return false;
  }

  if (!checkBlockVersion(b, id)) {
    bvc.m_verification_failed = true;
    return false;
  }

  if (!checkParentBlockSize(b, id)) {
    bvc.m_verification_failed = true;
    return false;
  }

  size_t cumulativeSize;
  if (!getBlockCumulativeSize(b, cumulativeSize)) {
    logger(TRACE) << "Block with id: " << id << " has at least one unknown transaction. Cumulative size is imprecisely calculated";
  }

  if (!checkCumulativeBlockSize(id, cumulativeSize, block_height)) {
    bvc.m_verification_failed = true;
    return false;
  }

  //block is not related with head of main chain
  //first of all - look in alternative chains container
  uint32_t mainPrevHeight = 0;
  const bool mainPrev = m_blockIndex.getBlockHeight(b.previousBlockHash, mainPrevHeight);
  const auto it_prev = m_alternative_chains.find(b.previousBlockHash);

  if (it_prev != m_alternative_chains.end() || mainPrev) {
    //we have new block in alternative chain

    //build alternative subchain, front -> mainchain, back -> alternative head
    blocks_ext_by_hash::iterator alt_it = it_prev; //m_alternative_chains.find()
    std::list<blocks_ext_by_hash::iterator> alt_chain;
    std::vector<uint64_t> timestamps;
    while (alt_it != m_alternative_chains.end()) {
      alt_chain.push_front(alt_it);
      timestamps.push_back(alt_it->second.bl.timestamp);
      alt_it = m_alternative_chains.find(alt_it->second.bl.previousBlockHash);
    }

    // if block to be added connects to known blocks that aren't part of the
    // main chain -- that is, if we're adding on to an alternate chain
    if (alt_chain.size()) {
      // make sure alt chain doesn't somehow start past the end of the main chain
      if (!(m_blocks.size() > alt_chain.front()->second.height)) { logger(ERROR, BRIGHT_RED) << "main blockchain wrong height"; return false; }
      // make sure block connects correctly to the main chain
	  Crypto::Hash h = NULL_HASH;
      get_block_hash(m_blocks[alt_chain.front()->second.height - 1].bl, h);
      if (!(h == alt_chain.front()->second.bl.previousBlockHash)) { logger(ERROR, BRIGHT_RED) << "alternative chain has wrong connection to main chain"; return false; }
      complete_timestamps_vector(b.majorVersion, alt_chain.front()->second.height - 1, timestamps);
    } else {
      // if block parent is not part of main chain or an alternate chain, we ignore it
      if (!(mainPrev)) { logger(ERROR, BRIGHT_RED) << "internal error: broken imperative condition it_main_prev != m_blocks_index.end()"; return false; }
      complete_timestamps_vector(b.majorVersion, mainPrevHeight, timestamps);
    }

    // check timestamp correct - verify that the block's timestamp is within the acceptable range
    // (not earlier than the median of the last X blocks)
    if (!check_block_timestamp(timestamps, b)) {
      logger(INFO, BRIGHT_RED) <<
        "Block with id: " << id
        << ENDL << " for alternative chain, has an invalid timestamp: " << b.timestamp;
      //add_block_as_invalid(b, id);//do not add blocks to invalid storage before proof of work check was passed
      bvc.m_verification_failed = true;
      return false;
    }

    BlockEntry bei = boost::value_initialized<BlockEntry>();
    bei.bl = b;
    bei.height = static_cast<uint32_t>(alt_chain.size() ? it_prev->second.height + 1 : mainPrevHeight + 1);

    bool is_a_checkpoint;
    if (!m_checkpoints.check_block(bei.height, id, is_a_checkpoint)) {
      logger(ERROR, BRIGHT_RED) <<
        "CHECKPOINT VALIDATION FAILED";
      bvc.m_verification_failed = true;
      return false;
    }

    // Always check PoW for alternative blocks
    m_is_in_checkpoint_zone = false;
    // Check the block's hash against the difficulty target for its alt chain
    difficulty_type current_diff = get_next_difficulty_for_alternative_chain(alt_chain, bei);
    if (!(current_diff)) { logger(ERROR, BRIGHT_RED) << "!!!!!!! DIFFICULTY OVERHEAD !!!!!!!"; return false; }
    Crypto::Hash proof_of_work = NULL_HASH;
    if (!m_currency.checkProofOfWork(m_cn_context, bei.bl, current_diff, proof_of_work)) {
      logger(INFO, BRIGHT_RED) <<
        "Block with id: " << id
        << ENDL << " for alternative chain, lacks enough proof of work: " << proof_of_work
        << ENDL << " expected difficulty: " << current_diff;
      bvc.m_verification_failed = true;
      return false;
    }

    if (!prevalidate_miner_transaction(b, bei.height)) {
      logger(INFO, BRIGHT_RED) <<
        "Block with id: " << Common::podToHex(id) << " (as alternative) has wrong miner transaction.";
      bvc.m_verification_failed = true;
      return false;
    }

    bei.cumulative_difficulty = alt_chain.size() ? it_prev->second.cumulative_difficulty : m_blocks[mainPrevHeight].cumulative_difficulty;
    bei.cumulative_difficulty += current_diff;

#ifdef _DEBUG
    auto i_dres = m_alternative_chains.find(id);
    if (!(i_dres == m_alternative_chains.end())) { logger(ERROR, BRIGHT_RED) << "insertion of new alternative block returned as it already exists"; return false; }
#endif

    const std::vector<Crypto::Hash> altChainIds = alternativeChainIds(alt_chain);
    auto i_res = m_alternative_chains.insert(blocks_ext_by_hash::value_type(id, bei));
    if (!(i_res.second)) { logger(ERROR, BRIGHT_RED) << "insertion of new alternative block returned as it already exists"; return false; }

    m_orthanBlocksIndex.add(bei.bl);

    alt_chain = findAlternativeChainEntries(altChainIds);
    alt_chain.push_back(m_alternative_chains.find(id));

    if (is_a_checkpoint) {
      //do reorganize!
      logger(INFO, BRIGHT_YELLOW) <<
        "###### REORGANIZE on height: " << alt_chain.front()->second.height << " of " << m_blocks.size() - 1 <<
        ", checkpoint is found in alternative chain on height " << bei.height;
      bool r = switch_to_alternative_blockchain(alt_chain, true);
      if (r) {
        bvc.m_added_to_main_chain = true;
        bvc.m_switched_to_alt_chain = true;
      } else {
        bvc.m_verification_failed = true;
      }
      return r;
    } else if (m_blocks.back().cumulative_difficulty < bei.cumulative_difficulty) //check if difficulty bigger then in main chain
    {
      //do reorganize!
      logger(INFO, BRIGHT_YELLOW) <<
        "###### REORGANIZE on height: " << alt_chain.front()->second.height << " of " << m_blocks.size() - 1 << " with cumulative_difficulty " << m_blocks.back().cumulative_difficulty
        << ENDL << " alternative blockchain size: " << alt_chain.size() << " with cumulative_difficulty " << bei.cumulative_difficulty;
      bool r = switch_to_alternative_blockchain(alt_chain, false);
      if (r) {
        bvc.m_added_to_main_chain = true;
        bvc.m_switched_to_alt_chain = true;
      } else {
        bvc.m_verification_failed = true;
      }
      return r;
    } else {
      logger(INFO, BRIGHT_YELLOW) <<
        "----- BLOCK ADDED AS ALTERNATIVE ON HEIGHT " << bei.height
        << ENDL << "id:\t" << id
        << ENDL << "PoW:\t" << proof_of_work
        << ENDL << "difficulty:\t" << current_diff;
      if (sendNewAlternativeBlockMessage) {
        sendMessage(BlockchainMessage(NewAlternativeBlockMessage(id)));
      }
      return true;
    }
  } else {
    //block orphaned
    bvc.m_marked_as_orphaned = true;
    logger(INFO, BRIGHT_RED) <<
      "Block recognized as orphaned and rejected, id = " << id;
  }

  return true;
}

bool CryptoNote::Blockchain::getBlocks(uint32_t start_offset, uint32_t count, std::list<Block>& blocks, std::list<Transaction>& txs) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (start_offset >= m_blocks.size())
    return false;
  for (size_t i = start_offset; i < start_offset + count && i < m_blocks.size(); i++) {
    blocks.push_back(m_blocks[i].bl);
    std::list<Crypto::Hash> missed_ids;
    getTransactions(m_blocks[i].bl.transactionHashes, txs, missed_ids);
    if (!(!missed_ids.size())) { logger(ERROR, BRIGHT_RED) << "have missed transactions in own block of main blockchain"; return false; }
  }

  return true;
}

bool CryptoNote::Blockchain::getBlocks(uint32_t start_offset, uint32_t count, std::list<Block>& blocks) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (start_offset >= m_blocks.size()) {
    return false;
  }

  for (uint32_t i = start_offset; i < start_offset + count && i < m_blocks.size(); i++) {
    blocks.push_back(m_blocks[i].bl);
  }

  return true;
}

bool CryptoNote::Blockchain::handleGetObjects(NOTIFY_REQUEST_GET_OBJECTS::request& arg, NOTIFY_RESPONSE_GET_OBJECTS::request& rsp) { //Deprecated. Should be removed with CryptoNoteProtocolHandler.
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  rsp.current_blockchain_height = getCurrentBlockchainHeight();
  std::list<Block> blocks;
  getBlocks(arg.blocks, blocks, rsp.missed_ids);

  for (const auto& bl : blocks) {
    std::list<Crypto::Hash> missed_tx_id;
    std::list<Transaction> txs;
    getTransactions(bl.transactionHashes, txs, rsp.missed_ids);
    if (!(!missed_tx_id.size())) { logger(ERROR, BRIGHT_RED) << "Internal error: have missed missed_tx_id.size()=" << missed_tx_id.size() << ENDL << "for block id = " << get_block_hash(bl); return false; } //WTF???
    rsp.blocks.push_back(block_complete_entry());
    block_complete_entry& e = rsp.blocks.back();
    //pack block
    e.block = asString(toBinaryArray(bl));
    //pack transactions
    for (Transaction& tx : txs) {
      e.txs.push_back(asString(toBinaryArray(tx)));
    }
  }

  //get another transactions, if need
  std::list<Transaction> txs;
  getTransactions(arg.txs, txs, rsp.missed_ids);
  //pack aside transactions
  for (const auto& tx : txs) {
    rsp.txs.push_back(asString(toBinaryArray(tx)));
  }

  return true;
}

bool CryptoNote::Blockchain::getAlternativeBlocks(std::list<Block>& blocks) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  for (auto& alt_bl : m_alternative_chains) {
    blocks.push_back(alt_bl.second.bl);
  }

  return true;
}

uint32_t CryptoNote::Blockchain::getAlternativeBlocksCount() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return static_cast<uint32_t>(m_alternative_chains.size());
}

bool CryptoNote::Blockchain::add_out_to_get_random_outs(std::vector<std::pair<TxIndex, uint16_t>>& amount_outs, COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount& result_outs, uint64_t amount, size_t i) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  const Transaction& tx = transactionByIndex(amount_outs[i].first).tx;
  if (!(tx.outputs.size() > amount_outs[i].second)) {
    logger(ERROR, BRIGHT_RED) << "internal error: in global outs index, transaction out index="
      << amount_outs[i].second << " more than transaction outputs = " << tx.outputs.size() << ", for tx id = " << getObjectHash(tx); return false;
  }
  if (!(tx.outputs[amount_outs[i].second].target.type() == typeid(KeyOutput))) { logger(ERROR, BRIGHT_RED) << "unknown tx out type"; return false; }

  //check if transaction is unlocked
  if (!is_tx_spendtime_unlocked(tx.unlockTime))
    return false;

  COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::out_entry& oen = *result_outs.outs.insert(result_outs.outs.end(), COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::out_entry());
  oen.global_amount_index = static_cast<uint32_t>(i);
  oen.out_key = boost::get<KeyOutput>(tx.outputs[amount_outs[i].second].target).key;
  return true;
}

size_t CryptoNote::Blockchain::find_end_of_allowed_index(const std::vector<std::pair<TxIndex, uint16_t>>& amount_outs) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (amount_outs.empty()) {
    return 0;
  }

  size_t i = amount_outs.size();
  do {
    --i;
    // As young as a wallet may spend. Coinbase still locked is left out by its unlock time.
    if (amount_outs[i].first.block + parameters::CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE < getCurrentBlockchainHeight()) {
      return i + 1;
    }
  } while (i != 0);

  return 0;
}

bool CryptoNote::Blockchain::getRandomOutsByAmount(const COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::request& req, COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::response& res) {
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  for (uint64_t amount : req.amounts) {
    COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount& result_outs = *res.outs.insert(res.outs.end(), COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS::outs_for_amount());
    result_outs.amount = amount;
    auto it = m_indexManager.outputs().find(amount);
    if (it == m_indexManager.outputs().end()) {
      logger(ERROR, BRIGHT_RED) <<
        "COMMAND_RPC_GET_RANDOM_OUTPUTS_FOR_AMOUNTS: not outs for amount " << amount << ", wallet should use some real outs when it looks for mixins, so at least one out for this amount should exist";
      continue;//actually this is strange situation, wallet should use some real outs when it lookup for some mix, so, at least one out for this amount should exist
    }

    std::vector<std::pair<TxIndex, uint16_t>>& amount_outs = it->second;
    //it is not good idea to use top fresh outs, because it increases possibility of transaction canceling on split
    //lets find upper bound of not fresh outs
    size_t up_index_limit = find_end_of_allowed_index(amount_outs);
    if (!(up_index_limit <= amount_outs.size())) { logger(ERROR, BRIGHT_RED) << "internal error: find_end_of_allowed_index returned wrong index=" << up_index_limit << ", with amount_outs.size = " << amount_outs.size(); return false; }

    	if(amount_outs.size() > req.outs_count)
    {
      std::set<size_t> used;
      size_t try_count = 0;
      for(uint64_t j = 0; j != req.outs_count && try_count < up_index_limit;)
      {
	    // triangular distribution over [a,b) with a=0, mode c=b=up_index_limit
        uint64_t r = Crypto::rand<uint64_t>() % ((uint64_t)1 << 53);
        double frac = std::sqrt((double)r / ((uint64_t)1 << 53));
        size_t i = (size_t)(frac*up_index_limit);
        if(used.count(i))
          continue;
        bool added = add_out_to_get_random_outs(amount_outs, result_outs, amount, i);
        used.insert(i);
        if(added)
          ++j;
        ++try_count;
      }
    }
     else {
      for(size_t i = 0; i != up_index_limit; i++)
        add_out_to_get_random_outs(amount_outs, result_outs, amount, i);
    }
  }
  return true;
}

bool CryptoNote::Blockchain::getOutputHeights(const std::vector<std::pair<uint64_t, uint32_t>>& queries,
                                  std::vector<uint32_t>& heights) {
  heights.assign(queries.size(), 0);
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  for (size_t i = 0; i < queries.size(); ++i) {
    const uint64_t amount = queries[i].first;
    const uint32_t gindex = queries[i].second;
    auto it = m_indexManager.outputs().find(amount);
    if (it == m_indexManager.outputs().end()) continue;
    if (gindex >= it->second.size()) continue;
    // outputs() entries are pair<TxIndex, uint16_t>; TxIndex.block is the block height
    heights[i] = it->second[gindex].first.block;
  }
  return true;
}

bool CryptoNote::Blockchain::getOutsByAmountAndIndexes(uint64_t amount,
                                                        const std::vector<uint64_t>& indexes,
                                                        std::vector<Crypto::PublicKey>& keys,
                                                        std::vector<uint8_t>* unlocked) {
  if (unlocked) unlocked->assign(indexes.size(), 0);
  keys.assign(indexes.size(), Crypto::PublicKey{});
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  auto it = m_indexManager.outputs().find(amount);
  if (it == m_indexManager.outputs().end()) return true;

  for (size_t i = 0; i < indexes.size(); ++i) {
    const uint64_t gindex = indexes[i];
    if (gindex >= it->second.size()) continue;
    const auto& ref = it->second[gindex];
    const TransactionEntry& txEntry = m_blocks[ref.first.block].transactions[ref.first.transaction];
    if (ref.second >= txEntry.tx.outputs.size()) continue;
    const TransactionOutput& out = txEntry.tx.outputs[ref.second];
    if (out.target.type() != typeid(KeyOutput)) continue;
    keys[i] = ::boost::get<KeyOutput>(out.target).key;
    if (unlocked) (*unlocked)[i] = is_tx_spendtime_unlocked(txEntry.tx.unlockTime) ? 1 : 0;
  }
  return true;
}

bool CryptoNote::Blockchain::getRandomCommitmentOutputsForAmount(uint64_t amount, uint64_t count,
    std::vector<COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry>& result, uint32_t max_height, uint32_t ringTerm) {
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  const uint32_t currentHeight = getCurrentBlockchainHeight();

  auto it = m_indexManager.commitmentOutputs().find(amount);
  if (it == m_indexManager.commitmentOutputs().end() || it->second.empty()) {
    return true; // no commitment outputs at this amount yet — caller handles empty result
  }

  const auto& allRefs = it->second;
  std::vector<size_t> validIndices;
  validIndices.reserve(allRefs.size());

  for (size_t i = 0; i < allRefs.size(); ++i) {
    const bool withinHeightCap = max_height == 0 || allRefs[i].transactionIndex.block <= max_height;
    if (withinHeightCap && ringMayHoldDecoy(allRefs[i], ringTerm, currentHeight)) {
      validIndices.push_back(i);
    }
  }

  if (validIndices.empty()) return true;

  const size_t total = validIndices.size();

  if (total <= count) {
    // Return all valid outputs.
    for (size_t i = 0; i < total; ++i) {
      COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry entry;
      size_t absIdx = validIndices[i];
      entry.global_amount_index = static_cast<uint32_t>(absIdx);
      entry.commit_key = allRefs[absIdx].commitKey;
      result.push_back(entry);
    }
  } else {
    // Triangular distribution: bias toward recent (but still valid) outputs.
    std::set<size_t> used;
    size_t tries = 0;
    const size_t maxTries = count * 20;
    while (result.size() < count && tries < maxTries) {
      ++tries;
      uint64_t r = Crypto::rand<uint64_t>() % ((uint64_t)1 << 53);
      double frac = std::sqrt((double)r / ((uint64_t)1 << 53));
      size_t idxInValid = static_cast<size_t>(frac * total);
      if (idxInValid >= total) idxInValid = total - 1;
      
      size_t absIdx = validIndices[idxInValid];
      if (used.count(absIdx)) continue;
      used.insert(absIdx);
      
      COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry entry;
      entry.global_amount_index = static_cast<uint32_t>(absIdx);
      entry.commit_key = allRefs[absIdx].commitKey;
      result.push_back(entry);
    }
  }

  return true;
}

uint32_t CryptoNote::Blockchain::findBlockchainSupplement(const std::vector<Crypto::Hash>& qblock_ids) {
  assert(!qblock_ids.empty());
  assert(qblock_ids.back() == m_blockIndex.getBlockId(0));

  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  uint32_t blockIndex;
  // assert above guarantees that method returns true
  m_blockIndex.findSupplement(qblock_ids, blockIndex);
  return blockIndex;
}

uint64_t CryptoNote::Blockchain::blockDifficulty(size_t i) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (!(i < m_blocks.size())) { logger(ERROR, BRIGHT_RED) << "wrong block index i = " << i << " at CryptoNote::Blockchain::block_difficulty()"; return 0; }
  if (i == 0)
    return m_blocks[i].cumulative_difficulty;

  return m_blocks[i].cumulative_difficulty - m_blocks[i - 1].cumulative_difficulty;
}

void CryptoNote::Blockchain::print_blockchain(uint64_t start_index, uint64_t end_index) {
  std::stringstream ss;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (start_index >= m_blocks.size()) {
    logger(INFO, BRIGHT_WHITE) <<
      "Wrong starter index set: " << start_index << ", expected max index " << m_blocks.size() - 1;
    return;
  }

  for (size_t i = start_index; i != m_blocks.size() && i != end_index; i++) {
    ss << "height " << i << ", timestamp " << m_blocks[i].bl.timestamp << ", cumul_dif " << m_blocks[i].cumulative_difficulty << ", cumul_size " << m_blocks[i].block_cumulative_size
      << "\nid\t\t" << get_block_hash(m_blocks[i].bl)
      << "\ndifficulty\t\t" << blockDifficulty(i) << ", nonce " << m_blocks[i].bl.nonce << ", tx_count " << m_blocks[i].bl.transactionHashes.size() << ENDL;
  }
  logger(DEBUGGING) <<
    "Current blockchain:" << ENDL << ss.str();
  logger(INFO, BRIGHT_WHITE) <<
    "Blockchain printed with log level 1";
}

void CryptoNote::Blockchain::print_blockchain_index() {
  std::stringstream ss;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  std::vector<Crypto::Hash> blockIds = m_blockIndex.getBlockIds(0, std::numeric_limits<uint32_t>::max());
  logger(INFO, BRIGHT_WHITE) << "Current blockchain index:";

  size_t height = 0;
  for (auto i = blockIds.begin(); i != blockIds.end(); ++i, ++height) {
    logger(INFO, BRIGHT_WHITE) << "id\t\t" << *i << " height" << height;
  }

}

void CryptoNote::Blockchain::print_blockchain_outs(const std::string& file) {
  std::stringstream ss;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  for (const outputs_container::value_type& v : m_indexManager.outputs().data()) {
    const std::vector<std::pair<TxIndex, uint16_t>>& vals = v.second;
    if (!vals.empty()) {
      ss << "amount: " << v.first << ENDL;
      for (size_t i = 0; i != vals.size(); i++) {
        ss << "\t" << getObjectHash(transactionByIndex(vals[i].first).tx) << ": " << vals[i].second << ENDL;
      }
    }
  }

  if (Common::saveStringToFile(file, ss.str())) {
    logger(INFO, BRIGHT_WHITE) <<
      "Current outputs index written to file: " << file;
  } else {
    logger(WARNING, BRIGHT_MAGENTA) <<
      "Failed to write current outputs index to file: " << file;
  }
}

std::vector<Crypto::Hash> CryptoNote::Blockchain::findBlockchainSupplement(const std::vector<Crypto::Hash>& remoteBlockIds, size_t maxCount,
  uint32_t& totalBlockCount, uint32_t& startBlockIndex) {

  assert(!remoteBlockIds.empty());
  assert(remoteBlockIds.back() == m_blockIndex.getBlockId(0));

  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  totalBlockCount = getCurrentBlockchainHeight();
  startBlockIndex = findBlockchainSupplement(remoteBlockIds);

  return m_blockIndex.getBlockIds(startBlockIndex, static_cast<uint32_t>(maxCount));
}

bool CryptoNote::Blockchain::haveBlock(const Crypto::Hash& id) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (m_blockIndex.hasBlock(id))
    return true;

  if (m_alternative_chains.count(id))
    return true;

  return false;
}

size_t CryptoNote::Blockchain::getTotalTransactions() {
  if (!m_indexManager.isReady()) return 0;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_indexManager.transactionMap().size();
}

bool CryptoNote::Blockchain::getTransactionOutputGlobalIndexes(const Crypto::Hash& tx_id, std::vector<uint32_t>& indexs) {
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  auto it = m_indexManager.transactionMap().find(tx_id);
  if (it == m_indexManager.transactionMap().end()) {
    logger(WARNING, YELLOW) << "warning: get_tx_outputs_gindexs failed to find transaction with id = " << tx_id;
    return false;
  }

  const TransactionEntry& tx = transactionByIndex(it->second);
  if (!(tx.m_global_output_indexes.size())) { logger(ERROR, BRIGHT_RED) << "internal error: global indexes for transaction " << tx_id << " is empty"; return false; }
  indexs.resize(tx.m_global_output_indexes.size());
  for (size_t i = 0; i < tx.m_global_output_indexes.size(); ++i) {
    indexs[i] = tx.m_global_output_indexes[i];
  }

  return true;
}

bool CryptoNote::Blockchain::get_out_by_msig_gindex(uint64_t amount, uint64_t gindex, MultisignatureOutput& out) {
  if (!m_indexManager.isReady()) return false;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  auto it = m_indexManager.multisigOutputs().find(amount);
  if (it == m_indexManager.multisigOutputs().end()) {
    return false;
  }

  if (it->second.size() <= gindex) {
    return false;
  }

  auto msigUsage = it->second[gindex];
  auto& targetOut = transactionByIndex(msigUsage.transactionIndex).tx.outputs[msigUsage.outputIndex].target;
  if (targetOut.type() != typeid(MultisignatureOutput)) {
    return false;
  }

  out = boost::get<MultisignatureOutput>(targetOut);
  return true;
}



bool CryptoNote::Blockchain::checkTransactionInputs(const Transaction& tx, uint32_t& max_used_block_height, Crypto::Hash& max_used_block_id, BlockInfo* tail) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  if (tail)
    tail->id = getTailId(tail->height);

  bool res = checkTransactionInputs(tx, &max_used_block_height);
  if (!res) return false;
  if (!(max_used_block_height < m_blocks.size())) { logger(ERROR, BRIGHT_RED) << "internal error: max used block index=" << max_used_block_height << " is not less then blockchain size = " << m_blocks.size(); return false; }
  get_block_hash(m_blocks[max_used_block_height].bl, max_used_block_id);
  return true;
}

bool CryptoNote::Blockchain::haveTransactionKeyImagesAsSpent(const Transaction &tx) {
  for (const auto& in : tx.inputs) {
    if (in.type() == typeid(KeyInput)) {
      if (have_tx_keyimg_as_spent(boost::get<KeyInput>(in).keyImage)) {
        return true;
      }
    } else if (in.type() == typeid(TransactionInputCommitmentSpend)) {
      if (have_tx_keyimg_as_spent(boost::get<TransactionInputCommitmentSpend>(in).keyImage)) {
        return true;
      }
    } else if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
      if (have_tx_keyimg_as_spent(boost::get<TransactionInputCommitmentTransfer>(in).keyImage)) {
        return true;
      }
    } else if (in.type() == typeid(TransactionInputSwapNoteRefund)) {
      if (have_tx_keyimg_as_spent(boost::get<TransactionInputSwapNoteRefund>(in).keyImage)) {
        return true;
      }
    }
  }

  return false;
}

bool CryptoNote::Blockchain::checkTransactionInputs(const Transaction& tx, uint32_t* pmax_used_block_height, uint8_t blockMajorVersion) {
  Crypto::Hash tx_prefix_hash = getObjectHash(*static_cast<const TransactionPrefix*>(&tx));
  return checkTransactionInputs(tx, tx_prefix_hash, pmax_used_block_height, blockMajorVersion);
}

bool CryptoNote::Blockchain::checkTransactionInputs(const Transaction& tx, const Crypto::Hash& tx_prefix_hash, uint32_t* pmax_used_block_height, uint8_t blockMajorVersion) {
  size_t inputIndex = 0;
  if (pmax_used_block_height) {
    *pmax_used_block_height = 0;
  }

  Crypto::Hash transactionHash = getObjectHash(tx);

  // H-1: reject a transaction that spends the same key image in more than one
  // input. Each input below is only tested against *chain* state, so an intra-tx
  // duplicate used to pass validation and then fail the connect-path rollback,
  // which erased earlier inputs by type-blind boost::get and threw an uncaught
  // boost::bad_get -- a remote daemon crash reachable from any P2P peer or
  // mempool submission. checkKeyImagesUnique spans every key-image-carrying type.
  if (!checkKeyImagesUnique(tx)) {
    logger(ERROR, BRIGHT_RED) << "Transaction " << transactionHash
        << " spends the same key image in more than one input";
    return false;
  }

  if (tx.signatures.size() != tx.inputs.size()) {
    logger(ERROR, BRIGHT_RED) << "Transaction " << transactionHash << " has " << tx.signatures.size()
        << " signature sets for " << tx.inputs.size() << " inputs";
    return false;
  }

  for (const auto& txin : tx.inputs) {
    if (txin.type() == typeid(KeyInput)) {

      const KeyInput& in_to_key = boost::get<KeyInput>(txin);
      if (!(!in_to_key.outputIndexes.empty())) { logger(ERROR, BRIGHT_RED) << "empty in_to_key.outputIndexes in transaction with id " << getObjectHash(tx); return false; }

      if (have_tx_keyimg_as_spent(in_to_key.keyImage)) {
        logger(DEBUGGING) <<
          "Key image already spent in blockchain: " << Common::podToHex(in_to_key.keyImage);
        return false;
      }

      if (!check_tx_input(in_to_key, tx_prefix_hash, tx.signatures[inputIndex], pmax_used_block_height)) {
        logger(DEBUGGING, BRIGHT_WHITE) <<
          "Failed to check ring signature for tx " << transactionHash;
        return false;
      }

        if (!isInCheckpointZone(getCurrentBlockchainHeight()))
        {
          if (!check_tx_input(in_to_key, tx_prefix_hash, tx.signatures[inputIndex], pmax_used_block_height))
          {
            logger(INFO, BRIGHT_WHITE) << "Failed to check input in transaction " << transactionHash;
            return false;
          }
        }

        ++inputIndex;
      }
      else if (txin.type() == typeid(MultisignatureInput))
      {
        if (!isInCheckpointZone(getCurrentBlockchainHeight()))
        {
          if (!validateInput(::boost::get<MultisignatureInput>(txin), transactionHash, tx_prefix_hash, tx.signatures[inputIndex]))
          {
            return false;
          }
        }

        ++inputIndex;
      }
      else if (txin.type() == typeid(TransactionInputSwapEscrow))
      {
        if (!validateSwapEscrowInput(::boost::get<TransactionInputSwapEscrow>(txin), transactionHash, tx_prefix_hash, tx.signatures[inputIndex]))
        {
          logger(DEBUGGING, BRIGHT_WHITE) << "Failed to check swap escrow input for tx " << transactionHash;
          return false;
        }

        ++inputIndex;
      }
      else if (txin.type() == typeid(TransactionInputSwapNoteRefund))
      {
        if (!validateSwapNoteRefundInput(::boost::get<TransactionInputSwapNoteRefund>(txin), tx_prefix_hash, tx.signatures[inputIndex], pmax_used_block_height, blockMajorVersion))
        {
          logger(DEBUGGING, BRIGHT_WHITE) << "Failed to check swap note refund input for tx " << transactionHash;
          return false;
        }

        ++inputIndex;
      }
      else if (txin.type() == typeid(TransactionInputCommitmentSpend))
      {
        const TransactionInputCommitmentSpend& cin = boost::get<TransactionInputCommitmentSpend>(txin);

        if (cin.outputIndexes.empty()) {
          logger(ERROR, BRIGHT_RED) << "CommitmentSpend input has empty outputIndexes in tx " << transactionHash;
          return false;
        }

        // Key image double-spend check (reuses m_spent_keys, same as KeyInput)
        if (have_tx_keyimg_as_spent(cin.keyImage)) {
          logger(DEBUGGING) << "CommitmentSpend key image already spent: " << Common::podToHex(cin.keyImage);
          return false;
        }

        if (!isInCheckpointZone(getCurrentBlockchainHeight())) {
          if (!checkCommitmentSpendInput(cin, tx_prefix_hash, tx.signatures[inputIndex], pmax_used_block_height, blockMajorVersion)) {
            logger(INFO, BRIGHT_WHITE) << "CommitmentSpend ring signature check failed in tx " << transactionHash;
            return false;
          }
        }

        ++inputIndex;
      }
      else if (txin.type() == typeid(TransactionInputCommitmentTransfer))
      {
        const TransactionInputCommitmentTransfer& xfer = boost::get<TransactionInputCommitmentTransfer>(txin);

        if (xfer.outputIndexes.empty()) {
          logger(ERROR, BRIGHT_RED) << "CommitmentTransfer input has empty outputIndexes in tx " << transactionHash;
          return false;
        }

        // Key image double-spend check
        if (have_tx_keyimg_as_spent(xfer.keyImage)) {
          logger(DEBUGGING) << "CommitmentTransfer key image already spent: " << Common::podToHex(xfer.keyImage);
          return false;
        }

        if (!isInCheckpointZone(getCurrentBlockchainHeight())) {
          if (!checkCommitmentTransferInput(xfer, tx_prefix_hash, tx.signatures[inputIndex], pmax_used_block_height, blockMajorVersion)) {
            logger(INFO, BRIGHT_WHITE) << "CommitmentTransfer ring signature check failed in tx " << transactionHash;
            return false;
          }
        }

        ++inputIndex;
      }
      else
      {
        logger(INFO, BRIGHT_WHITE) << "Transaction << " << transactionHash << " contains input of unsupported type.";
        return false;
      }
    }

  const uint8_t judgedVersion =
      blockMajorVersion != 0 ? blockMajorVersion : getBlockMajorVersionForHeight(getCurrentBlockchainHeight());
  return ringsMeetMinimum(tx, judgedVersion) && checkLegacySpendCap(tx, SpendTally(), blockMajorVersion);
}

// The outputs a transaction of the block at `height` adds to the ring minimum's count. An off-curve
// key, a timestamp lock (it opens by each node's clock) and a commitment no ring can spend never count.
std::vector<CryptoNote::UsableRingOutput> CryptoNote::Blockchain::usableRingOutputsOf(
    const TransactionPrefix& tx, uint32_t height, uint8_t blockMajorVersion) const {
  std::vector<UsableRingOutput> usable;
  if (tx.unlockTime >= m_currency.maxBlockHeight()) return usable;
  const bool coinbase = !tx.inputs.empty() && boost::get<BaseInput>(&tx.inputs.front()) != nullptr;
  const uint64_t atDepth = height + std::max<uint64_t>(m_currency.minedMoneyUnlockWindow(), 1);
  const uint64_t delta = m_currency.lockedTxAllowedDeltaBlocks();
  const uint64_t unlocked = tx.unlockTime + 1 > delta ? tx.unlockTime + 1 - delta : 0;

  for (const TransactionOutput& output : tx.outputs) {
    SpendIndex index;
    index.amount = output.amount;
    uint64_t from = std::max(atDepth, unlocked);
    if (const KeyOutput* key = boost::get<KeyOutput>(&output.target)) {
      if (!Crypto::check_key(key->key)) continue;
    } else if (isTermKeyOutput(output.target)) {
      const TermKeyOutput commitment = *termKeyOutputOf(output.target);
      if (ringSpendabilityOf(commitment.term, blockMajorVersion, coinbase) != RingSpendability::Live ||
          !Crypto::check_key(commitment.key)) {
        continue;
      }
      index.kind = SpendIndexKind::Commitment;
      index.asset = Currency::classifyCommitmentTermAsset(commitment.term);
      if (isCdOutputTerm(commitment.term)) {
        from = std::max(from, static_cast<uint64_t>(height) + commitment.term);
      }
    } else {
      continue;
    }
    if (from <= std::numeric_limits<uint32_t>::max()) {
      usable.push_back({index, static_cast<uint32_t>(from), from != atDepth});
    }
  }
  return usable;
}

bool CryptoNote::Blockchain::ringsMeetMinimum(const Transaction& tx, uint8_t blockMajorVersion) {
  if (blockMajorVersion < BLOCK_MAJOR_VERSION_11) return true;
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  const size_t minimum = m_currency.minMixin(blockMajorVersion);

  for (const TransactionInput& input : tx.inputs) {
    uint64_t amount = 0;
    const std::vector<uint32_t>* offsets = nullptr;
    std::set<uint64_t> members;
    const KeyInput* keyInput = boost::get<KeyInput>(&input);
    if (keyInput != nullptr) {
      amount = keyInput->amount;
      // Resolved as check_tx_input resolves them, 32-bit wrap included.
      const std::vector<uint32_t> absolute = relative_output_offsets_to_absolute(keyInput->outputIndexes);
      members.insert(absolute.begin(), absolute.end());
    } else if (const auto* spend = boost::get<TransactionInputCommitmentSpend>(&input)) {
      amount = spend->amount;
      offsets = &spend->outputIndexes;
    } else if (const auto* transfer = boost::get<TransactionInputCommitmentTransfer>(&input)) {
      amount = transfer->amount;
      offsets = &transfer->outputIndexes;
    } else {
      continue;
    }
    uint64_t absolute = 0;
    if (offsets != nullptr) {
      for (uint32_t offset : *offsets) {
        absolute += offset;
        members.insert(absolute);
      }
    }
    if (members.size() >= minimum) continue;

    SpendIndex index;
    index.amount = amount;
    if (offsets != nullptr) {
      auto refs = m_indexManager.commitmentOutputs().find(amount);
      if (offsets->empty() || refs == m_indexManager.commitmentOutputs().end() ||
          offsets->front() >= refs->second.size()) {
        return false;
      }
      // One asset per ring: checkCommitmentSpendInput and checkCommitmentTransferInput refuse a mix.
      index.kind = SpendIndexKind::Commitment;
      index.asset = Currency::classifyCommitmentTermAsset(refs->second[offsets->front()].term);
    }
    const uint32_t blockHeight = getCurrentBlockchainHeight();
    const uint64_t usable = blockHeight < parameters::RING_COUNT_LAG_BLOCKS
        ? 0 : m_usableRingOutputs.count(index, blockHeight - parameters::RING_COUNT_LAG_BLOCKS, minimum);
    if (members.size() < usable) {
      logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " has a ring of " << members.size()
                                 << " members where the chain has at least " << usable << " usable outputs";
      return false;
    }
  }
  return true;
}

CryptoNote::Blockchain::RingSpendability CryptoNote::Blockchain::ringSpendabilityOf(
    uint32_t term, uint8_t creatingBlockVersion, bool minedByCoinbase) {
  if (term == parameters::DEPOSIT_TERM_POOL_XFG || term == parameters::DEPOSIT_TERM_POOL_HEAT) {
    return RingSpendability::Never;
  }
  const bool createdBeforeHeatwave = creatingBlockVersion < BLOCK_MAJOR_VERSION_11;
  const bool refusedFromHeatwave =
      term == parameters::DIGM_TERM || minedByCoinbase || (term == parameters::HEAT_TERM && createdBeforeHeatwave);
  if (!refusedFromHeatwave) {
    return RingSpendability::Live;
  }
  return createdBeforeHeatwave ? RingSpendability::RetiredAtHeatwave : RingSpendability::Never;
}

void CryptoNote::Blockchain::addCreatedCommitment(RingSpendability spendability, AssetType asset, uint64_t amount) {
  if (spendability == RingSpendability::Live) {
    m_legacySpendCap.addEligibleCommitment(asset, amount);
  } else if (spendability == RingSpendability::RetiredAtHeatwave) {
    m_legacySpendCap.addRetiredCommitment(asset, amount);
  }
}

void CryptoNote::Blockchain::removeCreatedCommitment(RingSpendability spendability, AssetType asset, uint64_t amount) {
  if (spendability == RingSpendability::Live) {
    m_legacySpendCap.removeEligibleCommitment(asset, amount);
  } else if (spendability == RingSpendability::RetiredAtHeatwave) {
    m_legacySpendCap.removeRetiredCommitment(asset, amount);
  }
}

bool CryptoNote::Blockchain::commitmentSpendIndex(uint64_t amount, const std::vector<uint32_t>& outputIndexes, SpendIndex& index) const {
  auto amountOutputs = m_indexManager.commitmentOutputs().find(amount);
  if (amountOutputs == m_indexManager.commitmentOutputs().end() || outputIndexes.empty() ||
      outputIndexes.front() >= amountOutputs->second.size()) {
    return false;
  }
  index = SpendIndex{SpendIndexKind::Commitment,
                     classifyCommitmentTermAsset(amountOutputs->second[outputIndexes.front()].term), amount};
  return true;
}

uint64_t CryptoNote::Blockchain::ringSpendableOutputs(const SpendIndex& index) const {
  if (index.kind == SpendIndexKind::Commitment) {
    return m_legacySpendCap.eligibleCommitments(index.asset, index.amount);
  }
  auto amountOutputs = m_indexManager.outputs().find(index.amount);
  return amountOutputs == m_indexManager.outputs().end() ? 0 : amountOutputs->second.size();
}

void CryptoNote::Blockchain::tallyLegacySpends(const Transaction& tx, SpendTally& pending) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  for (const auto& input : tx.inputs) {
    SpendIndex index;
    if (input.type() == typeid(KeyInput)) {
      index = SpendIndex{SpendIndexKind::Key, AssetType::XFG, boost::get<KeyInput>(input).amount};
    } else if (input.type() == typeid(TransactionInputCommitmentSpend)) {
      const auto& spend = boost::get<TransactionInputCommitmentSpend>(input);
      if (!commitmentSpendIndex(spend.amount, spend.outputIndexes, index)) {
        continue;
      }
    } else if (input.type() == typeid(TransactionInputCommitmentTransfer)) {
      const auto& transfer = boost::get<TransactionInputCommitmentTransfer>(input);
      if (!commitmentSpendIndex(transfer.amount, transfer.outputIndexes, index)) {
        continue;
      }
    } else {
      continue;
    }
    uint64_t& spends = pending[index];
    spends = spends == UINT64_MAX ? spends : spends + 1;
  }
}

bool CryptoNote::Blockchain::legacySpendFitsBesides(const Transaction& tx, const SpendTally& pending) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return checkLegacySpendCap(tx, pending, nextBlockMajorVersion());
}

bool CryptoNote::Blockchain::checkLegacySpendCap(const Transaction& tx, const SpendTally& pending, uint8_t blockMajorVersion) {
  const uint8_t version = blockMajorVersion != 0 ? blockMajorVersion : nextBlockMajorVersion();
  if (version < LEGACY_SPEND_CAP_MAJOR_VERSION) {
    return true;
  }
  SpendTally spends;
  tallyLegacySpends(tx, spends);
  for (const auto& spend : spends) {
    auto pendingSpends = pending.find(spend.first);
    const uint64_t alreadyPending = pendingSpends == pending.end() ? 0 : pendingSpends->second;
    const uint64_t newSpends = spend.second > UINT64_MAX - alreadyPending ? UINT64_MAX : spend.second + alreadyPending;
    if (!m_legacySpendCap.admits(spend.first, newSpends, ringSpendableOutputs(spend.first))) {
      logger(INFO, BRIGHT_WHITE) << "Transaction " << getObjectHash(tx) << " spends more key images of amount "
                                 << spend.first.amount << " than its ring index holds outputs";
      return false;
    }
  }
  return true;
}

bool CryptoNote::Blockchain::is_tx_spendtime_unlocked(uint64_t unlock_time) {
  if (unlock_time < m_currency.maxBlockHeight()) {
    //interpret as block index
    if (getCurrentBlockchainHeight() - 1 + m_currency.lockedTxAllowedDeltaBlocks() >= unlock_time)
      return true;
    else
      return false;
  } else {
    //interpret as time
    uint64_t current_time = static_cast<uint64_t>(time(NULL));
    if (current_time + m_currency.lockedTxAllowedDeltaSeconds(blockMajorVersion) >= unlock_time)
      return true;
    else
      return false;
  }

  return false;
}

bool CryptoNote::Blockchain::check_tx_input(const KeyInput& txin, const Crypto::Hash& tx_prefix_hash, const std::vector<Crypto::Signature>& sig, uint32_t* pmax_related_block_height) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  struct outputs_visitor {
    std::vector<const Crypto::PublicKey *>& m_results_collector;
    Blockchain& m_bch;
    LoggerRef logger;
    outputs_visitor(std::vector<const Crypto::PublicKey *>& results_collector, Blockchain& bch, ILogger& logger) :m_results_collector(results_collector), m_bch(bch), logger(logger, "outputs_visitor") {
    }

    bool handle_output(const Transaction& tx, const TransactionOutput& out, size_t transactionOutputIndex) {
      //check tx unlock time
      if (!m_bch.is_tx_spendtime_unlocked(tx.unlockTime)) {
        logger(INFO, BRIGHT_WHITE) <<
          "One of outputs for one of inputs have wrong tx.unlockTime = " << tx.unlockTime;
        return false;
      }

      if (out.target.type() != typeid(KeyOutput)) {
        logger(INFO, BRIGHT_WHITE) <<
          "Output has wrong type id, which=" << out.target.which();
        return false;
      }

      m_results_collector.push_back(&boost::get<KeyOutput>(out.target).key);
      return true;
    }
  };

  // additional key_image check, fix discovered by Monero Lab and suggested by "fluffypony" (bitcointalk.org)
  static const Crypto::KeyImage I = { { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
  static const Crypto::KeyImage L = { { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10 } };
  if (!(scalarmultKey(txin.keyImage, L) == I)) {
	 logger(ERROR) << "Transaction uses key image not in the valid domain";
	 return false;
  }

  //check ring signature
  std::vector<const Crypto::PublicKey *> output_keys;
  outputs_visitor vi(output_keys, *this, logger.getLogger());
  if (!scanOutputKeysForIndexes(txin, vi, pmax_related_block_height)) {
    logger(INFO, BRIGHT_YELLOW) <<
      "Failed to get output keys for tx with amount = " << m_currency.formatAmount(txin.amount) <<
      " and count indexes " << txin.outputIndexes.size();
    return false;
  }

  if (txin.outputIndexes.size() != output_keys.size()) {
    logger(INFO, BRIGHT_WHITE) <<
      "Output keys for tx with amount = " << txin.amount << " and count indexes " << txin.outputIndexes.size() << " returned wrong keys count " << output_keys.size();
    return false;
  }

  if (!(sig.size() == output_keys.size())) { logger(ERROR, BRIGHT_RED) << "internal error: tx signatures count=" << sig.size() << " mismatch with outputs keys count for inputs=" << output_keys.size(); return false; }
  if (m_is_in_checkpoint_zone) {
    return true;
  }

  bool check_tx_ring_signature = Crypto::check_ring_signature(tx_prefix_hash, txin.keyImage, output_keys, sig.data());
  if (!check_tx_ring_signature) {
    logger(DEBUGGING) << "Failed to check ring signature for keyImage: " << txin.keyImage;
  }
  return check_tx_ring_signature;
}

// Commitment Spend Ring Signature Validation
// validates TransactionInputCommitmentSpend ring-sig against global
// commitment output index (m_commitmentOutputs) using same algorithm as
// check_tx_input for KeyInput ring sigs.
bool CryptoNote::Blockchain::ringMayHoldDecoy(const CommitmentOutputRef& ref, uint32_t ringTerm,
                                              uint32_t currentHeight) const {
  // A note's ring is drawn from every output of its asset, which is what the ring minimum counts.
  // A CD asks for its own term: an interest claim needs a ring of CDs only.
  const bool otherRing = ringTerm != 0 && (isCdOutputTerm(ringTerm)
      ? ref.term != ringTerm
      : Currency::classifyCommitmentTermAsset(ref.term) != Currency::classifyCommitmentTermAsset(ringTerm));
  if (ref.isSlashed || ref.term == parameters::DEPOSIT_TERM_POOL_XFG || ref.term == parameters::DEPOSIT_TERM_POOL_HEAT ||
      isUnspendableAfterHeatwave(ref) || otherRing) {
    return false;
  }
  if (!isCdOutputTerm(ref.term)) {
    return true;
  }
  const uint32_t maturityHeight = ref.transactionIndex.block + ref.term;
  return maturityHeight >= ref.transactionIndex.block && currentHeight >= maturityHeight;
}

bool CryptoNote::Blockchain::isUnspendableAfterHeatwave(const CommitmentOutputRef& ref) const {
  const bool preHeatwaveBurn = ref.term == parameters::HEAT_TERM &&
      getBlockMajorVersionForHeight(ref.transactionIndex.block) < BLOCK_MAJOR_VERSION_11;
  const bool disabledDigm = ref.term == parameters::DIGM_TERM;
  const bool mintedByCoinbase = ref.transactionIndex.transaction == 0;
  return preHeatwaveBurn || disabledDigm || mintedByCoinbase;
}

bool CryptoNote::Blockchain::isTimeLockedRingMember(const CommitmentOutputRef& ref, uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11 ? isCdOutputTerm(ref.term)
                                                     : ref.term > 0 && ref.term != parameters::HEAT_TERM;
}

bool CryptoNote::Blockchain::checkCommitmentSpendInput(const TransactionInputCommitmentSpend& txin,
                                            const Crypto::Hash& tx_prefix_hash,
                                            const std::vector<Crypto::Signature>& sig,
                                            uint32_t* pmax_related_block_height,
                                            uint8_t blockMajorVersion) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  // Subgroup check: reuse same L*I == I guard as check_tx_input.
  static const Crypto::KeyImage I = { { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
  static const Crypto::KeyImage L = { { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10 } };
  if (!(scalarmultKey(txin.keyImage, L) == I)) {
    logger(ERROR) << "CommitmentSpend key image not in valid Ed25519 domain";
    return false;
  }

  // Resolve global commitment output indices (relative-encoded, same as KeyInput).
  auto it = m_indexManager.commitmentOutputs().find(txin.amount);
  if (it == m_indexManager.commitmentOutputs().end()) {
    logger(INFO) << "CommitmentSpend: no commitment outputs exist for amount " << txin.amount;
    return false;
  }
  const auto& amountRefs = it->second;

  // Decode absolute indices from relative offsets.
  std::vector<uint64_t> absoluteIndexes;
  absoluteIndexes.reserve(txin.outputIndexes.size());
  uint64_t absoluteIndex = 0;
  for (uint32_t relIdx : txin.outputIndexes) {
    absoluteIndex += relIdx;
    absoluteIndexes.push_back(absoluteIndex);
  }

  // Collect commitKey pointers for ring signature verification.
  // Ring members are selected by amount only — term matching NOT required.
  // The key image (nullifier) prevents double-spend regardless of term mixing.
  std::vector<const Crypto::PublicKey*> ringKeys;
  ringKeys.reserve(absoluteIndexes.size());
  bool hasNonForever = false;
  bool ringHasNonCdMember = false;
  uint32_t currentHeight = getCurrentBlockchainHeight();
  // Track youngest (highest creation height) ring member for interest cap.
  // Using the youngest member prevents gaming the system by including old
  // high-rate deposits: the real spend can only be as young as the youngest
  // ring member, so interest must be bounded by that member's epoch rate.
  uint32_t youngestRingMemberHeight = 0;
  uint32_t youngestRingMemberTerm = 0;
  bool youngestRingMemberRolled = false;
  bool youngestTermInitialized = false;
  // Rule set for the block THIS transaction belongs to.
  //
  // blockMajorVersion is supplied by the block-validation path, which knows the
  // block being validated. It used to be derived here as
  // getBlockMajorVersionForHeight(currentHeight + 1), which was off by one:
  // currentHeight is m_blocks.size(), and during a block's own validation that is
  // the height of the block being validated, so +1 applied the NEXT height's rules
  // to it. At the v11 fork height the tightened v11 caps (finite-CD ring,
  // CD-activation gate, fee-pool cap) therefore applied to a block that its own
  // height still versions as v10 -- conservative for value, but a fork at that
  // height, and it disagreed with settlement, which gates bonusByInput on
  // block.bl.majorVersion.
  //
  // Paths with no block in hand (mempool, block template) pass 0 and fall back to
  // the height-derived version, which is correct there because they are judging a
  // transaction against the chain tip rather than against a specific block.
  uint8_t validatingBlockVersion = blockMajorVersion;
  if (validatingBlockVersion == 0) {
    // Mempool / block-template: the block a tx would land in is the NEXT one, at
    // height m_blocks.size(). This must match checkTransactionSettlement, which
    // resolves the same block's version as getBlockMajorVersionForHeight(
    // m_blocks.size()) with NO +1. Using +1 here made the mempool internally
    // inconsistent at an upgrade height -- lax settlement, strict input caps.
    validatingBlockVersion = getBlockMajorVersionForHeight(currentHeight);
  }
  for (uint64_t absIdx : absoluteIndexes) {
    if (absIdx >= amountRefs.size()) {
      logger(INFO) << "CommitmentSpend: global index " << absIdx << " out of range (" << amountRefs.size() << " commitment outputs at this amount)";
      return false;
    }
    const CommitmentOutputRef& ref = amountRefs[absIdx];
    ringKeys.push_back(&ref.commitKey);

    // One asset per ring: classifyInputAsset values the input by member 0.
    if (Currency::classifyCommitmentTermAsset(ref.term) !=
        Currency::classifyCommitmentTermAsset(amountRefs[absoluteIndexes[0]].term)) {
      logger(INFO) << "CommitmentSpend: ring mixes asset classes at index " << absIdx;
      return false;
    }

    if (validatingBlockVersion >= BLOCK_MAJOR_VERSION_11 && isUnspendableAfterHeatwave(ref)) {
      logger(INFO) << "CommitmentSpend: ring member at index " << absIdx << " is a pre-v11 burn, a DIGM output or minted by a coinbase";
      return false;
    }

    const bool finiteCd = isCdOutputTerm(ref.term);
    if (!finiteCd) {
      ringHasNonCdMember = true;
    }

    // Track youngest (most recent) ring member for interest bounds check
    uint32_t memberHeight = ref.transactionIndex.block;
    if (memberHeight > youngestRingMemberHeight) {
      youngestRingMemberHeight = memberHeight;
      youngestRingMemberTerm = 0;
      youngestRingMemberRolled = false;
      youngestTermInitialized = false;
    }

    if (ref.term != CryptoNote::parameters::HEAT_TERM) {
      hasNonForever = true;

      // Auto-roll is disabled until v13; maturity and interest use term only.
      bool rolled = false;
#if 0 // TODO(v13): auto-roll
      rolled = (ref.term > 0) ? m_commitmentIndex.isAutoRolled(
          memberHeight, txin.amount, ref.term) : false;
#endif

      if (memberHeight == youngestRingMemberHeight && finiteCd) {
        // Ring order is attacker-controlled. For equal-height members use the
        // shortest term, which is the least generous interest entitlement.
        if (!youngestTermInitialized || ref.term < youngestRingMemberTerm) {
          youngestRingMemberTerm = ref.term;
          youngestRingMemberRolled = rolled;
          youngestTermInitialized = true;
        }
      }

      // Time-locked ring members must be mature — prevents early withdrawal.
      // Auto-rolled CDs have doubled maturity (one-time extension at first roll).
      if (isTimeLockedRingMember(ref, validatingBlockVersion)) {
        uint32_t maturityHeight = rolled
            ? memberHeight + 2 * ref.term
            : memberHeight + ref.term;
        // Overflow guard, plus maturity.
        //
        // `currentHeight < maturityHeight` (not <=): during block validation
        // currentHeight is m_blocks.size(), the height of the block being validated,
        // so a deposit maturing AT this height is spendable in it. Consistent with
        // calculateCdInterest being called with the same currentHeight below.
        if (maturityHeight < memberHeight || currentHeight < maturityHeight) {
          logger(INFO) << "CommitmentSpend: ring member at index " << absIdx
                       << " is an immature deposit (matures at block "
                       << maturityHeight << ", current " << currentHeight
                       << (rolled ? ", auto-rolled" : "") << ")";
          return false;
        }
      }
    }

    // Slashed commitment guard: reject rings containing any slashed output.
    if (ref.isSlashed) {
      logger(INFO) << "CommitmentSpend: ring member at index " << absIdx
                   << " is slashed — tx rejected";
      return false;
    }

    // Pool-term unspendability guard: pool-owned outputs cannot be spent
    if (ref.term == parameters::DEPOSIT_TERM_POOL_XFG ||
        ref.term == parameters::DEPOSIT_TERM_POOL_HEAT) {
      logger(INFO) << "CommitmentSpend: ring member at index " << absIdx
                   << " is pool-owned (term 0x" << std::hex << ref.term
                   << std::dec << ") — tx rejected";
      return false;
    }

    // Track max referenced block height.
    if (pmax_related_block_height) {
      uint32_t blockHeight = ref.transactionIndex.block;
      if (*pmax_related_block_height < blockHeight) {
        *pmax_related_block_height = blockHeight;
      }
    }
  }

  // Before v11 every HEAT_TERM output is a burn. From v11, members created
  // before v11 are refused above, so an all-HEAT_TERM ring holds only HEAT.
  if (!hasNonForever && validatingBlockVersion < BLOCK_MAJOR_VERSION_11) {
    logger(INFO) << "CommitmentSpend: all ring members are burned outputs — no valid real spend possible";
    return false;
  }

  if (ringKeys.size() != sig.size()) {
    logger(ERROR) << "CommitmentSpend: ring size " << ringKeys.size() << " != sig count " << sig.size();
    return false;
  }

  bool valid = Crypto::check_ring_signature(tx_prefix_hash, txin.keyImage, ringKeys, sig.data());
  if (!valid) {
    logger(DEBUGGING) << "CommitmentSpend ring signature check failed for keyImage: " << Common::podToHex(txin.keyImage);
    return false;
  }

  // Declare-and-verify: claimedInterest is capped by the YOUNGEST ring member's
  // accrual (minimum across the ring, loyalty-bonus-aware). Older decoys cannot
  // inflate the claim. Additionally capped by the fee pool.
  if (txin.claimedInterest > 0) {
    // The real spend cannot be identified from a ring signature. Requiring
    // every ring member to be a finite CD prevents a non-CD output from using
    // a CD decoy's accrual as an interest entitlement.
    //
    // Deliberately NOT version-gated. `claimedInterest` is a v11+ field: no HEAT CD
    // existed before then, so no pre-v11 block can carry a positive claim and this
    // branch is unreachable for one. Gating it would therefore be a no-op for
    // replay safety while adding a second version boundary to keep in sync.
    if (ringHasNonCdMember) {
      logger(INFO) << "CommitmentSpend: positive interest claim requires a finite-CD ring";
      return false;
    }
    // Legacy XFG deposits (created before V12) are withdraw-only in the new
    // system: no HEAT-denominated interest accrues on XFG principal. If the
    // youngest ring member predates V12, the real spend could be a legacy
    // deposit, so no interest may be claimed. Applies only to v11+ blocks —
    // pre-v11 blocks re-validate under their original rules (resync safety).
    // No HEAT CD can exist below cdActivationHeight, so a ring whose youngest
    // member is older than that may be a legacy deposit: withdraw-only.
    uint32_t cdStartHeight = m_currency.cdActivationHeight();
    if (validatingBlockVersion >= BLOCK_MAJOR_VERSION_11 &&
        youngestRingMemberHeight < cdStartHeight) {
      logger(INFO) << "CommitmentSpend: interest claim on a pre-CD deposit (youngest ring member at height "
                   << youngestRingMemberHeight << " < CD activation " << cdStartHeight << ") rejected";
      return false;
    }
    // Pre-v12 blocks keep the ORIGINAL max-across-ring cap (resync safety —
    // the tightened cap must not re-reject historical claims).
    uint64_t maxInterest = 0;
    uint64_t maxBase = 0;  // v11+: pool-backed base portion
    if (validatingBlockVersion >= BLOCK_MAJOR_VERSION_11) {
      // v11+: base interest and BV-backed bonus are validated separately.
      // Base accrues from the CD yield pool (no loyalty multiplier — the
      // bonus moved to the Bonus Vault); the bonus is the pro-rata share of
      // realized BV inflows, capped by the vault balance.
      if (youngestRingMemberTerm > 0 && currentHeight > youngestRingMemberHeight) {
        maxBase = m_currency.calculateCdInterest(
            txin.amount, youngestRingMemberHeight, currentHeight,
            m_commitmentIndex, youngestRingMemberTerm,
            youngestRingMemberRolled);
        uint64_t maxBonus = m_currency.calculateCdBonus(
            txin.amount, youngestRingMemberHeight, currentHeight,
            m_commitmentIndex, youngestRingMemberTerm);
        // Effective BV backing = min(counter, vault UTXOs). Pre-V11 counter
        // entries were never minted as UTXOs, so the vault partition is the
        // binding constraint at (and shortly after) V11 activation.
        uint64_t bvBacking = std::min(m_bonusVaultBalance,
            m_vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT));
        if (maxBonus > bvBacking) {
          maxBonus = bvBacking;
        }
        maxInterest = (maxBase > UINT64_MAX - maxBonus)
            ? UINT64_MAX : (maxBase + maxBonus);
      } else {
        maxInterest = 0;
      }
    } else {
      // Legacy cap: bonus-aware maximum across all ring members.
      maxInterest = 0;
      for (const auto& absIdx2 : absoluteIndexes) {
        const CommitmentOutputRef& ref2 = amountRefs[absIdx2];
        if (ref2.term == CryptoNote::parameters::HEAT_TERM) continue;
        bool rolled2 = false;
        if (ref2.term > 0 && currentHeight > ref2.transactionIndex.block) {
          uint64_t memberMax = m_currency.calculateCdInterest(
              txin.amount, ref2.transactionIndex.block, currentHeight,
              m_commitmentIndex, ref2.term, rolled2);
          if (memberMax > maxInterest) maxInterest = memberMax;
        }
      }
      if (maxInterest == 0) {
        maxInterest = m_currency.calculateCdInterest(
            txin.amount, youngestRingMemberHeight, currentHeight, m_commitmentIndex,
            0, false);
      }
    }
    // Fee pool cap. Pre-v11: the whole claim is pool-backed. v11+: only the
    // base portion (maxBase) is pool-backed — the bonus portion is already
    // BV-capped inside maxBonus — so the pool cap applies to the derived
    // base claim. The block-level F-001 loop additionally aggregates bonus
    // claims against the BV balance.
    if (validatingBlockVersion >= BLOCK_MAJOR_VERSION_11) {
      uint64_t baseClaimed = (txin.claimedInterest <= maxBase)
          ? txin.claimedInterest : maxBase;
      if (baseClaimed > m_feePoolBalance) {
        logger(INFO) << "CommitmentSpend: base claim " << baseClaimed
                     << " exceeds fee pool " << m_feePoolBalance;
        return false;
      }
      if (txin.claimedInterest > maxInterest) {
        logger(INFO) << "CommitmentSpend: claimedInterest " << txin.claimedInterest
                     << " exceeds max " << maxInterest
                     << " (youngest ring member at height " << youngestRingMemberHeight << ")";
        return false;
      }
    } else {
      if (maxInterest > m_feePoolBalance) {
        maxInterest = m_feePoolBalance;
      }
      if (txin.claimedInterest > maxInterest) {
        logger(INFO) << "CommitmentSpend: claimedInterest " << txin.claimedInterest
                     << " exceeds max " << maxInterest
                     << " (youngest ring member at height " << youngestRingMemberHeight << ")";
        return false;
      }
    }
  }

  return true;
}

bool CryptoNote::Blockchain::checkCommitmentTransferInput(
    const TransactionInputCommitmentTransfer& txin,
    const Crypto::Hash& tx_prefix_hash,
    const std::vector<Crypto::Signature>& sig,
    uint32_t* pmax_related_block_height,
    uint8_t blockMajorVersion) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  // Subgroup check (same as CommitmentSpend)
  static const Crypto::KeyImage I = { { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
  static const Crypto::KeyImage L = { { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10 } };
  if (!(scalarmultKey(txin.keyImage, L) == I)) {
    logger(ERROR) << "CommitmentTransfer key image not in valid Ed25519 domain";
    return false;
  }

  // newTerm must be within the valid protocol range [1..5].
  // An unchecked upper bound would allow newTerm=255, creating a deposit
  // that never matures and permanently locks funds.
  if (txin.newTerm < 1 || txin.newTerm > 5) {
    logger(WARNING) << "Invalid newTerm " << txin.newTerm << " in CommitmentTransfer";
    return false;
  }

  // newTerm must also meet protocol minimum for remaining term
  if (txin.newTerm < CryptoNote::parameters::CD_TRANSFER_MIN_REMAINING_TERM) {
    logger(ERROR) << "CommitmentTransfer newTerm " << txin.newTerm
                  << " below minimum " << CryptoNote::parameters::CD_TRANSFER_MIN_REMAINING_TERM;
    return false;
  }

  // Resolve commitment outputs for this amount
  auto it = m_indexManager.commitmentOutputs().find(txin.amount);
  if (it == m_indexManager.commitmentOutputs().end()) {
    logger(INFO) << "CommitmentTransfer: no commitment outputs for amount " << txin.amount;
    return false;
  }
  const auto& amountRefs = it->second;

  // Decode absolute indices from relative offsets
  std::vector<uint64_t> absoluteIndexes;
  absoluteIndexes.reserve(txin.outputIndexes.size());
  uint64_t absoluteIndex = 0;
  for (uint32_t relIdx : txin.outputIndexes) {
    absoluteIndex += relIdx;
    absoluteIndexes.push_back(absoluteIndex);
  }

  // Maturity IS required. The previous "transfers allowed anytime" rule was a
  // lock bypass: nothing constrains the outputs of a transaction carrying a
  // CommitmentTransfer input — the input is valued at its full amount
  // (Currency::getTransactionInputAmount), its key image is marked spent, and
  // the outputs may be ordinary KeyOutputs. txin.newTerm is range-checked but
  // never bound to any output, so it re-locks nothing. A hand-crafted transfer
  // therefore converted an immature CD directly into spendable coins, ahead of
  // its term, with no version gate. Mirrors the CommitmentSpend check.
  std::vector<const Crypto::PublicKey*> ringKeys;
  ringKeys.reserve(absoluteIndexes.size());
  bool hasNonForever = false;
  uint32_t currentHeight = getCurrentBlockchainHeight();
  const uint8_t transferBlockVersion =
      blockMajorVersion != 0 ? blockMajorVersion : getBlockMajorVersionForHeight(currentHeight);
  for (uint64_t absIdx : absoluteIndexes) {
    if (absIdx >= amountRefs.size()) {
      logger(INFO) << "CommitmentTransfer: global index " << absIdx << " out of range";
      return false;
    }
    const CommitmentOutputRef& ref = amountRefs[absIdx];
    ringKeys.push_back(&ref.commitKey);

    // One asset per ring: classifyInputAsset values the input by member 0.
    if (Currency::classifyCommitmentTermAsset(ref.term) !=
        Currency::classifyCommitmentTermAsset(amountRefs[absoluteIndexes[0]].term)) {
      logger(INFO) << "CommitmentTransfer: ring mixes asset classes at index " << absIdx;
      return false;
    }

    if (transferBlockVersion >= BLOCK_MAJOR_VERSION_11 && isUnspendableAfterHeatwave(ref)) {
      logger(INFO) << "CommitmentTransfer: ring member at index " << absIdx << " is a pre-v11 burn, a DIGM output or minted by a coinbase";
      return false;
    }

    if (ref.term != CryptoNote::parameters::HEAT_TERM) {
      hasNonForever = true;
      if (isTimeLockedRingMember(ref, transferBlockVersion)) {
        uint32_t memberHeight = ref.transactionIndex.block;
        uint32_t maturityHeight = memberHeight + ref.term;
        if (maturityHeight < memberHeight || currentHeight < maturityHeight) {
          logger(INFO) << "CommitmentTransfer: ring member at index " << absIdx
                       << " is an immature deposit (matures at block "
                       << maturityHeight << ", current " << currentHeight << ")";
          return false;
        }
      }
    }

    // Reject slashed outputs
    if (ref.isSlashed) {
      logger(INFO) << "CommitmentTransfer: ring member at index " << absIdx << " is slashed — rejected";
      return false;
    }

    // Pool-term unspendability guard: pool-owned outputs cannot be spent
    if (ref.term == parameters::DEPOSIT_TERM_POOL_XFG ||
        ref.term == parameters::DEPOSIT_TERM_POOL_HEAT) {
      logger(INFO) << "CommitmentTransfer: ring member at index " << absIdx
                   << " is pool-owned (term 0x" << std::hex << ref.term
                   << std::dec << ") — rejected";
      return false;
    }

    if (pmax_related_block_height) {
      uint32_t blockHeight = ref.transactionIndex.block;
      if (*pmax_related_block_height < blockHeight) {
        *pmax_related_block_height = blockHeight;
      }
    }
  }

  if (!hasNonForever && transferBlockVersion < BLOCK_MAJOR_VERSION_11) {
    logger(INFO) << "CommitmentTransfer: all ring members are burned outputs — no valid transfer possible";
    return false;
  }

  if (ringKeys.size() != sig.size()) {
    logger(ERROR) << "CommitmentTransfer: ring size " << ringKeys.size() << " != sig count " << sig.size();
    return false;
  }

  bool valid = Crypto::check_ring_signature(tx_prefix_hash, txin.keyImage, ringKeys, sig.data());
  if (!valid) {
    logger(DEBUGGING) << "CommitmentTransfer ring signature check failed for keyImage: " << Common::podToHex(txin.keyImage);
  }
  return valid;
}

uint64_t CryptoNote::Blockchain::get_adjusted_time() {
  //TODO: add collecting median time
  return time(NULL);
}

void CryptoNote::Blockchain::mintVaultChangeUtxo(const VaultUtxoSet::SpendResult& spendResult,
                                                 VaultPartition partition, AssetType asset,
                                                 uint32_t height, const Crypto::Hash& txHash) {
  if (spendResult.changeAmount == 0) return;
  uint64_t changeIdx = (uint64_t(height) << 32) | (++m_vaultUtxoCounter);
  m_vault.addUtxo(changeIdx, spendResult.changeAmount, asset, partition,
                  txHash);
  logger(DEBUGGING) << "Vault change: +" << spendResult.changeAmount
                    << (asset == AssetType::HEAT ? " HEAT" : " XFG") << " → "
                    << vaultPartitionName(partition)
                    << " (surplus of spent UTXO " << spendResult.changeSourceIndex << ")";
}

bool CryptoNote::Blockchain::check_tx_outputs(const Transaction& tx, uint32_t height, uint8_t blockMajorVersion,
                                              std::optional<bool>* keysArePrimeOrder) const {
  // Resolve the rule set ONCE from the consensus authority when the caller did not
  // supply the block's own version. getBlockMajorVersionForHeight uses `height >`;
  // the old inline `height >= upgradeHeight(V11)` disagreed with it at exactly the
  // activation height.
  const uint8_t majorVersion = blockMajorVersion != 0
      ? blockMajorVersion
      : getBlockMajorVersionForHeight(height);
  if (majorVersion >= BLOCK_MAJOR_VERSION_11 && !keyOutputsAreDistinct(tx)) {
    logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " pays two outputs to one key";
    return false;
  }
  if (!outputKeysAreValid(tx, majorVersion, keysArePrimeOrder)) {
    logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " has an output key outside the prime-order subgroup";
    return false;
  }
  if (!transactionRetiredTypesAllowedAt(tx, majorVersion)) {
    logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " carries a retired input or output type that block version "
                               << static_cast<int>(majorVersion) << " refuses";
    return false;
  }
  if (!transactionOutputsAllowedAt(tx, majorVersion)) {
    logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " carries an output type or scheme that block version "
                               << static_cast<int>(majorVersion) << " refuses";
    return false;
  }
  for (TransactionOutput out : tx.outputs) {
    if (isTermKeyOutput(out.target)) {
      // v11+: commitment-output terms must be one of the recognized classes —
      // a CD term within [min, max], HEAT_TERM (a HEAT note), or a
      // protocol marker (LP / pool reserves / DIGM / swap receive / transfer).
      // Arbitrary terms are rejected so asset classification and lock
      // accounting cannot be spoofed.
      const TermKeyOutput commitment = *termKeyOutputOf(out.target);
      // majorVersion, not `height >= upgradeHeight(V11)`: the consensus authority
      // getBlockMajorVersionForHeight uses `height >`, so at exactly the activation
      // height the height comparison applied v11 rules to a block that checkBlockVersion
      // versions as v10 and that settlement treats as v10.
      if (majorVersion >= BLOCK_MAJOR_VERSION_11) {
        const uint32_t term = commitment.term;
        bool validTerm =
            (term == CryptoNote::parameters::HEAT_TERM) ||
            (term == CryptoNote::parameters::DIGM_TERM) ||
            (term == CryptoNote::parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG) ||
            (term == CryptoNote::parameters::DEPOSIT_TERM_LP) ||
            (term == CryptoNote::parameters::DEPOSIT_TERM_POOL_XFG) ||
            (term == CryptoNote::parameters::DEPOSIT_TERM_POOL_HEAT) ||
            (term >= m_currency.depositMinTerm() && term <= m_currency.depositMaxTerm());
        // NOTE: terms 1..5 were previously whitelisted here as "CD transfer/rollover
        // terms". That was a unit confusion — those are CommitmentTransfer newTerm
        // codes, whereas `term` on a commitment OUTPUT is a block count. Admitting
        // them created commitments that matured one block after creation yet were
        // indexed as CD-locked. No path builds a TransactionInputCommitmentTransfer
        // (the addInput overload has no callers), so nothing legitimate needed them.
        if (!validTerm) {
          logger(INFO, BRIGHT_WHITE) << getObjectHash(tx)
              << " commitment output has invalid term: " << term;
          return false;
        }
        // HEAT CDs open at their own activation height, after HEAT and Hearth
        // have run on their own.
        //
        // Gated on majorVersion, not `height < cdActivationHeight()`. cdActivationHeight()
        // is UPGRADE_HEIGHT_V12, and getBlockMajorVersionForHeight treats an upgrade
        // height as still on the OLD version (`height >`), so comparing heights
        // admitted CD deposits one block before consensus versions the chain as v12.
        if (term >= m_currency.depositMinTerm() && term <= m_currency.depositMaxTerm() &&
            majorVersion < BLOCK_MAJOR_VERSION_12) {
          logger(INFO, BRIGHT_WHITE) << getObjectHash(tx)
              << " CD deposit rejected: CDs activate at height " << m_currency.cdActivationHeight();
          return false;
        }
        // v11+ deposit gate: no new finite-term HEAT CDs while the CD yield
        // pool has no backing (fee pool empty). Guarantees claims are payable
        // at deposit time and gives the pool a head start of fee revenue
        // before the first CD exists — the empty-pool claim scenario cannot
        // arise at cold start. Fee-pool state is pre-block here, so validation
        // is deterministic across nodes.
        if (term >= m_currency.depositMinTerm() && term <= m_currency.depositMaxTerm() &&
            m_feePoolBalance == 0) {
          logger(INFO, BRIGHT_WHITE) << getObjectHash(tx)
              << " CD deposit rejected (v11 gate): CD yield pool has no backing yet — "
              << "wait for epoch fee revenue to replenish it";
          return false;
        }
      }
    }
    if (out.target.type() == typeid(MultisignatureOutput)) {
      if (!CryptoNote::multisigOutputsAllowed(majorVersion)) {
        logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " multisignature outputs are refused from v11";
        return false;
      }
      if (tx.version < CryptoNote::TRANSACTION_VERSION_2) {
        logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " contains multisignature output but have version " << tx.version;
        return false;
      } else {
        const auto& multisignatureOutput = ::boost::get<MultisignatureOutput>(out.target);
        if (multisignatureOutput.term != 0 && height >= 821000) {
          // Allow HEAT_TERM for burn deposits (HEAT)
          if (multisignatureOutput.term != CryptoNote::parameters::HEAT_TERM &&
              (multisignatureOutput.term < m_currency.depositMinTerm() || multisignatureOutput.term > m_currency.depositMaxTerm())) {
            logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " multisignature output has invalid term: " << multisignatureOutput.term;
            return false;
          } else if (out.amount < m_currency.depositMinAmount()) {
            logger(INFO, BRIGHT_WHITE) << getObjectHash(tx) << " multisignature output is a deposit output, but it has too small amount: " << out.amount;
            return false;
          }
        }
      }
    }
  }

  return true;
}


bool CryptoNote::Blockchain::check_block_timestamp_main(const Block& b) {
   if (b.timestamp > get_adjusted_time() + m_currency.blockFutureTimeLimit(b.majorVersion)) {
	   logger(INFO, BRIGHT_WHITE) <<
      "Timestamp of block with id: " << get_block_hash(b) << ", " << b.timestamp << ", bigger than adjusted time + 8 min.";
    return false;
  }

  std::vector<uint64_t> timestamps;
 size_t offset = m_blocks.size() <= m_currency.timestampCheckWindow(b.majorVersion) ? 0 : m_blocks.size() - m_currency.timestampCheckWindow(b.majorVersion);  for (; offset != m_blocks.size(); ++offset) {
    timestamps.push_back(m_blocks[offset].bl.timestamp);
  }

  return check_block_timestamp(std::move(timestamps), b);
}

//------------------------------------------------------------------
// This function takes the timestamps from the most recent <n> blocks,
// where n = BLOCKCHAIN_TIMESTAMP_CHECK_WINDOW. If there are not that many
// blocks in the blockchain, the timestap is assumed to be valid. If there
// are, this function returns:
//   true if the block's timestamp is not less than the median timestamp
//       of the selected blocks
//   false otherwise
bool CryptoNote::Blockchain::check_block_timestamp(std::vector<uint64_t> timestamps, const Block& b) {
    if (timestamps.size() < m_currency.timestampCheckWindow(b.majorVersion)) {
	return true;
  }

  uint64_t median_ts = Common::medianValue(timestamps);

  if (b.timestamp < median_ts) {
    logger(INFO, BRIGHT_WHITE) <<
      "Timestamp of block with id: " << get_block_hash(b) << ", " << b.timestamp <<
      ", less than median of last " << m_currency.timestampCheckWindow(b.majorVersion) << " blocks, " << median_ts;
	  return false;
  }

  return true;
}

bool CryptoNote::Blockchain::checkBlockVersion(const Block& b, const Crypto::Hash& blockHash) {
  uint32_t height = get_block_height(b);
  const uint8_t expectedBlockVersion = getBlockMajorVersionForHeight(height);
  if (b.majorVersion != expectedBlockVersion) {
    logger(TRACE) << "Block " << blockHash << " has wrong major version: " << static_cast<int>(b.majorVersion) <<
      ", at height " << height << " expected version is " << static_cast<int>(expectedBlockVersion);
    return false;
  }

  if (b.majorVersion == BLOCK_MAJOR_VERSION_2 && b.parentBlock.majorVersion > BLOCK_MAJOR_VERSION_1) {
    logger(ERROR, BRIGHT_RED) << "Parent block of block " << blockHash << " has wrong major version: " << static_cast<int>(b.parentBlock.majorVersion) <<
      ", at height " << height << " expected version is " << static_cast<int>(BLOCK_MAJOR_VERSION_1);
    return false;
  }

  return true;
}

bool CryptoNote::Blockchain::checkParentBlockSize(const Block& b, const Crypto::Hash& blockHash) {
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_2) {
    auto serializer = makeParentBlockSerializer(b, false, false);
    size_t parentBlockSize;
    if (!getObjectBinarySize(serializer, parentBlockSize)) {
      logger(ERROR, BRIGHT_RED) <<
        "Block " << blockHash << ": failed to determine parent block size";
      return false;
    }

    if (parentBlockSize > 2 * 1024) {
      logger(INFO, BRIGHT_WHITE) <<
        "Block " << blockHash << " contains too big parent block: " << parentBlockSize <<
        " bytes, expected no more than " << 2 * 1024 << " bytes";
      return false;
    }
  }

  return true;
}

bool CryptoNote::Blockchain::checkCumulativeBlockSize(const Crypto::Hash& blockId, size_t cumulativeBlockSize, uint64_t height) {
  size_t maxBlockCumulativeSize = m_currency.maxBlockCumulativeSize(height);
  if (cumulativeBlockSize > maxBlockCumulativeSize) {
    logger(INFO, BRIGHT_WHITE) <<
      "Block " << blockId << " is too big: " << cumulativeBlockSize << " bytes, " <<
      "expected no more than " << maxBlockCumulativeSize << " bytes";
    return false;
  }

  return true;
}

// Returns true, if cumulativeSize is calculated precisely, else returns false.
bool CryptoNote::Blockchain::getBlockCumulativeSize(const Block& block, size_t& cumulativeSize) {
  std::vector<Transaction> blockTxs;
  std::vector<Crypto::Hash> missedTxs;
  getTransactions(block.transactionHashes, blockTxs, missedTxs, true);

  cumulativeSize = getObjectBinarySize(block.baseTransaction);
  for (const Transaction& tx : blockTxs) {
    cumulativeSize += getObjectBinarySize(tx);
  }

  return missedTxs.empty();
}

// Precondition: m_blockchain_lock is locked.
bool CryptoNote::Blockchain::update_next_comulative_size_limit() {
  uint8_t nextBlockMajorVersion = getBlockMajorVersionForHeight(static_cast<uint32_t>(m_blocks.size()));
  size_t nextBlockGrantedFullRewardZone = m_currency.blockGrantedFullRewardZoneByBlockVersion(nextBlockMajorVersion);

  std::vector<size_t> sz;
  get_last_n_blocks_sizes(sz, m_currency.rewardBlocksWindow());

  uint64_t median = Common::medianValue(sz);
  if (median <= nextBlockGrantedFullRewardZone) {
    median = nextBlockGrantedFullRewardZone;
  }

  m_current_block_cumul_sz_limit = median * 2;
  return true;
}

bool CryptoNote::Blockchain::addNewBlock(const Block& bl_, block_verification_context& bvc) {
  //copy block here to let modify block.target
  Block bl = bl_;
  Crypto::Hash id;
  if (!get_block_hash(bl, id)) {
    logger(ERROR, BRIGHT_RED) <<
      "Failed to get block hash, possible block has invalid format";
    bvc.m_verification_failed = true;
    return false;
  }

  bool add_result;

  { //to avoid deadlock lets lock tx_pool for whole add/reorganize process
    std::lock_guard<decltype(m_tx_pool)> poolLock(m_tx_pool);
    std::lock_guard<decltype(m_blockchain_lock)> bcLock(m_blockchain_lock);

    if (haveBlock(id)) {
      logger(TRACE) << "block with id = " << id << " already exists";
      bvc.m_already_exists = true;
      return false;
    }

  	uint32_t height = m_blocks.size();

      //check that block refers to chain tail
      if (!(bl.previousBlockHash == getTailId()))
      {
        //chain switching or wrong block
        bvc.m_added_to_main_chain = false;
        add_result = handle_alternative_block(bl, id, bvc);
      }
      else
      {
        // `height` here is m_blocks.size() BEFORE the push — i.e. the index the
        // new block will occupy after pushBlock returns successfully. This is
        // what the checkpoint comparator expects: m_points[N] holds the hash of
        // m_blocks[N]. Passing ++height was an off-by-one that caused
        // check_block(N+1, hash_of_block_N) at every checkpoint height,
        // surfacing whenever a checkpoint exists at exactly N+1.
        add_result = pushBlock(bl, id, bvc, height);
        if (add_result)
        {
          sendMessage(BlockchainMessage(NewBlockMessage(id)));

          /** Save the blockchain every 720 blocks if the option is enabled*/
          if (m_blockchainAutosaveEnabled) {
            if (m_blocks.size() % 720 == 0)
            {
              storeCache();
            }
          }

        }
      }
    }

  if (add_result && bvc.m_added_to_main_chain) {
    m_observerManager.notify(&IBlockchainStorageObserver::blockchainUpdated);
  }

  return add_result;
}

const CryptoNote::Blockchain::TransactionEntry& CryptoNote::Blockchain::transactionByIndex(TxIndex index) {
  if (index.block >= m_blocks.size()) {
    throw std::out_of_range("transactionByIndex: block index " + std::to_string(index.block) + " out of range (size " + std::to_string(m_blocks.size()) + ")");
  }
  if (index.transaction >= m_blocks[index.block].transactions.size()) {
    throw std::out_of_range("transactionByIndex: transaction index " + std::to_string(index.transaction) + " out of range for block " + std::to_string(index.block));
  }
  return m_blocks[index.block].transactions[index.transaction];
}

bool CryptoNote::Blockchain::pushBlock(const Block &blockData, const Crypto::Hash &id, block_verification_context &bvc, uint32_t height) {
  std::vector<Transaction> transactions;
  if (!loadTransactions(blockData, transactions, height)) {
    bvc.m_verification_failed = true;
    return false;
  }

  if (!pushBlock(blockData, transactions, id, bvc, height)) {
    saveTransactions(transactions, height, blockData.majorVersion);
    return false;
  }

  return true;
}

bool CryptoNote::Blockchain::pushBlock(const Block &blockData, const std::vector<Transaction> &transactions, const Crypto::Hash &id, block_verification_context &bvc, uint32_t height) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  auto blockProcessingStart = std::chrono::steady_clock::now();

  Crypto::Hash blockHash = get_block_hash(blockData);

  if (m_blockIndex.hasBlock(blockHash)) {
    logger(ERROR, BRIGHT_RED) <<
      "Block " << blockHash << " already exists in blockchain.";
    bvc.m_verification_failed = true;
    return false;
  }

  if (!checkBlockVersion(blockData, blockHash)) {
    bvc.m_verification_failed = true;
    return false;
  }

  if (!checkParentBlockSize(blockData, blockHash)) {
    bvc.m_verification_failed = true;
    return false;
  }

  if (blockData.previousBlockHash != getTailId()) {
    logger(INFO, BRIGHT_WHITE) <<
      "Block " << blockHash << " has wrong previousBlockHash: " << blockData.previousBlockHash << ", expected: " << getTailId();
    bvc.m_verification_failed = true;
    return false;
  }

  if (blockData.majorVersion >= BLOCK_MAJOR_VERSION_11 && blockData.hearthState != currentHearthState()) {
    logger(INFO, BRIGHT_WHITE) << "Block " << blockHash << " commits to a Hearth state this chain does not have";
    bvc.m_verification_failed = true;
    return false;
  }

  // make sure block timestamp is not less than the median timestamp
  // of a set number of the most recent blocks.
  if (!check_block_timestamp_main(blockData)) {
    logger(INFO, BRIGHT_WHITE) <<
      "Block " << blockHash << " has invalid timestamp: " << blockData.timestamp;
    bvc.m_verification_failed = true;
    return false;
  }

  auto targetTimeStart = std::chrono::steady_clock::now();
  difficulty_type currentDifficulty = getDifficultyForNextBlock();
  auto target_calculating_time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - targetTimeStart).count();

  if (!(currentDifficulty)) {
    logger(ERROR, BRIGHT_RED) << "!!!!!!!!! difficulty overhead !!!!!!!!!";
    return false;
  }


  auto longhashTimeStart = std::chrono::steady_clock::now();
  Crypto::Hash proof_of_work = NULL_HASH;
  if (m_checkpoints.is_in_checkpoint_zone(height)) {
    if (!m_checkpoints.check_block(height, blockHash)) {
      logger(ERROR, BRIGHT_RED) <<
        "CHECKPOINT VALIDATION FAILED";
      bvc.m_verification_failed = true;
      return false;
    }
  } else {
    if (!m_currency.checkProofOfWork(m_cn_context, blockData, currentDifficulty, proof_of_work)) {
      logger(INFO, BRIGHT_WHITE) <<
        "Block " << blockHash << ", has too weak proof of work: " << proof_of_work << ", expected difficulty: " << currentDifficulty;
      bvc.m_verification_failed = true;
      return false;
    }
  }

  auto longhash_calculating_time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - longhashTimeStart).count();

  if (!prevalidate_miner_transaction(blockData, static_cast<uint32_t>(m_blocks.size()))) {
    logger(INFO, BRIGHT_WHITE) <<
      "Block " << blockHash << " failed to pass prevalidation";
    bvc.m_verification_failed = true;
    return false;
  }

  Crypto::Hash minerTransactionHash = getObjectHash(blockData.baseTransaction);
  const uint64_t remint = remintDue(static_cast<uint32_t>(m_blocks.size()), blockData.majorVersion);

  BlockEntry block;
  block.bl = blockData;
  block.height = static_cast<uint32_t>(m_blocks.size());
  block.transactions.resize(1);
  block.transactions[0].tx = blockData.baseTransaction;
  TxIndex transactionIndex = { block.height, static_cast<uint16_t>(0) };
  try {
    pushTransaction(block, minerTransactionHash, transactionIndex);
  } catch (const std::exception& e) {
    logger(ERROR, BRIGHT_RED) << "Block " << blockHash << " coinbase transaction " << minerTransactionHash << " threw during connect: " << e.what();
    popTransactions(block, minerTransactionHash);
    bvc.m_verification_failed = true;
    return false;
  }

  // Epoch-boundary snapshot: captured BEFORE this block's transactions, orderbook
  // fills, and epoch processing, so popBlock can restore exact pre-block state
  // (per-tx/fill fee reversals run against it correctly). A block rejected before it enters
  // m_blocks takes its snapshot with it: a stale one would be mistaken for the next
  // block's at this height and shadow the earlier boundary's restore.
  bool recordsEpochSnapshot = false;
  {
    uint64_t epochDuration = m_currency.isTestnet()
        ? CryptoNote::parameters::TESTNET_EPOCH_DURATION_BLOCKS
        : CryptoNote::parameters::EPOCH_DURATION_BLOCKS;
    recordsEpochSnapshot = height > 0 && height % epochDuration == 0;
    if (recordsEpochSnapshot) {
      recordEpochSnapshot(height);
    }
  }
  const size_t chainLengthBeforeBlock = m_blocks.size();
  Tools::ScopeExit discardSnapshotOfRejectedBlock([this, recordsEpochSnapshot, chainLengthBeforeBlock] {
    const bool blockEnteredChain = m_blocks.size() > chainLengthBeforeBlock;
    if (recordsEpochSnapshot && !blockEnteredChain) m_epochSnapshots.pop_back();
  });

  size_t coinbase_blob_size = getObjectBinarySize(blockData.baseTransaction);
  size_t cumulative_block_size = coinbase_blob_size;
  uint64_t fee_summary = 0;
    uint64_t interestSummary = 0;

    // Block-level aggregate CD-interest cap: all claims in a block share the
    // pre-block fee pool and vault balances; the sum must fit, not each tx alone.
    uint64_t blockClaimedInterest = 0;
    uint64_t blockClaimedBonus = 0;  // v11+: BV-backed bonus aggregate
    SettlementScratch blockSettlement;  // v11+: order ids settled earlier in this block
    blockSettlement.openingSpot = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
    blockSettlement.mintCapHeatLeft = hearthMintCapHeat(m_ammPool.reserveHeat);

    try {
    for (size_t i = 0; i < transactions.size(); ++i)
    {
      const Crypto::Hash &tx_id = blockData.transactionHashes[i];
      block.transactions.resize(block.transactions.size() + 1);
      block.transactions.back().tx = transactions[i];
      size_t blob_size = toBinaryArray(transactions[i]).size();

    uint64_t in_amount = m_currency.getTransactionAllInputsAmount(transactions[i], block.height);
	  uint64_t out_amount = getOutputAmount(transactions[i]);

    uint64_t fee = in_amount < out_amount ? m_currency.minimumFee(blockData.majorVersion) : in_amount - out_amount;

    // v11+ per-asset balance rule
    AssetBalance inAssets, outAssets;
    // Tags the pre-v11 checks below read. v11+ transactions are parsed and
    // checked by validateSettlement.
    bool hasHeatMintAuth = false;
    uint64_t authXfgBurned = 0, authHeatMinted = 0;
    bool hasMarketBuyAuth = false;
    bool hasMarketSellAuth = false;
    bool hasHeatSendAuth = false;
    bool hasLimitDeposit = false;
    bool hasLimitWithdraw = false;
    bool hasAuntPolFund = false;

    if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_10) {
      inAssets = getTransactionInputAssetAmounts(transactions[i], block.height);
      outAssets = m_currency.getTransactionOutputAssetAmounts(transactions[i]);

      std::vector<TransactionExtraField> tx_extra_fields;
      if (parseTransactionExtraAt(transactions[i].extra, tx_extra_fields, block.bl.majorVersion)) {
        for (const auto& field : tx_extra_fields) {
          if (field.type() == typeid(TransactionExtraHeatMintAuth)) {
            hasHeatMintAuth = true;
            const auto& auth = boost::get<TransactionExtraHeatMintAuth>(field);
            authXfgBurned = auth.xfgBurned;
            authHeatMinted = auth.heatMinted;
          } else if (field.type() == typeid(TransactionExtraMarketBuyAuth)) {
            hasMarketBuyAuth = true;
          } else if (field.type() == typeid(TransactionExtraMarketSellAuth)) {
            hasMarketSellAuth = true;
          } else if (field.type() == typeid(TransactionExtraHeatSendAuth)) {
            hasHeatSendAuth = true;
          } else if (field.type() == typeid(TransactionExtraLimitDeposit)) {
            hasLimitDeposit = true;
          } else if (field.type() == typeid(TransactionExtraLimitWithdraw)) {
            hasLimitWithdraw = true;
          } else if (field.type() == typeid(TransactionExtraAuntPolFund)) {
            hasAuntPolFund = true;
          }
        }
      }
    }

    bool isTransactionValid = true;

    const bool heatwaveRefusalActive = m_currency.heatwaveRefusalActive(block.height, block.bl.majorVersion);
    if (heatwaveRefusalActive && heatwaveTransactionRefusedBeforeV11(transactions[i])) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " carries a Heatwave item that is refused below v11";
    }
    if (block.bl.majorVersion < BLOCK_MAJOR_VERSION_11 && transactionSpendsSwapNoteRefund(transactions[i])) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " carries a swap note refund input before v11";
    }
    if (block.bl.majorVersion < BLOCK_MAJOR_VERSION_11 &&
        (hasAuntPolFund || hasLimitDeposit || hasLimitWithdraw)) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
                                 << " carries a v11 settlement tag before activation";
    }
    if (isTransactionValid && block.bl.majorVersion < BLOCK_MAJOR_VERSION_11 &&
        block.height >= m_currency.heatwaveTagCutoffHeight() && carriesHeatwaveTagAt(transactions[i], block.bl.majorVersion)) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
                                 << " carries a HEAT/Hearth or 0x08 tag in a pre-v11 block past the cutoff";
    }

    // v10 per-asset balance check — pre-v11 blocks only. v11+ uses the flows rule below.
    // The coinbase is validated separately by prevalidate_miner_transaction. Before the
    // refusal height the first regular transaction stays unchecked, as in 1.10.12.
    uint64_t txFee = fee;  // what this transaction adds to fee_summary
    if (isTransactionValid && block.bl.majorVersion >= BLOCK_MAJOR_VERSION_10 &&
        block.bl.majorVersion < BLOCK_MAJOR_VERSION_11 && (i > 0 || heatwaveRefusalActive)) {
      uint64_t xfgFee = fee;
      if (hasHeatMintAuth) {
        // Released 1.10.x nodes judge a v10 mint by this rule and no other:
        // the fee is inputs minus every output, HEAT included, and the pool
        // rate prices the burn that fee leaves.
        if (inAssets.xfg < outAssets.xfg + xfgFee + authXfgBurned ||
            inAssets.heat + authHeatMinted != outAssets.heat) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " HEAT mint auth balance mismatch";
        } else if (!m_heatMintEngine.validateV10MintAuth(transactions[i], fee, v10PoolRate(m_ammPool),
                                                         authXfgBurned, authHeatMinted)) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " HEAT mint auth validation failed";
        }
       } else if (hasHeatSendAuth) {
         // HEAT send: conservation of both XFG and HEAT; the transfer itself
         // is in the tx outputs.
         if (inAssets.xfg < outAssets.xfg + xfgFee ||
             inAssets.heat != outAssets.heat) {
           isTransactionValid = false;
           logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " HEAT send balance mismatch";
         }
       } else if (hasMarketBuyAuth) {
        // Market buy: user commits HEAT to buy XFG. At validation time,
        // XFG is conserved; settlement locks/spends HEAT at block finalization.
        if (inAssets.xfg < outAssets.xfg + xfgFee ||
            inAssets.heat != outAssets.heat) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " market buy balance mismatch";
        }
      } else if (hasMarketSellAuth) {
        // Market sell: user commits XFG to sell for HEAT. At validation time,
        // HEAT is conserved; settlement locks/spends XFG at block finalization.
        if (inAssets.xfg < outAssets.xfg + xfgFee ||
            inAssets.heat != outAssets.heat) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " market sell balance mismatch";
        }
      } else {
        if (inAssets.xfg < outAssets.xfg + xfgFee ||
            inAssets.heat != outAssets.heat ||
            inAssets.lp != outAssets.lp) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " per-asset balance violation";
        }
      }
    }

    // v11+: the settlement rule — see validateSettlement. The fee it returns
    // is the XFG surplus, the only amount the transaction adds to the coinbase.
    // The v10 rule summed XFG and HEAT atomics into one fee: a mint's burned
    // XFG and every AuntPoL donation reached the miner, and swaps, limit
    // orders and LP adds could not validate at all.
    if (isTransactionValid && block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11) {
      AssetFlows flows;
      std::string settlementError;
      if (!validateSettlement(transactions[i], block.height, blockSettlement, flows, txFee,
                              settlementError)) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " settlement rejected: "
                                   << settlementError;
      }
    }

    if (isTransactionValid && !paysMinimumFee(transactions[i], blob_size, txFee, block.bl.majorVersion)) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " pays fee " << m_currency.formatAmount(txFee)
                                 << ", below the v11 minimum for " << transactions[i].outputs.size() << " outputs";
    }

    if (block.bl.majorVersion < BLOCK_MAJOR_VERSION_8 && transactions[i].version > TRANSACTION_VERSION_1) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Block " << blockHash << " can't contain transaction " << tx_id << " because it has invalid version " << transactions[i].version;
    }

    // Pass the block's OWN majorVersion. Deriving it from the current height here
    // was off by one during block validation: m_blocks.size() is the height of the
    // block being validated, so a height-derived lookup applied the next height's
    // rules to this block. Settlement already keys off block.bl.majorVersion, so the
    // two now agree.
    if (!checkTransactionInputs(transactions[i], NULL, block.bl.majorVersion)) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Block " << blockHash << " has at least one transaction with wrong inputs: " << tx_id;
    }

    if (!check_tx_outputs(transactions[i], block.height, block.bl.majorVersion)) {
      isTransactionValid = false;
      logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " has at least one invalid output";
    }

    // funsa subaddress extras are consensus from v11: pre-v11 blocks may not
    // carry 0x06/0x09, and an 0x06 key list must cover every output exactly.
    {
      std::string subaddrErr;
      if (!validateSubaddressTxExtra(transactions[i], block.bl.majorVersion,
                                     m_currency.janusBaseRequiredAtHeight(block.height), &subaddrErr)) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
                                   << " has invalid subaddress extra: " << subaddrErr;
      }
      std::string aliasErr;
      if (!validateAliasOwners(transactions[i], block.bl.majorVersion, m_currency, &aliasErr)) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " has an invalid alias owner: " << aliasErr;
      }
    }

    // DIGM mint validation: lock HEAT → mint DIGM at 0.10 HEAT per DIGM.
    // Disabled at v12+: DigmMintEngine::validateMint credits `spend.amount`
    // from every TransactionInputCommitmentSpend as HEAT without a term check,
    // so XFG/LP inputs debit nothing and DIGM mints unbounded. Re-enabling
    // requires resolving each input's ring term first.
    // Gated at V12, NOT V10: under a V10 guard this retroactively rejects
    // already-mined v10/v11 blocks, and a node syncing from genesis could not
    // get past them.
    if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_12) {
      if (m_digmMintEngine.isDigmMint(transactions[i])) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE)
          << "Transaction " << tx_id
          << " rejected: DIGM mint disabled at v12 pending authenticated per-asset HEAT debit validation";
      }
    }

    // F-001 fix: per-transaction CD-interest fee-pool cap.
    // checkCommitmentSpendInput() caps each input's claimedInterest at the
    // current m_feePoolBalance, but every input of a transaction is validated
    // against the same pre-connect snapshot. Multiple CommitmentSpend inputs can
    // therefore each pass individually while their sum exceeds the pool — and
    // since claimedInterest is minted into the outputs (getTransactionInputAmount
    // adds it to the input side of the conservation check), the excess is
    // unbacked supply. The fee pool is the sole backing for CD interest, so the
    // aggregate must be enforced here, before pushTransaction draws it down.
    // Vault balance is also checked: the vault must hold sufficient H∆T UTXOs
    // in CD_APY_POOL to back the claimed interest.
    if (isTransactionValid && block.bl.majorVersion >= BLOCK_MAJOR_VERSION_10) {
      uint64_t txClaimedInterest = 0;
      if (!m_currency.sumCommitmentClaimedInterest(transactions[i], txClaimedInterest)) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id << " CD interest sum overflow";
      } else if (txClaimedInterest > 0) {
        // Per-tx and block-level caps against the PRE-block pool and vault:
        // claimedInterest is minted into outputs at connect time, so the sum
        // across the whole block must fit the backing available before the
        // first connect draws it down.
        uint64_t vaultAvailable = m_vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
        if (txClaimedInterest > m_feePoolBalance ||
            txClaimedInterest > vaultAvailable) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
              << " aggregate CD interest " << txClaimedInterest
              << " exceeds fee pool " << m_feePoolBalance
              << " or vault " << vaultAvailable;
        } else if (blockClaimedInterest > m_feePoolBalance - txClaimedInterest) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
              << " block CD interest " << (blockClaimedInterest + txClaimedInterest)
              << " exceeds fee pool " << m_feePoolBalance;
        } else if (blockClaimedInterest > vaultAvailable - txClaimedInterest) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
              << " block CD interest " << (blockClaimedInterest + txClaimedInterest)
              << " exceeds vault " << vaultAvailable;
        } else {
          blockClaimedInterest += txClaimedInterest;
        }
      }
    }

    // v11+: BV-backed bonus aggregate cap. The bonus portion of a claim is
    // declared explicitly via CdBonusClaim extras and drawn from the
    // BONUS_VAULT partition; the per-tx and per-block sums must fit the
    // PRE-block effective BV backing — min(counter, vault UTXOs) — since
    // pre-V11 counter entries were never minted as vault UTXOs.
    if (isTransactionValid && block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11) {
      uint64_t bvBacking = std::min(m_bonusVaultBalance,
          m_vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT));
      std::map<uint32_t, uint64_t> bonusByInput;
      uint64_t txClaimedBonus = 0;
      if (!getCdBonusClaims(transactions[i], bonusByInput, txClaimedBonus)) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
            << " malformed CD bonus claim extra";
      } else if (txClaimedBonus > 0) {
        if (txClaimedBonus > bvBacking) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
              << " aggregate CD bonus " << txClaimedBonus
              << " exceeds bonus vault backing " << bvBacking;
        } else if (blockClaimedBonus > bvBacking - txClaimedBonus) {
          isTransactionValid = false;
          logger(INFO, BRIGHT_WHITE) << "Transaction " << tx_id
              << " block CD bonus " << (blockClaimedBonus + txClaimedBonus)
              << " exceeds bonus vault backing " << bvBacking;
        } else {
          blockClaimedBonus += txClaimedBonus;
        }
      }
    }

    if (isTransactionValid && block.bl.majorVersion >= BLOCK_MAJOR_VERSION_12) {
      // v11+: HEAT mints are priced in validateSettlement.

      // v11 P0: DIGM mint is DISABLED until authenticated per-asset HEAT debit,
      // exact peg arithmetic, and lock-collateral accounting are validated.
      // The real defect: DigmMintEngine::validateMint sums `spend.amount` over
      // EVERY TransactionInputCommitmentSpend as HEAT with no term check ("we
      // assume commitment spends are validated elsewhere" -- they are not), so
      // XFG/LP inputs would debit nothing and mint unlimited DIGM at the peg.
      // (An earlier note here blamed a classifyCommitmentTermAsset /
      // classifyInputAsset drift; that is stale -- classifyInputAsset now
      // delegates to the same table, see Blockchain.cpp:7573-7576.)
      //
      // DIGM output creation without mint validation is still admitted by
      // check_tx_outputs; isDigmMint() must reject all DIGM outputs.
      if (m_digmMintEngine.isDigmMint(transactions[i])) {
        isTransactionValid = false;
        logger(INFO, BRIGHT_WHITE)
          << "Transaction " << tx_id
          << " rejected: DIGM mint disabled at v12 pending authenticated per-asset HEAT debit validation";
      }
    }

    if (!isTransactionValid) {
      logger(INFO, BRIGHT_WHITE) << "Block " << blockHash << " has at least one invalid transaction: " << tx_id;
      bvc.m_verification_failed = true;

      block.transactions.pop_back();
      popTransactions(block, minerTransactionHash);
      return false;
    }

    ++transactionIndex.transaction;
    // M-1: the connect path mutates indices (spentKeys, multisig/escrow usage
    // flags, vault UTXOs) and can fail after some of those mutations landed.
    // Its return value used to be discarded, so such a block was accepted with
    // partially-applied state. Reject the block and unwind the way every other
    // per-tx failure above does. H-1(c): the barrier guarantees a malformed
    // input that trips a boost::get on this path is a rejected block rather than
    // an uncaught exception that terminates the daemon.
    bool txConnected = false;
    try {
      txConnected = pushTransaction(block, tx_id, transactionIndex);
    } catch (const std::exception& e) {
      logger(ERROR, BRIGHT_RED) << "Block " << blockHash << " transaction " << tx_id
          << " threw during connect: " << e.what();
    }
    if (!txConnected) {
      logger(INFO, BRIGHT_WHITE) << "Block " << blockHash << " has a transaction that failed to connect: " << tx_id;
      bvc.m_verification_failed = true;

      block.transactions.pop_back();
      popTransactions(block, minerTransactionHash);
      return false;
    }

    cumulative_block_size += blob_size;
    fee_summary += txFee;
      // Interest calculation removed - no on-chain interest
      }
    } catch (const std::exception& e) {
      logger(ERROR, BRIGHT_RED) << "Unexpected exception during transaction processing for block " << blockHash << ": " << e.what();
      popTransactions(block, minerTransactionHash);
      bvc.m_verification_failed = true;
      return false;
    }

  if (!checkCumulativeBlockSize(blockHash, cumulative_block_size, m_blocks.size())) {
    bvc.m_verification_failed = true;
    // Unwind. Every other per-tx exit above pops first; this one did not, so a
    // block rejected only for cumulative size left its transactions CONNECTED.
    // The block is never pushed, so popTransactions would never run for it and
    // the mutations were permanent for the life of the process:
    //   - CD_APY_POOL vault UTXOs debited and change minted with nothing reversed,
    //     so the pool drained without value being created,
    //   - m_feePoolBalance decremented,
    //   - key images left in spentKeys(), bricking a third party's pending CD
    //     withdrawal and forking the node from the network,
    //   - phantom TxIndex entries left in the index; a later KeyInput naming that
    //     offset reaches transactionByIndex() -> m_blocks[H] with
    //     m_blocks.size() == H -> SwappedVector::operator[] throws, and nothing
    //     catches it on the block path, so the daemon terminates.
    // Any peer could trigger this with a block that is valid in every respect
    // except its cumulative size.
    block.transactions.pop_back();
    popTransactions(block, minerTransactionHash);
    return false;
  }

  int64_t emissionChange = 0;
  uint64_t reward = 0;
  uint64_t already_generated_coins = m_blocks.empty() ? 0 : m_blocks.back().already_generated_coins;

  if (!validate_miner_transaction(blockData, static_cast<uint32_t>(m_blocks.size()), cumulative_block_size, already_generated_coins, fee_summary, reward, emissionChange, transactions, remint)) {
    logger(INFO, BRIGHT_WHITE) << "Block " << blockHash << " has invalid miner transaction";
    bvc.m_verification_failed = true;
    popTransactions(block, minerTransactionHash);
    return false;
  }

  block.height = static_cast<uint32_t>(m_blocks.size());
  block.block_cumulative_size = cumulative_block_size;
  block.cumulative_difficulty = currentDifficulty;
  block.already_generated_coins = already_generated_coins + emissionChange;
  if (m_blocks.size() > 0) {
    block.cumulative_difficulty += m_blocks.back().cumulative_difficulty;
  }

  // v11+ Orderbook: match orders and write clearing price to block header
  if (blockData.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    processOrderbookForBlock(block.bl, transactions, block.height);
  }

  try {
    pushBlock(block);
    pushToBankingIndex(block, interestSummary);

    accumulateTwap(block.bl, block.height);
    recordRemint(block.height, remint);
  } catch (const std::exception& e) {
    logger(ERROR, BRIGHT_RED) << "Exception during block commit/apply for block " << blockHash << ": " << e.what();
    bvc.m_verification_failed = true;
    return false;
  }
/*
  // Track per-block banking fees for audit/query
  uint32_t blockHeight = static_cast<uint32_t>(m_blocks.size()) - 1;
  {
    std::vector<Transaction> blockTxs;
    for (size_t i = 1; i < block.transactions.size(); ++i) {
      blockTxs.push_back(block.transactions[i].tx);
    }
    uint64_t blockBankingFee = computeBankingFeesFromTransactions(blockTxs, block.bl.majorVersion);
    if (blockBankingFee > 0) {
      m_commitmentIndex.addBlockBankingFee(blockHeight, blockBankingFee);
    }
  }
*/
  auto block_processing_time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - blockProcessingStart).count();

  logger(DEBUGGING, YELLOW) <<
    "+++++ BLOCK SUCCESSFULLY ADDED" << ENDL << "id:\t" << blockHash
    << ENDL << "PoW:\t" << proof_of_work
    << ENDL << "HEIGHT " << block.height << ", difficulty:\t" << currentDifficulty
    << ENDL << "block reward: " << m_currency.formatAmount(reward) << ", fee = " << m_currency.formatAmount(fee_summary)
    << ", coinbase_blob_size: " << coinbase_blob_size << ", cumulative size: " << cumulative_block_size
    << ", " << block_processing_time << "(" << target_calculating_time << "/" << longhash_calculating_time << ")ms";

  bvc.m_added_to_main_chain = true;

  m_upgradeDetectorV2.blockPushed();
  m_upgradeDetectorV3.blockPushed();
  m_upgradeDetectorV4.blockPushed();
  m_upgradeDetectorV5.blockPushed();
  m_upgradeDetectorV6.blockPushed();
  m_upgradeDetectorV7.blockPushed();
  m_upgradeDetectorV8.blockPushed();
  m_upgradeDetectorV9.blockPushed();
  m_upgradeDetectorV10.blockPushed();
  m_upgradeDetectorV11.blockPushed();
  m_upgradeDetectorV12.blockPushed();

  update_next_comulative_size_limit();

  return true;
}

uint64_t CryptoNote::Blockchain::fullDepositAmount() const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_bankingIndex.fullDepositAmount();
}

uint64_t CryptoNote::Blockchain::getOrderbookClearingPrice() const {
  return g_orderbookLastClearingPrice;
}

bool CryptoNote::Blockchain::isOrderbookInBootstrap() const {
  return g_orderbookIsInBootstrap;
}

uint32_t CryptoNote::Blockchain::orderbookBootstrapBlocksRemaining() const {
  return g_orderbookBootstrapBlocksRemaining;
}

uint64_t CryptoNote::Blockchain::getHearthSpotPrice() const {
  uint64_t pclearAvg = g_poolOrchestrator.getAveragePrice();
  if (pclearAvg > 0) return pclearAvg;

  const auto& pool = getAmmPool();
  if (!pool.isEmpty() && pool.reserveHeat > 0) {
    return ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat);
  }
  return 0;
}

uint64_t CryptoNote::Blockchain::getPoolTwap() const {
  if (m_twapBlockCount == 0) return 0;
  return static_cast<uint64_t>(m_twapAccumulator / m_twapBlockCount);
}

uint64_t CryptoNote::Blockchain::getRollingTwap() const {
  return hearthOraclePriceBefore(static_cast<uint32_t>(m_blocks.size()));
}

namespace {

// AuntPoLHearth deposits at the pool ratio. Depositing while the pool is pushed away
// from the oracle hands the pusher the difference when it reverts, so the
// epoch's pairing waits for the next epoch instead.
bool spotNearOracle(uint64_t spot, uint64_t oracle) {
  if (oracle == 0) return false;
  const uint64_t gap = spot > oracle ? spot - oracle : oracle - spot;
  return (uint128_t)gap * 10000 <= (uint128_t)oracle * parameters::HEARTH_AUNTPOL_MAX_SPOT_DEVIATION_BPS;
}

// XFG AuntPoL may swap for HEAT on the curve without leaving the oracle band.
// Pool spot (HEAT per XFG x COIN) falls as XFG goes in, so the bound is the
// largest input whose post-swap spot stays within the guard of the oracle.
// Taker-fee-free: the swap is protocol-internal.
bool auntPolBuyKeepsSpotInBand(const AmmPoolState& pool, uint64_t input, uint64_t spotFloor) {
  if (input > UINT64_MAX - pool.reserveXfg) return false;
  const uint64_t heatOut = ammGetOutputAmount(input, pool.reserveXfg, pool.reserveHeat, 0);
  return ammGetSpotPrice(pool.reserveXfg + input, pool.reserveHeat - heatOut) >= spotFloor;
}

uint64_t auntPolMaxFeeSpend(const AmmPoolState& pool, uint64_t available, uint64_t oracle) {
  if (available == 0 || pool.reserveXfg == 0 || pool.reserveHeat == 0) return 0;
  if (!spotNearOracle(ammGetSpotPrice(pool.reserveXfg, pool.reserveHeat), oracle)) return 0;
  const uint64_t spotFloor = oracle - static_cast<uint64_t>(
      ((uint128_t)oracle * parameters::HEARTH_AUNTPOL_MAX_SPOT_DEVIATION_BPS) / 10000);
  if (auntPolBuyKeepsSpotInBand(pool, available, spotFloor)) return available;
  uint64_t within = 0;
  uint64_t beyond = available;
  while (beyond - within > 1) {
    const uint64_t mid = within + (beyond - within) / 2;
    (auntPolBuyKeepsSpotInBand(pool, mid, spotFloor) ? within : beyond) = mid;
  }
  return ammGetOutputAmount(within, pool.reserveXfg, pool.reserveHeat, 0) > 0 ? within : 0;
}

uint64_t lowerMedian(std::vector<uint64_t> prices) {
  const auto mid = prices.begin() + (prices.size() - 1) / 2;
  std::nth_element(prices.begin(), mid, prices.end());
  return *mid;
}

} // namespace

// Prices HEAT mints and every XFG→HEAT fee conversion: the lower of the median
// end-of-block spot over the last 8 blocks and over the last epoch. A mean of
// 8 let a few blocks of pushed price set what a mint pays; raising a median of
// an epoch means holding the pool off-market for half of it.
uint64_t CryptoNote::Blockchain::hearthOraclePriceBefore(uint32_t height) const {
  const OracleMedians medians = oracleMediansBefore(height);
  return std::min(medians.shortWindow, medians.epochWindow);
}

// The price the AuntPoL fee buy is bounded by: the higher of the two medians.
// Holding spot down for a few blocks lowers the short median and so the lower
// of the two, which would widen what the protocol spends; the higher one does
// not follow that push.
uint64_t CryptoNote::Blockchain::hearthBuyOraclePriceBefore(uint32_t height) const {
  const OracleMedians medians = oracleMediansBefore(height);
  return std::max(medians.shortWindow, medians.epochWindow);
}

CryptoNote::Blockchain::OracleMedians CryptoNote::Blockchain::oracleMediansBefore(uint32_t height) const {
  const uint64_t longWindow = m_currency.isTestnet()
      ? parameters::TESTNET_EPOCH_DURATION_BLOCKS : parameters::EPOCH_DURATION_BLOCKS;
  std::vector<uint64_t> recent;
  for (auto it = m_blockSpotHistory.rbegin(); it != m_blockSpotHistory.rend() && recent.size() < longWindow; ++it) {
    if (it->first < height) recent.push_back(it->second);
  }
  if (recent.size() < 2) return {0, 0};
  const size_t shortCount = std::min<size_t>(recent.size(), parameters::HEARTH_ORACLE_SHORT_WINDOW);
  const uint64_t shortMedian = lowerMedian(std::vector<uint64_t>(recent.begin(), recent.begin() + shortCount));
  return {shortMedian, lowerMedian(std::move(recent))};
}

std::vector<CryptoNote::Blockchain::OrderbookLevel> CryptoNote::Blockchain::getOrderbookBidCurve(uint32_t maxLevels) const {
  std::vector<OrderbookLevel> levels;
  for (const auto& level : g_orderbookMempool.getBidCurve(maxLevels)) {
    levels.push_back({level.price, level.depth});
  }
  return levels;
}

std::vector<CryptoNote::Blockchain::OrderbookLevel> CryptoNote::Blockchain::getOrderbookAskCurve(uint32_t maxLevels) const {
  std::vector<OrderbookLevel> levels;
  for (const auto& level : g_orderbookMempool.getAskCurve(maxLevels)) {
    levels.push_back({level.price, level.depth});
  }
  return levels;
}

uint32_t CryptoNote::Blockchain::getOrderbookNumMatches() const {
  return g_orderbookLastNumMatches;
}

CryptoNote::Blockchain::OrderbookEstimate CryptoNote::Blockchain::getOrderbookEstimate(uint8_t side, uint64_t amount) const {
  OrderbookEstimate est = {0, 0, 0, 0, 0};
  if (amount == 0) return est;

  uint64_t P_clear = g_orderbookLastClearingPrice;
  MarketOrderExecutor executor(MAX_MARKET_PRICE_DEVIATION_PCT);

  // Build temporary OrderbookIndex from mempool for the estimator
  OrderbookIndex snapshot(m_current_block_cumul_sz_limit);
  for (const auto& level : g_orderbookMempool.getBidCurve(50)) {
    OrderEntry e;
    e.price = level.price; e.amount = level.depth;
    e.side = 0; e.expiration = 0; e.blockHeight = 0;
    memset(e.orderId.data, 0, sizeof(e.orderId.data));
    snapshot.addOrder(e);
  }
  for (const auto& level : g_orderbookMempool.getAskCurve(50)) {
    OrderEntry e;
    e.price = level.price; e.amount = level.depth;
    e.side = 1; e.expiration = 0; e.blockHeight = 0;
    memset(e.orderId.data, 0xFF, sizeof(e.orderId.data));
    snapshot.addOrder(e);
  }

  MarketOrderResult result;
  if (side == 0) {
    result = executor.executeMarketBuy(amount, 0, P_clear, snapshot);
  } else {
    result = executor.executeMarketSell(amount, 0, P_clear, snapshot);
  }

  est.estimatedFill = result.filledAmount;
  est.hearthFill = result.filledAmount;
  est.orderbookFill = 0;
  est.worstCasePrice = result.maxPriceDeviation;
  est.levelsConsumed = result.levelsConsumed;
  return est;
}

uint64_t CryptoNote::Blockchain::depositAmountAtHeight(size_t height) const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  // Was calling depositInterestAtHeight(), so "XFG Locked in Deposits" reported
  // accrued interest rather than locked principal — and read 0.0 because no CD
  // has accrued any (the CD paths are v11+ and v11 is not live).
  return m_bankingIndex.depositAmountAtHeight(static_cast<BankingIndex::DepositHeight>(height));
}

void CryptoNote::Blockchain::processOrderbookForBlock(Block& block, const std::vector<Transaction>& transactions, uint32_t height) {
  if (height < m_currency.upgradeHeight(BLOCK_MAJOR_VERSION_11))
    return;

  // Save pre-block orderbook snapshot for popBlock rollback
  {
    OrderbookRollbackSnapshot snap;
    snap.lastClearingPrice = g_orderbookLastClearingPrice;
    snap.isInBootstrap = g_orderbookIsInBootstrap;
    snap.bootstrapBlocksRemaining = g_orderbookBootstrapBlocksRemaining;
    snap.lastNumMatches = g_orderbookLastNumMatches;
    snap.poolBandFilledLastBlock = g_poolBandFilledLastBlock;
    snap.priceHistory = g_poolOrchestrator.priceHistory();
    snap.orders = g_orderbookMempool.getAllUserOrders();
    snap.poolOrders = g_orderbookMempool.getAllPoolOrders();
    m_orderbookSnapshots.push_back({height, std::move(snap)});
    while (m_orderbookSnapshots.size() > MAX_ROLLBACK_HISTORY)
      m_orderbookSnapshots.pop_front();
  }

  // Bootstrap: the first bootstrapBlocks() v11 blocks (from upgradeHeight + 1,
  // the first v11 block) clear at the Hearth pool ratio; the call auction runs
  // from the block after. A function of height, so every node agrees however it
  // reached this block. Remaining counts the bootstrap blocks after this one.
  const uint32_t auctionStart = callAuctionStartHeight();
  g_orderbookIsInBootstrap = height < auctionStart;
  g_orderbookBootstrapBlocksRemaining = g_orderbookIsInBootstrap ? auctionStart - height - 1 : 0;
  if (g_orderbookIsInBootstrap && !m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0) {
    // V11+: canonical order price scale (HEAT/XFG × COIN).
    g_orderbookLastClearingPrice = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
  }

  // Expire stale orders from mempool
  g_orderbookMempool.expireOrders(height);

  // Pool depth band: rebuilt every block from the reserves as this block's
  // transactions left them. A band carried over from an earlier block quotes
  // reserves the pool no longer has.
  if (!g_orderbookIsInBootstrap && !m_ammPool.isEmpty()) {
    const uint64_t bandFilled = g_poolBandFilledLastBlock;
    g_poolBandFilledLastBlock = 0;
    const uint64_t bandPlaced = static_cast<uint64_t>((static_cast<uint128_t>(m_ammPool.reserveXfg) * HEARTH_DEPTH_BAND_PCT) / 100);

    g_poolOrchestrator.recordPrice(ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat));

    PoolOrderParams pop;
    pop.P_clear = g_orderbookLastClearingPrice;
    pop.bandPct = HEARTH_DEPTH_BAND_PCT;
    pop.reserveXfg = m_ammPool.reserveXfg;
    pop.reserveHeat = m_ammPool.reserveHeat;
    pop.spreadBps = g_poolOrchestrator.computeSpreadBps(
      g_orderbookLastClearingPrice, bandFilled, bandPlaced);
    g_orderbookMempool.setPoolOrders(generatePoolOrders(pop));
  }

  // Shared per-block fill record (auction + backstop); pushed once below.
  std::vector<OrderFillRecord> fillsThisBlock;

  m_orderbookSnapshots.back().second.prunedDeposits = pruneSettledLimitDeposits(height);

  // Height-based expiry pass (v11+): expired deposits become claimable via
  // withdraw and do NOT participate in the auction or the backstop in their
  // expiry block (expiry at height H means no fills at H).
  if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    std::vector<Crypto::Hash> expiring;
    for (const Crypto::Hash& orderId : m_restingLimitOrders) {
      const LimitDepositInfo& dep = m_limitDeposits.at(orderId);
      if (dep.expiration > 0 && height >= dep.expiration) expiring.push_back(orderId);
    }
    for (const Crypto::Hash& orderId : expiring) {
      LimitDepositInfo& dep = m_limitDeposits.at(orderId);
      dep.expired = true;
      indexLimitOrder(orderId);
      OrderFillRecord rec;
      rec.orderId = orderId;
      rec.side = dep.side;
      rec.xfg = 0; rec.heat = 0; rec.feeHeat = 0;
      rec.newlyExpired = true;
      fillsThisBlock.push_back(rec);
    }
  }

  // Auction volume captured for the backstop cap below (shared scope).
  uint64_t auctionMatchedVolume = 0;

  // V11+: per-block CALL AUCTION — user-vs-user price discovery. Orders are
  // tx-extra-backed deposits; crossing is matched at a single clearing price
  // that maximizes executed volume. Auction fills move committed funds between
  // the two parties' proceeds buckets — the pool is not involved (the AMM
  // backstop below serves the unfilled remainder).
  if (block.majorVersion >= BLOCK_MAJOR_VERSION_11 && !g_orderbookIsInBootstrap) {
    std::vector<CryptoNote::AuctionOrder> auctionBids, auctionAsks;
    for (const Crypto::Hash& orderId : m_restingLimitOrders) {
      const LimitDepositInfo& dep = m_limitDeposits.at(orderId);
      if (dep.amount == 0 || dep.targetPrice == 0) continue;
      CryptoNote::AuctionOrder o;
      o.orderId = orderId;
      o.price = dep.targetPrice;
      o.createdHeight = dep.createdHeight;
      o.addressHash = dep.addressHash;
      if (dep.side == 1) { // SELL_XFG → ask (volume in XFG)
        o.volumeXfg = dep.amount;
        auctionAsks.push_back(o);
      } else {             // BUY_XFG → bid (HEAT budget → XFG volume at limit)
        // Fee-reserved volume: the taker side pays the full 1% on top of the
        // price, so the bid's XFG volume must leave budget headroom for the fee.
        o.volumeXfg = static_cast<uint64_t>(
            ((uint128_t)dep.amount * (parameters::HEARTH_FEE_DIVISOR - parameters::HEARTH_FEE_BPS) * parameters::COIN)
              / (parameters::HEARTH_FEE_DIVISOR * dep.targetPrice));
        auctionBids.push_back(o);
      }
    }
    // Inject pool-generated orders as real makers in the auction.  Pool orders
    // have 0xF0 prefix IDs, zeroed addressHash, and createdHeight=0 so they
    // lose tie-breaks against user orders at the same price (user first).
    for (const auto& poolOrd : g_orderbookMempool.getAllPoolOrders()) {
      CryptoNote::AuctionOrder o;
      o.orderId = poolOrd.orderId;
      o.price = poolOrd.targetPrice;
      o.volumeXfg = poolOrd.amount;
      o.createdHeight = 0;
      o.addressHash = Crypto::Hash{};
      if (poolOrd.side == 0) { // BUY_XFG → bid
        auctionBids.push_back(o);
      } else {                 // SELL_XFG → ask
        auctionAsks.push_back(o);
      }
    }
    CryptoNote::AuctionResult auction =
        runAuction(auctionBids, auctionAsks, g_orderbookLastClearingPrice,
                   block.majorVersion);
    const bool settles = auction.crossed && auction.matchedVolume > 0 && auctionFillsSettle(auction);
    if (auction.crossed && auction.matchedVolume > 0 && !settles) {
      logger(ERROR, BRIGHT_RED) << "Hearth auction at height " << height
                                << " has a fill its escrow or reserves cannot settle; no fills this block";
    }
    if (settles) {
      auctionMatchedVolume = auction.matchedVolume;
      // P_clear = the discovered price (last-price semantics, bootstrap-seeded).
      g_orderbookLastClearingPrice = auction.clearingPrice;
      for (const auto& fill : auction.fills) {
        // Pool fills: orders with 0xF0 prefix are pool-generated, not backed
        // by m_limitDeposits.  The pool provides one asset, receives the other.
        if (fill.orderId.data[0] == 0xF0) {
          // The pool is always the maker (runAuction's pool-maker rule): it
          // trades at the clearing price and keeps the maker rebate for LPs.
          const uint64_t xfgMoved = fill.fillXfg;
          if (!ammApplyPoolMakerFill(m_ammPool, fill.side, xfgMoved, fill.heat, fill.rebateHeat)) continue;
          g_poolBandFilledLastBlock += xfgMoved;
          OrderFillRecord rec;
          rec.orderId = fill.orderId;
          rec.side = fill.side;
          rec.xfg = xfgMoved;
          rec.heat = fill.heat;
          rec.feeHeat = 0;
          rec.isAuction = true;
          rec.isPoolFill = true;
          rec.isTaker = false;
          rec.rebateHeat = fill.rebateHeat;
          rec.priceHeat = fill.heat;
          fillsThisBlock.push_back(rec);
          block.orderbookNumMatches++;
          continue;
        }
        auto it = m_limitDeposits.find(fill.orderId);
        if (it == m_limitDeposits.end()) continue;
        LimitDepositInfo& d = it->second;
        if (d.withdrawn || d.expired || d.amount == 0) continue;
        bool isTaker = auction.hasTaker &&
            (fill.side == (auction.takerIsBid ? 0 : 1));
        uint64_t xfgMoved = 0;
        uint64_t heatDebit = 0;
        if (fill.side == 1) {
          // Seller: XFG leaves escrow. Proceeds: net after fee if taker,
          // price + rebate if maker.
          xfgMoved = std::min(fill.fillXfg, d.amount);
          if (xfgMoved == 0) continue;
          if (m_ammPool.pendingXfg < xfgMoved) continue;  // invariant guard
          m_ammPool.pendingXfg -= xfgMoved;
          d.amount -= xfgMoved;
          uint64_t credit = isTaker
              ? (fill.heat - fill.cdFeeHeat - fill.rebateHeat)
              : (fill.heat + fill.rebateHeat);
          d.proceedsHeat += credit;
        } else {
          // Buyer: HEAT leaves escrow (gross incl. 1% fee if taker). Maker
          // buyers receive the rebate back in HEAT proceeds.
          uint64_t heatCost = isTaker
              ? fill.heat + fill.cdFeeHeat + fill.rebateHeat
              : fill.heat;
          heatDebit = std::min(heatCost, d.amount);
          if (heatDebit == 0) continue;
          if (m_ammPool.pendingHeat < heatDebit) continue;  // invariant guard
          m_ammPool.pendingHeat -= heatDebit;
          d.amount -= heatDebit;
          xfgMoved = fill.fillXfg;
          d.proceedsXfg += xfgMoved;
          if (!isTaker) d.proceedsHeat += fill.rebateHeat;
        }
        if (fill.cdFeeHeat > 0) {
          // Saturating add: an overflow here must not abort the block's fill
          // pass mid-way (partial application would fork consensus).
          m_ammPool.cdHearthFeeAccumulator =
            (m_ammPool.cdHearthFeeAccumulator > UINT64_MAX - fill.cdFeeHeat)
              ? UINT64_MAX : m_ammPool.cdHearthFeeAccumulator + fill.cdFeeHeat;
        }
        OrderFillRecord rec;
        rec.orderId = fill.orderId;
        rec.side = fill.side;
        rec.xfg = xfgMoved;
        rec.heat = heatDebit;
        rec.feeHeat = fill.cdFeeHeat;
        rec.netXfg = (fill.side == 0) ? xfgMoved : 0;
        rec.isAuction = true;
        rec.isTaker = isTaker;
        rec.rebateHeat = fill.rebateHeat;
        rec.priceHeat = fill.heat;
        fillsThisBlock.push_back(rec);
        block.orderbookNumMatches++;
      }
    }
  }

  // V11+: unfilled remainder of resting orders executes against the pool
  // (AMM backstop) at the live spot price. Orders are tx-extra-backed (funds
  // committed via TransactionExtraLimitDeposit), so no gossip, no unbacked
  // orders. Pre-v11: in-band matching was never wired to a submission path;
  // no historical blocks contain in-band fills, so nothing to preserve.
  if (block.majorVersion >= BLOCK_MAJOR_VERSION_11 && !m_ammPool.isEmpty() &&
      !g_orderbookIsInBootstrap && m_ammPool.reserveXfg > 0 &&
      m_ammPool.reserveXfg >= parameters::HEARTH_MIN_XFG_DEPTH * parameters::COIN) {
    // Fills are priced on the constant-product curve like any swap of their
    // size, against the reserves as earlier fills this block left them. They
    // used to execute at the pre-block spot price: up to the backstop cap that
    // beat the curve by more than the 1% fee, so alternating sell and buy
    // orders drained the pool a little every block. An order's limit holds
    // for its average price over the fill, before the fee.
    const uint64_t feeBps = parameters::HEARTH_FEE_BPS;
    const uint64_t feeDiv = parameters::HEARTH_FEE_DIVISOR;
    // Taker-fee split for this block's version (v11: 30% CD / 70% maker,
    // v12: 70% CD / 30% maker). The maker share stays with the LPs.
    const uint64_t cdSharePct = hearthCdSharePct(block.majorVersion);
    // Backstop volume cap: the lower of HEARTH_BACKSTOP_MAX_BPS (800 = 8×) of
    // the block's auction volume and 800 basis points (8%) of the pool's XFG
    // reserve. Self-crossed auction volume cannot lift it past the reserve
    // bound.
    const uint64_t reserveBound = static_cast<uint64_t>(
        ((uint128_t)m_ammPool.reserveXfg * parameters::HEARTH_BACKSTOP_MAX_BPS) / 10000);
    uint64_t backstopRemaining = reserveBound;
    if (auctionMatchedVolume > 0) {
      backstopRemaining = std::min<uint64_t>(reserveBound, static_cast<uint64_t>(std::min<uint128_t>(
          ((uint128_t)auctionMatchedVolume * parameters::HEARTH_BACKSTOP_MAX_BPS) / 100, UINT64_MAX)));
    }

    for (const Crypto::Hash& orderId : m_restingLimitOrders) {
      LimitDepositInfo& dep = m_limitDeposits.at(orderId);
      if (dep.targetPrice == 0 || backstopRemaining == 0) continue;
      const uint64_t spot = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
      if (spot == 0) continue;

      if (dep.side == 1) {
        // SELL_XFG: at least targetPrice HEAT per XFG.
        uint64_t fillXfg = std::min({dep.amount, backstopRemaining, m_ammPool.pendingXfg,
            ammLimitSellCapacity(m_ammPool.reserveXfg, m_ammPool.reserveHeat, dep.targetPrice)});
        uint64_t grossHeat = ammGetOutputAmount(fillXfg, m_ammPool.reserveXfg, m_ammPool.reserveHeat, 0);
        if (fillXfg > 0 && (uint128_t)grossHeat * parameters::COIN < (uint128_t)dep.targetPrice * fillXfg) {
          // The output's floor can cost the last atom of price.
          --fillXfg;
          grossHeat = ammGetOutputAmount(fillXfg, m_ammPool.reserveXfg, m_ammPool.reserveHeat, 0);
        }
        if (fillXfg == 0 || grossHeat == 0 ||
            (uint128_t)grossHeat * parameters::COIN < (uint128_t)dep.targetPrice * fillXfg) {
          continue;
        }
        backstopRemaining -= fillXfg;

        // Taker pays the 1% fee by receiving (div-bps)/div of gross.
        uint64_t heatPaid = static_cast<uint64_t>(
            ((uint128_t)grossHeat * (feeDiv - feeBps)) / feeDiv);
        uint64_t feeHeat = grossHeat - heatPaid;
        uint64_t cdFeeHeat = static_cast<uint64_t>(((uint128_t)feeHeat * cdSharePct) / 100);
        // Saturating add: an overflow must not abort the fill pass mid-way
        // (partial application would fork consensus).
        m_ammPool.cdHearthFeeAccumulator =
          (m_ammPool.cdHearthFeeAccumulator > UINT64_MAX - cdFeeHeat)
            ? UINT64_MAX : m_ammPool.cdHearthFeeAccumulator + cdFeeHeat;
        m_ammPool.pendingXfg -= fillXfg;
        m_ammPool.reserveXfg += fillXfg;
        m_ammPool.reserveHeat -= (heatPaid + cdFeeHeat);  // maker share stays with LPs
        dep.amount -= fillXfg;
        dep.proceedsHeat += heatPaid;

        OrderFillRecord rec;
        rec.orderId = orderId;
        rec.side = 1;
        rec.xfg = fillXfg;
        rec.heat = grossHeat;
        rec.feeHeat = cdFeeHeat;
        fillsThisBlock.push_back(rec);
        block.orderbookNumMatches++;
      } else {
        // BUY_XFG: at most targetPrice HEAT per XFG, paid from the escrowed
        // HEAT. grossXfg leaves the pool; the taker gets it less the 1% fee.
        const uint64_t budgetXfg = static_cast<uint64_t>(
            ((uint128_t)m_ammPool.reserveXfg * dep.amount) /
            ((uint128_t)m_ammPool.reserveHeat + dep.amount));
        uint64_t grossXfg = std::min({backstopRemaining, budgetXfg,
            ammLimitBuyCapacity(m_ammPool.reserveXfg, m_ammPool.reserveHeat, dep.targetPrice)});
        uint64_t heatCost = ammCostToTake(grossXfg, m_ammPool.reserveHeat, m_ammPool.reserveXfg);
        if (grossXfg > 0 && (heatCost > dep.amount ||
            (uint128_t)heatCost * parameters::COIN > (uint128_t)dep.targetPrice * grossXfg)) {
          // The cost's ceiling can cost the last atom of budget or price.
          --grossXfg;
          heatCost = ammCostToTake(grossXfg, m_ammPool.reserveHeat, m_ammPool.reserveXfg);
        }
        if (grossXfg == 0 || heatCost == 0 || heatCost > dep.amount || m_ammPool.pendingHeat < heatCost ||
            (uint128_t)heatCost * parameters::COIN > (uint128_t)dep.targetPrice * grossXfg) {
          continue;
        }
        backstopRemaining -= grossXfg;

        const uint64_t netXfg = static_cast<uint64_t>(
            ((uint128_t)grossXfg * (feeDiv - feeBps)) / feeDiv);
        const uint64_t feeXfg = grossXfg - netXfg;
        // The XFG CD share enters the HEAT accumulator at the TWAP of earlier
        // blocks, as a swap's does — once. It used to be added a second time,
        // which the reversal never undid and the epoch mint turned into
        // unbacked CD yield. With no TWAP yet it stays in the reserves.
        const uint64_t twap = hearthOraclePriceBefore(height);
        const uint64_t cdFeeXfg = twap == 0 ? 0 : static_cast<uint64_t>(
            ((uint128_t)feeXfg * cdSharePct) / 100);
        const uint64_t feeHeatEq = static_cast<uint64_t>(
            ((uint128_t)cdFeeXfg * twap) / parameters::COIN);
        m_ammPool.cdHearthFeeAccumulator =
          (m_ammPool.cdHearthFeeAccumulator > UINT64_MAX - feeHeatEq)
            ? UINT64_MAX : m_ammPool.cdHearthFeeAccumulator + feeHeatEq;
        m_cdFeeHeatFromXfg += feeHeatEq;

        m_ammPool.pendingHeat -= heatCost;
        m_ammPool.reserveXfg -= (netXfg + cdFeeXfg);  // maker share of the fee stays with LPs
        m_ammPool.reserveHeat += heatCost;
        dep.amount -= heatCost;
        dep.proceedsXfg += netXfg;

        OrderFillRecord rec;
        rec.orderId = orderId;
        rec.side = 0;
        rec.xfg = netXfg + cdFeeXfg;
        rec.heat = heatCost;
        rec.feeHeat = feeHeatEq;
        rec.netXfg = netXfg;
        fillsThisBlock.push_back(rec);
        block.orderbookNumMatches++;
      }
    }

  }

  if (!fillsThisBlock.empty()) {
    m_blockOrderFills.push_back({height, std::move(fillsThisBlock)});
    while (m_blockOrderFills.size() > MAX_ROLLBACK_HISTORY) {
      m_blockOrderFills.pop_front();
    }
  }

  // Write to block header
  block.orderbookClearingPrice = g_orderbookLastClearingPrice;
  block.orderbookDepthBidXfg = 0;
  block.orderbookDepthAskXfg = 0;

  for (const auto& level : g_orderbookMempool.getBidCurve(50)) {
    block.orderbookDepthBidXfg += static_cast<uint32_t>(level.depth / parameters::COIN);
  }
  for (const auto& level : g_orderbookMempool.getAskCurve(50)) {
    block.orderbookDepthAskXfg += static_cast<uint32_t>(level.depth / parameters::COIN);
  }

  if (!m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0) {
    // V11+: discovered price — the call-auction clearing price (last-price
    // semantics, bootstrap-seeded from the pool ratio). Mint TWAP reads this.
    block.hearthPoolRatio = g_orderbookLastClearingPrice;
  }
}

void CryptoNote::Blockchain::rebuildOrderbookFromUtxoSet(uint32_t height) {
  g_orderbookMempool.clear();
  const uint32_t auctionStart = callAuctionStartHeight();
  g_orderbookIsInBootstrap = height < auctionStart;
  g_orderbookBootstrapBlocksRemaining = g_orderbookIsInBootstrap ? auctionStart - height - 1 : 0;

  if (g_orderbookIsInBootstrap && g_orderbookBootstrapBlocksRemaining == 0) {
    g_orderbookIsInBootstrap = false;
  }

  // P2P offchain model: individual orders are re-gossiped on reconnect.
  // The mempool is seeded from the orderbook receipt in the most recent
  // settlement block. For now, bootstrap uses the empty mempool + pool orders.
  logger(INFO, BRIGHT_WHITE) << "Orderbook reset (p2p model). Orders will re-gossip on reconnect.";
}

  uint64_t CryptoNote::Blockchain::depositInterestAtHeight(size_t height) const
  {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_bankingIndex.depositInterestAtHeight(static_cast<BankingIndex::DepositHeight>(height));
  }

  uint64_t CryptoNote::Blockchain::getBurnedXfgAtHeight(size_t height) const
  {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_bankingIndex.getBurnedXfgAtHeight(static_cast<BankingIndex::DepositHeight>(height));
  }

  // --- Commitment Index Accessors ---

  std::optional<CryptoNote::CommitmentEntry> CryptoNote::Blockchain::getCommitmentByHash(const Crypto::Hash& commitment) const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.getByCommitment(commitment);
  }

  bool CryptoNote::Blockchain::hasCommitment(const Crypto::Hash& commitment) const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.hasCommitment(commitment);
  }

  size_t CryptoNote::Blockchain::getCommitmentCount() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.size();
  }

  size_t CryptoNote::Blockchain::getHeatCommitmentCount() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.heatCount();
  }

  size_t CryptoNote::Blockchain::getColdCommitmentCount() const {
    return 0;  // COLD deposit type removed
  }

  Crypto::Hash CryptoNote::Blockchain::getCommitmentMerkleRoot() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.computeMerkleRoot();
  }

  Crypto::Hash CryptoNote::Blockchain::getReleaseRegistryRoot() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_releaseRegistry.root();
  }

  size_t CryptoNote::Blockchain::getReleaseRegistryCount() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_releaseRegistry.count();
  }

  std::optional<CryptoNote::ReleaseRecord> CryptoNote::Blockchain::findRelease(const Crypto::Hash& contentHash) const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_releaseRegistry.findByContentHash(contentHash);
  }

  CryptoNote::ReleaseProof CryptoNote::Blockchain::getReleaseProof(const Crypto::Hash& contentHash) const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_releaseRegistry.proof(contentHash);
  }

  std::vector<Crypto::Hash> CryptoNote::Blockchain::getCommitmentMerkleProof(const Crypto::Hash& commitment) const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.getMerkleProof(commitment);
  }

  int64_t CryptoNote::Blockchain::getCommitmentLeafIndex(const Crypto::Hash& commitment) const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.getLeafIndex(commitment);
  }

  CryptoNote::CommitmentIndex::Height CryptoNote::Blockchain::getCommitmentHighestBlock() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.highestBlock();
  }

  std::vector<Crypto::Hash> CryptoNote::Blockchain::getCommitmentLeaves() const {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
    return m_commitmentIndex.getAllLeaves();
  }

  uint64_t CryptoNote::Blockchain::computeBankingFeesFromTransactions(const std::vector<Transaction>& txs, uint8_t blockMajorVersion) {
    // Banking fees go to miners. Fixed rate: 0.1% on HEAT commitments.
    uint64_t totalBankingFees = 0;
    for (const auto& tx : txs) {
      std::vector<TransactionExtraField> extraFields;
      if (!parseTransactionExtraAt(tx.extra, extraFields, blockMajorVersion)) continue;
      for (const auto& field : extraFields) {
        if (field.type() == typeid(TransactionExtraHeatCommitment)) {
          const auto& heat = boost::get<TransactionExtraHeatCommitment>(field);
          totalBankingFees += heat.amount / 1000;
        }
        // REMOVED: COLD deposit type (0xCD) — TransactionExtraSimpleCD no longer issued
        // else if (field.type() == typeid(TransactionExtraSimpleCD)) {
        //   const auto& cd = boost::get<TransactionExtraSimpleCD>(field);
        //   totalBankingFees += cd.amount / 1000;
        // }
      }
    }
    return totalBankingFees;
  }

  void CryptoNote::Blockchain::pushToBankingIndex(const BlockEntry &block, uint64_t interest)
  {
    int64_t deposit = 0;
    uint64_t permanentBurns = 0;  // Track permanent burns for ethereal_xfg
    // Reorg-undo journal for this block's alias register/release/transfer
    // mutations — popBlock replays these (in reverse) via applyAliasUndo.
    std::vector<AliasUndoOp> aliasUndoOps;

    logger(DEBUGGING) << "Processing block " << block.height << " for BankingIndex, current burned: " << m_bankingIndex.getBurnedXfgAmount();

    for (const auto &tx : block.transactions)
    {
      // Parse transaction extra to detect burn types (0X08 0xEF)
      std::vector<TransactionExtraField> extraFields;
      if (parseTransactionExtraAt(tx.tx.extra, extraFields, block.bl.majorVersion)) {
        logger(DEBUGGING, "Blockchain") << "Transaction " << getObjectHash(tx.tx)
                                 << " extra: Found " << extraFields.size() << " fields";
        for (size_t i = 0; i < extraFields.size(); ++i) {
          if (extraFields[i].type() == typeid(TransactionExtraAliasRegistration)) {
            logger(DEBUGGING, "Blockchain") << "  Field " << i << ": TransactionExtraAliasRegistration";
          } else if (extraFields[i].type() == typeid(TransactionExtraPublicKey)) {
            logger(DEBUGGING, "Blockchain") << "  Field " << i << ": TransactionExtraPublicKey";
          } else {
            logger(DEBUGGING, "Blockchain") << "  Field " << i << ": Unknown type";
          }
        }
        for (const auto& field : extraFields) {
          // XFG burns: the historical 0x08 tag and, from v11, HEAT mints —
          // which fed nothing before, though a mint is the main XFG burn.
          const uint64_t burned = bankedBurn(field, block.bl.majorVersion);
          if (burned > 0) {
            permanentBurns += static_cast<uint64_t>(
                ((uint128_t)burned * CryptoNote::parameters::MINT_BURN_EF_PCT) / 100);
            // Overall burn tally: 100% of the burn.
            m_bankingIndex.addTotalBurn(burned, block.height);
            uint64_t pwrShare = static_cast<uint64_t>(
                ((uint128_t)burned * CryptoNote::parameters::MINT_BURN_PWR_PCT) / 100);
            if (m_pwrBurnedXfgPendingHeat <= UINT64_MAX - pwrShare) {
              m_pwrBurnedXfgPendingHeat += pwrShare;
            } else {
              logger(ERROR, BRIGHT_RED) << "PWR balance overflow in HEAT burn routing";
            }
            logger(DEBUGGING) << "Detected XFG burn in block " << block.height << ": " << burned << " XFG";
          }
          // REMOVED: 0x08 commitment-entry indexing (STARK off-chain data
          // with chainID). The burn tally above stays — it is money
          // accounting for historical burns, not STARK data.
          // REMOVED: COLD deposit type (0xCD) — TransactionExtraSimpleCD no longer issued
          // else if (field.type() == typeid(TransactionExtraSimpleCD)) {
          //   const auto& coldCommit = boost::get<TransactionExtraSimpleCD>(field);
          //
          //   // Index the CD commitment for RPC queries
          //   Crypto::Hash txHash = getObjectHash(tx.tx);
          //   CommitmentEntry entry;
          //   entry.commitment = coldCommit.commitment;
          //   entry.txHash = txHash;
          //   entry.blockHeight = block.height;
          //   entry.amount = coldCommit.amount;
          //   entry.term = coldCommit.term;
          //   entry.type = CommitmentEntry::Type::COLD;
          //   entry.targetChainId = 1; // Default to ETH
          //   m_commitmentIndex.addCommitment(entry);
          //
          //   logger(DEBUGGING) << "CD commitment indexed: " << Common::podToHex(coldCommit.commitment)
          //                     << " amount=" << coldCommit.amount << " term=" << coldCommit.term;
          // }
          // REMOVED: 0xCB legacy bond registration and 0xCC bond claims.
          // No bond claims exist; new 0xCB/0xCC tags no longer parse.
          // Check for @ Alias Registration (0xEA)
          else if (!aliasTagsRefused(block.bl.majorVersion) && field.type() == typeid(TransactionExtraAliasRegistration)) {
            const auto& aliasReg = boost::get<TransactionExtraAliasRegistration>(field);

            if (aliasReg.isValid()) {
              // Network ID check: reject registrations whose networkId field is set but
              // does not match this chain's ID.  networkId == 0 means the field was
              // absent (legacy tx) and is always accepted for backward compatibility.
              // A non-zero mismatch means the tx was constructed for a different network
              // (e.g. testnet replay on mainnet) and must be rejected.
              const bool networkIdOk =
                  (aliasReg.networkId == 0) ||
                  m_currency.validateNetworkId(static_cast<uint64_t>(aliasReg.networkId));

              if (!networkIdOk) {
                logger(WARNING) << "@ Alias registration rejected in block " << block.height
                                << ": @" << aliasReg.alias
                                << " — networkId mismatch (got "
                                << aliasReg.networkId << ", expected "
                                << m_currency.getFuegoNetworkId() << ")";
              } else {
                // Fee enforcement: regular users (aliasType == 1) must pay ALIAS_REGISTRATION_FEE
                // to FUEGO_DEV_FUND_ADDRESS. Amount alone is insufficient — the destination must
                // also match, otherwise a self-transfer satisfies the amount check.
                // Reserved aliases (aliasType == 0) are exempt. Testnet always passes.
                bool feeOk = true;
                // From v11 the fee is burned and settlement already enforced it.
                if (!m_currency.isTestnet() && aliasReg.aliasType != 0 &&
                    block.bl.majorVersion < BLOCK_MAJOR_VERSION_11) {
                  bool feeOutputFound = false;
                  AccountPublicAddress devFundAddr;
                  bool devAddrParsed = m_currency.parseAccountAddressString(
                    std::string(CryptoNote::FUEGO_DEV_FUND_ADDRESS), devFundAddr);
                  Crypto::SecretKey devViewSecretKey;
                  bool devViewKeyParsed = devAddrParsed &&
                    Common::podFromHex(std::string(CryptoNote::FUEGO_DEV_FUND_VIEW_SECRET_KEY_HEX), devViewSecretKey);
                  if (devViewKeyParsed) {
                    // Real destination check: derive the one-time output key the dev
                    // fund's stealth address would receive at each output position
                    // (using ITS OWN view secret key, the same way the recipient
                    // wallet would) and compare against the actual output key. A
                    // self-paid output can never match this unless it happens to
                    // collide with the dev fund's derived key, which is
                    // computationally infeasible.
                    Crypto::PublicKey txPubKey = getTransactionPublicKeyFromExtra(tx.tx.extra);
                    Crypto::KeyDerivation derivation;
                    if (Crypto::generate_key_derivation(txPubKey, devViewSecretKey, derivation)) {
                      for (size_t outIdx = 0; outIdx < tx.tx.outputs.size(); ++outIdx) {
                        const auto& out = tx.tx.outputs[outIdx];
                        if (out.amount < parameters::ALIAS_REGISTRATION_FEE) continue;
                        const auto* keyOut = boost::get<KeyOutput>(&out.target);
                        if (!keyOut) continue;
                        Crypto::PublicKey expectedKey;
                        if (Crypto::derive_public_key(derivation, outIdx, devFundAddr.spendPublicKey, expectedKey) &&
                            expectedKey == keyOut->key) {
                          feeOutputFound = true;
                          break;
                        }
                      }
                    }
                  } else {
                    logger(WARNING) << "@ Could not parse FUEGO_DEV_FUND_ADDRESS or view key for fee check";
                  }
                  if (!feeOutputFound) {
                    logger(WARNING) << "@ Alias registration skipped in block " << block.height
                                    << ": @" << aliasReg.alias
                                    << " — missing ALIAS_REGISTRATION_FEE output to the dev fund ("
                                    << parameters::ALIAS_REGISTRATION_FEE << " atomic units)";
                    feeOk = false;
                  }
                }

                if (feeOk) {
                  AliasEntry aliasEntry;
                  aliasEntry.alias = aliasReg.alias;
                  aliasEntry.ownerAddress = aliasReg.ownerAddress;
                  aliasEntry.aliasHash = aliasReg.aliasHash;
                  aliasEntry.addressHash = aliasReg.addressHash;
                  aliasEntry.aliasType = aliasReg.aliasType;
                  aliasEntry.registeredBlock = block.height;

                  if (m_aliasIndex.registerAlias(aliasEntry)) {
                    AliasUndoOp undo;
                    undo.opType = 0;  // register -> undo removes it
                    undo.alias = aliasEntry.alias;
                    aliasUndoOps.push_back(undo);
                    logger(INFO) << "@ Alias registered in block " << block.height
                                 << ": @" << aliasReg.alias
                                 << " (type=" << static_cast<int>(aliasReg.aliasType) << ")";
                  } else {
                    logger(WARNING) << "@ Alias registration rejected in block " << block.height
                                    << ": @" << aliasReg.alias << " (duplicate or invalid)";
                  }
                }
              }
            }
          }
          // Check for @ Alias Release (0xEC)
          else if (!aliasTagsRefused(block.bl.majorVersion) && field.type() == typeid(TransactionExtraAliasRelease)) {
            const auto& aliasRel = boost::get<TransactionExtraAliasRelease>(field);
            const std::string rejection = aliasReleaseRejection(aliasRel, block.bl.majorVersion);
            const auto existingEntry = m_aliasIndex.getAliasByName(aliasRel.alias);
            if (!rejection.empty()) {
              logger(WARNING) << "@ Alias release rejected in block " << block.height << ": " << rejection;
            } else if (removeAlias(aliasRel.alias)) {
              AliasUndoOp undo;
              undo.opType = 1;  // release -> undo restores the prior entry
              undo.alias = aliasRel.alias;
              undo.priorEntry = *existingEntry;
              aliasUndoOps.push_back(undo);
              logger(INFO) << "@ Alias released in block " << block.height << ": @" << aliasRel.alias;
            } else {
              logger(WARNING) << "@ Alias release failed for @" << aliasRel.alias;
            }
          }
          // Check for @ Alias Transfer (0xED)
          else if (!aliasTagsRefused(block.bl.majorVersion) && field.type() == typeid(TransactionExtraAliasTransfer)) {
            const auto& aliasXfer = boost::get<TransactionExtraAliasTransfer>(field);
            const std::string rejection = aliasTransferRejection(aliasXfer, block.bl.majorVersion);
            const auto existingEntry = m_aliasIndex.getAliasByName(aliasXfer.alias);
            if (!rejection.empty()) {
              logger(WARNING) << "@ Alias transfer rejected in block " << block.height << ": " << rejection;
            } else if (replaceAliasOwnership(aliasXfer.alias, aliasXfer.newAddressHash, aliasXfer.newOwnerAddress)) {
              AliasUndoOp undo;
              undo.opType = 2;  // transfer -> undo restores prior owner
              undo.alias = aliasXfer.alias;
              undo.priorEntry = *existingEntry;
              aliasUndoOps.push_back(undo);
              logger(INFO) << "@ Alias transferred in block " << block.height << ": @" << aliasXfer.alias;
            } else {
              logger(WARNING) << "@ Alias transfer failed for @" << aliasXfer.alias;
            }
          }
        }
      }

      for (const auto &in : tx.tx.inputs)
      {
        if (in.type() == typeid(MultisignatureInput))
        {
          auto &multisign = boost::get<MultisignatureInput>(in);
          if (multisign.term > 0)
          {
            deposit -= multisign.amount;
          }
        }
        // Commitment withdrawals (ring-sig): reduce deposit balance
        else if (in.type() == typeid(TransactionInputCommitmentSpend))
        {
          deposit -= boost::get<TransactionInputCommitmentSpend>(in).amount;
        }
      }
      for (const auto &out : tx.tx.outputs)
      {
        if (out.target.type() == typeid(MultisignatureOutput))
        {
          auto &multisign = boost::get<MultisignatureOutput>(out.target);
          if (multisign.term > 0)
          {
            deposit += out.amount;
          }
        }
        // Commitment outputs: add to deposit balance (HEAT/FOREVER burns tracked separately)
        else if (const auto term = termOf(out.target))
        {
          if (*term != parameters::HEAT_TERM)
          {
            deposit += out.amount;
          }
        }
      }
    }

    // Push deposit tracking
    m_bankingIndex.pushBlock(deposit, interest);

    // Record this block's alias mutations for popBlock reversal.
    if (!aliasUndoOps.empty()) {
      m_aliasUndoLog.push_back({block.height, std::move(aliasUndoOps)});
      while (m_aliasUndoLog.size() > MAX_ROLLBACK_HISTORY) {
        m_aliasUndoLog.pop_front();
      }
    }

    // Add permanent burns to EternalFlame if any were found
    if (permanentBurns > 0) {
      m_bankingIndex.addForeverDeposit(permanentBurns, block.height);
      // Sync Currency from BankingIndex (single source of truth)
      const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());
      logger(INFO) << "Burn in block " << block.height << ": "
                   << m_currency.formatAmount(permanentBurns) << " XFG sent into the Ether";
    }
  }

bool CryptoNote::Blockchain::pushBlock(BlockEntry &block) {
  Crypto::Hash blockHash = get_block_hash(block.bl);

  m_blocks.push_back(block);
  m_blockIndex.push(blockHash);

  m_timestampIndex.add(block.bl.timestamp, blockHash);
  m_generatedTransactionsIndex.add(block.bl);

  assert(m_blockIndex.size() == m_blocks.size());

  return processBlockEpochWork(block.bl, block.height, blockHash, auntPolFeesInBlock(block));
}

void CryptoNote::Blockchain::recordEpochSnapshot(uint32_t height) {
  EpochStateSnapshot preEpoch;
  preEpoch.heatSupply = m_heatSupply;
  preEpoch.heatOnDeposit = m_heatOnDeposit;
  preEpoch.heatCdFeePool = m_heatCdFeePool;
  preEpoch.cdYieldPool = m_cdYieldPool;
  preEpoch.cdReserve = m_cdReserve;
  preEpoch.auntPolBalance = m_auntPolBalance;
  preEpoch.auntPolHearthHeatReserve = m_auntPolHearthHeatReserve;
  preEpoch.auntPolHearthXfgReserve = m_auntPolHearthXfgReserve;
  preEpoch.auntPolHearthReserve = m_auntPolHearthReserve;
  preEpoch.auntPolSwapFeeXfg = m_auntPolSwapFeeXfg;
  preEpoch.auntPolHearthPendingXfg = m_auntPolHearthPendingXfg;
  preEpoch.pwrHeatBalance = m_pwrHeatBalance;
  preEpoch.protocolLpShares = m_protocolLpShares;
  preEpoch.auntPolHearthYield = m_auntPolHearthYield;
  preEpoch.bootstrapRepaymentVault = m_bootstrapRepaymentVault;
  preEpoch.bootstrapRepaid = m_bootstrapRepaid;
  preEpoch.bonusVaultBalance = m_bonusVaultBalance;
  preEpoch.bonusVaultPendingXfg = m_bonusVaultPendingXfg;
  preEpoch.epochAuntPolFees = m_currentEpochAuntPolFees;
  preEpoch.totalAuntPolFeesCollected = m_totalAuntPolFeesCollected;
  preEpoch.auntPolFeeCarryXfg = m_auntPolFeeCarryXfg;
  preEpoch.pwrBurnedXfgPendingHeat = m_pwrBurnedXfgPendingHeat;
  preEpoch.twapAccumulatorLo = (uint64_t)(m_twapAccumulator & 0xFFFFFFFFFFFFFFFFULL);
  preEpoch.twapAccumulatorHi = (uint64_t)(m_twapAccumulator >> 64);
  preEpoch.twapBlockCount = m_twapBlockCount;
  preEpoch.ammReserveXfg = m_ammPool.reserveXfg;
  preEpoch.ammReserveHeat = m_ammPool.reserveHeat;
  preEpoch.ammTotalLpShares = m_ammPool.totalLpShares;
  preEpoch.feePoolBalance = m_feePoolBalance;
  preEpoch.cdHearthFeeAccumulator = m_ammPool.cdHearthFeeAccumulator;
  preEpoch.cdFeeHeatFromXfg = m_cdFeeHeatFromXfg;
  m_epochSnapshots.push_back({height, preEpoch});
}

void CryptoNote::Blockchain::trimFeeContributionHistory() {
  while (m_blockAuntPolFeeContributions.size() > MAX_ROLLBACK_HISTORY) m_blockAuntPolFeeContributions.pop_front();
  while (m_blockEpochDistributions.size() > MAX_ROLLBACK_HISTORY) m_blockEpochDistributions.pop_front();
}

uint64_t CryptoNote::Blockchain::auntPolFeesInBlock(const BlockEntry& block) const {
  if (block.bl.majorVersion < BLOCK_MAJOR_VERSION_11) return 0;
  uint64_t total = 0;
  for (size_t t = 1; t < block.transactions.size(); ++t) {
    const uint64_t amount = declaredAuntPolFee(block.transactions[t].tx);
    total = amount > UINT64_MAX - total ? UINT64_MAX : total + amount;
  }
  return total;
}

// v11+: the epoch's 0x1D fee XFG (plus any carry) is spent by AuntPoL on the
// Hearth curve instead of being burned for minted HEAT. The HEAT comes out of
// the pool reserve, so no HEAT is minted and no XFG is burned. It splits like
// the fee itself: CD yield / Bonus Vault. XFG the oracle band, the bootstrap
// or an empty pool does not allow carries to the next epoch.
bool CryptoNote::Blockchain::buyHeatWithAuntPolFees(uint64_t epochFees, uint64_t oraclePrice, uint32_t height,
                                                    const Crypto::Hash& blockHash, uint8_t majorVersion,
                                                    uint64_t& cdHeatBought) {
  cdHeatBought = 0;
  if (epochFees > UINT64_MAX - m_auntPolFeeCarryXfg) {
    logger(ERROR, BRIGHT_RED) << "AuntPoL fee carry overflow detected";
    return false;
  }
  const uint64_t available = m_auntPolFeeCarryXfg + epochFees;
  const bool inBootstrap = height < callAuctionStartHeight();
  const uint64_t spend = inBootstrap ? 0 : auntPolMaxFeeSpend(m_ammPool, available, oraclePrice);
  m_auntPolFeeCarryXfg = available - spend;
  if (spend == 0) return true;

  const uint64_t heatBought = ammGetOutputAmount(spend, m_ammPool.reserveXfg, m_ammPool.reserveHeat, 0);
  cdHeatBought = static_cast<uint64_t>(((uint128_t)heatBought * auntPolFeeCdSharePct(majorVersion)) / 100);
  const uint64_t bonusHeatBought = heatBought - cdHeatBought;
  if (m_heatCdFeePool > UINT64_MAX - cdHeatBought || m_feePoolBalance > UINT64_MAX - cdHeatBought ||
      m_bonusVaultBalance > UINT64_MAX - bonusHeatBought) {
    logger(ERROR, BRIGHT_RED) << "AuntPoL fee HEAT credit overflow detected";
    return false;
  }
  m_ammPool.reserveXfg += spend;
  m_ammPool.reserveHeat -= heatBought;
  m_heatCdFeePool += cdHeatBought;
  m_feePoolBalance += cdHeatBought;
  m_bonusVaultBalance += bonusHeatBought;
  if (cdHeatBought > 0) {
    m_vault.addUtxo((uint64_t(height) << 32) | (++m_vaultUtxoCounter), cdHeatBought, AssetType::HEAT,
                    VaultPartition::CD_APY_POOL, blockHash);
  }
  if (bonusHeatBought > 0) {
    m_vault.addUtxo((uint64_t(height) << 32) | (++m_vaultUtxoCounter), bonusHeatBought, AssetType::HEAT,
                    VaultPartition::BONUS_VAULT, blockHash);
  }
  logger(INFO) << "AuntPoL fee XFG " << m_currency.formatAmount(spend) << " bought "
               << m_currency.formatAmount(heatBought) << " HEAT on the Hearth curve ("
               << m_currency.formatAmount(cdHeatBought) << " CD yield, "
               << m_currency.formatAmount(bonusHeatBought) << " Bonus Vault), carry "
               << m_currency.formatAmount(m_auntPolFeeCarryXfg) << " XFG";
  return true;
}

bool CryptoNote::Blockchain::processBlockEpochWork(const Block& block, uint32_t height, const Crypto::Hash& blockHash,
                                                   uint64_t auntPolFees) {
  // Snapshot epoch accumulator before any per-block fee additions this push may make.
  // The delta is recorded so popBlock can reverse the contribution.
  uint64_t epochFeesBefore = m_currentEpochAuntPolFees;

  // Generate epoch report at epoch boundaries
  uint32_t newHeight = height;
  uint64_t epochDuration = m_currency.isTestnet()
      ? CryptoNote::parameters::TESTNET_EPOCH_DURATION_BLOCKS
      : CryptoNote::parameters::EPOCH_DURATION_BLOCKS;
  if (newHeight > 0 && newHeight % epochDuration == 0) {
    const uint64_t epochRate = hearthOraclePriceBefore(newHeight);
    // TODO(v13): auto-roll — currently disabled (CDs never enter CommitmentIndex,
    // so this path was a no-op). Re-enable when CD auto-roll is implemented.
#if 0
    size_t autoRolled = m_commitmentIndex.processAutoRolls(newHeight);
    if (autoRolled > 0) {
      logger(INFO) << "Auto-rolled " << autoRolled << " CD(s) at epoch boundary";
    }
#endif

    uint64_t epochNumber = newHeight / epochDuration;
    uint64_t epochStart = (epochNumber - 1) * epochDuration;
    uint64_t epochEnd = epochStart + epochDuration - 1;
    
    // Split ATOMIC SWAP fees by the block's own version: v11+ is 80% CD yield /
    // 20% Bonus Vault with no AuntPoL leg; pre-v11 replays 69/11/20.
    uint64_t epochSwapFees = m_currentEpochAuntPolFees;
    // v11+: CD APY denominator is CD-only HEAT still earning (m_heatOnDeposit),
    // not the total commitment-output pool (which includes mints, LP and pool
    // markers). CDs created in this boundary block start in the NEW epoch —
    // calculateCdInterest credits from creationHeight / D — so they take no
    // share of the epoch being closed and must not dilute its rate.
    uint64_t epochCdLocked = (block.majorVersion >= BLOCK_MAJOR_VERSION_11)
        ? ((m_heatOnDeposit >= m_blockCdCreatedHeat) ? (m_heatOnDeposit - m_blockCdCreatedHeat) : 0)
        : m_totalCdLocked;
    // v11+: the fees are spent on the Hearth curve below, not burn-minted.
    uint64_t cdHeatBought = 0;
    if (block.majorVersion >= BLOCK_MAJOR_VERSION_11 &&
        !buyHeatWithAuntPolFees(epochSwapFees, hearthBuyOraclePriceBefore(newHeight), newHeight, blockHash, block.majorVersion, cdHeatBought)) {
      return false;
    }
    const uint64_t burnMintedFees = (block.majorVersion >= BLOCK_MAJOR_VERSION_11) ? 0 : epochSwapFees;
    uint64_t cdShare =
        (burnMintedFees * CryptoNote::auntPolFeeCdSharePct(block.majorVersion)) / 100;
    uint64_t bonusVaultShare =
        (burnMintedFees * CryptoNote::auntPolFeeBonusVaultPct(block.majorVersion)) / 100;
    uint64_t auntPolHearthShare =
        (burnMintedFees * CryptoNote::auntPolFeeHearthLegSharePct(block.majorVersion)) / 100;

    // Route bonus vault share. v11+: the vault pays HEAT-denominated CD loyalty
    // bonuses, so the XFG share converts to HEAT at the pool rate and the
    // consumed XFG is burned 50/50 (EF/PWR) like every other fee conversion.
    // Pre-v12: raw XFG counter (legacy behavior).
    if (bonusVaultShare > 0) {
      if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
        uint64_t epochBonusHeatTotal = 0;
        uint64_t bonusHeat = 0;
        if (!m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
          uint64_t poolRate = epochRate;
          if (poolRate > 0) {
            bonusHeat = static_cast<uint64_t>(
                ((uint128_t)bonusVaultShare * poolRate) / parameters::COIN);
          }
        }
        if (bonusHeat > 0) {
          if (m_bonusVaultBalance > UINT64_MAX - bonusHeat) {
            logger(ERROR, BRIGHT_RED) << "Bonus vault balance overflow detected";
            return false;
          }
          m_bonusVaultBalance += bonusHeat;
          epochBonusHeatTotal += bonusHeat;
          uint64_t efShare = (bonusVaultShare * CryptoNote::parameters::MINT_BURN_EF_PCT) / 100;
          uint64_t pwrShare = (bonusVaultShare * CryptoNote::parameters::MINT_BURN_PWR_PCT) / 100;
          m_bankingIndex.addForeverDeposit(efShare, newHeight);
          m_bankingIndex.addTotalBurn(bonusVaultShare, newHeight);
          const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());
          if (m_pwrBurnedXfgPendingHeat > UINT64_MAX - pwrShare) {
            logger(ERROR, BRIGHT_RED) << "PWR balance overflow detected";
            return false;
          }
          m_pwrBurnedXfgPendingHeat += pwrShare;
          logger(INFO) << "Bonus vault +" << bonusHeat << " HEAT (converted from "
                       << bonusVaultShare << " XFG | " << efShare << " → EF | "
                       << pwrShare << " → PWR) (epoch " << epochNumber << ")";
        } else if (m_bonusVaultPendingXfg > UINT64_MAX - bonusVaultShare) {
          logger(ERROR, BRIGHT_RED) << "Bonus vault pending XFG overflow detected";
          return false;
        } else {
          // No pool rate: hold the XFG for conversion at a later epoch.
          m_bonusVaultPendingXfg += bonusVaultShare;
        }
        // Convert any previously deferred XFG when a rate is now available.
        if (m_bonusVaultPendingXfg > 0 && !m_ammPool.isEmpty() &&
            m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
          uint64_t poolRate = epochRate;
          if (poolRate > 0) {
            uint64_t deferredHeat = static_cast<uint64_t>(
                ((uint128_t)m_bonusVaultPendingXfg * poolRate) / parameters::COIN);
            if (deferredHeat > 0) {
              if (m_bonusVaultBalance > UINT64_MAX - deferredHeat) {
                logger(ERROR, BRIGHT_RED) << "Bonus vault balance overflow detected";
                return false;
              }
              m_bonusVaultBalance += deferredHeat;
              epochBonusHeatTotal += deferredHeat;
              uint64_t efShare = (m_bonusVaultPendingXfg * CryptoNote::parameters::MINT_BURN_EF_PCT) / 100;
              uint64_t pwrShare = (m_bonusVaultPendingXfg * CryptoNote::parameters::MINT_BURN_PWR_PCT) / 100;
              m_bankingIndex.addForeverDeposit(efShare, newHeight);
              m_bankingIndex.addTotalBurn(m_bonusVaultPendingXfg, newHeight);
              const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());
              if (m_pwrBurnedXfgPendingHeat > UINT64_MAX - pwrShare) {
                logger(ERROR, BRIGHT_RED) << "PWR balance overflow detected";
                return false;
              }
              m_pwrBurnedXfgPendingHeat += pwrShare;
              m_bonusVaultPendingXfg = 0;
              logger(INFO) << "Bonus vault deferred conversion: +" << deferredHeat
                           << " HEAT from " << (efShare + pwrShare) << " XFG burned";
            }
          }
        }
        // v11+: mint the epoch's realized BV inflow as a real BONUS_VAULT
        // UTXO. The vault funds the lean-epoch yield floor (calculateCdBonus);
        // claims draw from this partition, so payouts never exceed inflows.
        if (epochBonusHeatTotal > 0) {
          uint64_t bvI = (uint64_t(newHeight) << 32) | (++m_vaultUtxoCounter);
          m_vault.addUtxo(bvI, epochBonusHeatTotal, AssetType::HEAT,
                          VaultPartition::BONUS_VAULT, blockHash);
          logger(INFO) << "Bonus vault (epoch " << epochNumber << "): +"
                       << epochBonusHeatTotal << " HEAT UTXO";
        }
      } else {
        if (m_bonusVaultBalance > UINT64_MAX - bonusVaultShare) {
          logger(ERROR, BRIGHT_RED) << "Bonus vault balance overflow detected";
          return false;
        }
        m_bonusVaultBalance += bonusVaultShare;
        logger(INFO) << "Bonus vault +" << bonusVaultShare << " (epoch " << epochNumber << ")";
      }
    }

    // Full CD share goes to regular CDs (legacy bonds removed — no split).
    uint64_t regularCdShare = cdShare;
    // v11+: claims are denominated in HEAT atomics, so the recorded rate must be
    // HEAT-denominated too — convert the XFG fee share at the pool rate once,
    // here. If no rate is available the share defers (rate 0 for this epoch;
    // the XFG value stays in m_cdYieldPool until a later epoch prices it).
    //
    // The numerator must price exactly what the v11 mint below converts: this
    // epoch's share PLUS anything deferred in m_cdYieldPool (it holds only
    // deferred XFG here — every epoch with a rate converts it to zero). Pricing
    // only this epoch's share minted the deferred value into CD_APY_POOL where
    // no rate ever paid it out. The deferred epochs recorded a zero rate, so
    // their value is credited to the CDs locked now; CDs run at least
    // DEPOSIT_MIN_TERM, so those are largely the same holders. Rewriting the
    // deferred epochs' rates instead would need a reorg undo for past entries.
    uint64_t regularCdShareHeat = regularCdShare;
    if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
      regularCdShareHeat = 0;
      if (!m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
        uint64_t poolRate = epochRate;
        if (poolRate > 0) {
          const uint128_t pricedXfg = (uint128_t)regularCdShare + m_cdYieldPool;
          const uint128_t pricedHeat = (pricedXfg * poolRate) / parameters::COIN;
          regularCdShareHeat = (pricedHeat > UINT64_MAX) ? UINT64_MAX
              : static_cast<uint64_t>(pricedHeat);
        }
      }
      regularCdShareHeat = (regularCdShareHeat > UINT64_MAX - cdHeatBought) ? UINT64_MAX
          : regularCdShareHeat + cdHeatBought;
      // Hearth flat-fee HEAT is already HEAT-denominated; add directly so it
      // reaches the epoch rate numerator and CDs receive credit for it.
      if (m_ammPool.cdHearthFeeAccumulator > 0 &&
          regularCdShareHeat <= UINT64_MAX - m_ammPool.cdHearthFeeAccumulator) {
        regularCdShareHeat += m_ammPool.cdHearthFeeAccumulator;
      }
    }
    uint64_t epochFeeRate = 0;
    if (epochCdLocked > 0 && regularCdShareHeat > 0) {
      epochFeeRate = static_cast<uint64_t>(
          (uint128_t)regularCdShareHeat * CryptoNote::parameters::FEE_POOL_RATE_PRECISION / epochCdLocked);
    }

    // Store under the epoch these fees were actually EARNED in. At a boundary
    // block h (h % D == 0) epochNumber = h/D, but the settled fees accrued over
    // [(epochNumber-1)*D, +D-1] — epochStart/epochEnd above say so explicitly.
    // calculateCdInterest reads getEpochFeeRate(e) for e = height/D, so
    // recording under epochNumber credited every CD with the PREVIOUS epoch's
    // rate: a deposit was paid on fees generated before it existed, and the
    // final epoch's fees reached nobody. The rate value is correct for
    // epochNumber-1 (its numerator is that epoch's fees and its denominator the
    // CDs locked at its close); only the index was wrong.
    uint64_t feeRateEpoch = (epochNumber > 0) ? (epochNumber - 1) : 0;
    m_commitmentIndex.recordEpochFeeRate(feeRateEpoch, epochFeeRate, regularCdShareHeat, epochCdLocked);

    // CDs whose last credited epoch was the one just closed stop earning now.
    // The schedule entry is kept: popBlock restores m_heatOnDeposit from the
    // pre-block snapshot, and a replacement block at this height needs the
    // entry to drop the same CDs again.
    {
      auto expIt = m_cdExpiryByEpoch.find(feeRateEpoch);
      if (expIt != m_cdExpiryByEpoch.end()) {
        m_heatOnDeposit = (m_heatOnDeposit >= expIt->second) ? (m_heatOnDeposit - expIt->second) : 0;
      }
    }

    // Cumulative accounting
    m_totalAuntPolFeesCollected += epochSwapFees;

    // Route the AuntPoL share of atomic swap fees to GENERAL_RESERVE (counter
    // XFG). The share is 0 from v11, so this only runs on pre-v11 replay; the
    // counter and this branch stay so those blocks reverse correctly.
    if (auntPolHearthShare > 0) {
      if (m_auntPolHearthPendingXfg > UINT64_MAX - auntPolHearthShare) {
        logger(ERROR, BRIGHT_RED) << "AuntPoLHearth counter XFG overflow detected";
        return false;
      }
      m_auntPolHearthPendingXfg += auntPolHearthShare;
    }

    // V11+: the AuntPoL leg of swap fees is retired (auntPolFeeHearthLegSharePct
    // == 0), so swap fees no longer accrue to m_auntPolHearthPendingXfg. The
    // mint premium is the AuntPoL source instead: it credits BOTH legs at
    // connect (premiumXfg to this XFG counter, premiumHeat to
    // m_auntPolHearthHeatReserve), and the AuntPoLHearth pairs them at the
    // pool ratio. The CD pool keeps its direct sources (80% swap share
    // conversion + the Hearth CD share, 30% at v11 / 70% at v12). Pre-v11
    // keeps the legacy half-convert path.
    if (block.majorVersion < BLOCK_MAJOR_VERSION_11 && m_auntPolHearthPendingXfg > 0) {
      uint64_t convertAmount = (m_auntPolHearthPendingXfg * CryptoNote::parameters::GENERAL_RESERVE_EPOCH_CONVERT_PCT) / 100;
      if (convertAmount > 0) {
        uint64_t heatConverted = convertAmount;
        if (!m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
          if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
            uint64_t poolRate = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
            if (poolRate > 0) {
              heatConverted = static_cast<uint64_t>(
                  ((uint128_t)convertAmount * poolRate) / parameters::COIN);
            }
          } else {
            FixedPoint64 poolRate = FixedPoint64::fromRatio(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
            if (!poolRate.isZero()) {
              FixedPoint64 xfgFp = FixedPoint64::fromUint64(convertAmount);
              FixedPoint64 heatFp = xfgFp.div(poolRate);
              heatConverted = heatFp.toUint64();
            }
          }
        }
        if (heatConverted > 0 && m_heatSupply <= UINT64_MAX - heatConverted) {
          m_heatSupply += heatConverted;
          uint64_t vI = (uint64_t(newHeight) << 32) | (++m_vaultUtxoCounter);
          m_vault.addUtxo(vI, heatConverted, AssetType::HEAT,
                          VaultPartition::CD_APY_POOL, blockHash);
          // Burn the consumed XFG: 50% → EF, 50% → PWR
          uint64_t efShare = (convertAmount * CryptoNote::parameters::MINT_BURN_EF_PCT) / 100;
          uint64_t pwrShare = (convertAmount * CryptoNote::parameters::MINT_BURN_PWR_PCT) / 100;
          m_bankingIndex.addForeverDeposit(efShare, newHeight);
          m_bankingIndex.addTotalBurn(convertAmount, newHeight);
          const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());
          if (m_pwrBurnedXfgPendingHeat > UINT64_MAX - pwrShare) {
            logger(ERROR, BRIGHT_RED) << "PWR balance overflow detected";
            return false;
          }
          m_pwrBurnedXfgPendingHeat += pwrShare;
          m_auntPolHearthPendingXfg -= convertAmount;
          logger(INFO) << "GENERAL_RESERVE → HEAT CD_APY_POOL (epoch " << epochNumber << "): "
                       << m_currency.formatAmount(heatConverted) << " HEAT minted | "
                       << m_currency.formatAmount(efShare) << " XFG → EF | "
                       << m_currency.formatAmount(pwrShare) << " XFG → PWR";
        }
      }
    }

    // AuntPoLHearth: the protocol's own Hearth LP position, funded from
    // BOTH assets WITHOUT cross-conversion and WITHOUT imbalanced deposits:
    //   XFG: the AuntPoLHearth counter (AuntPoL fee share + XFG donations).
    //   HEAT: the AuntPoLHearth HEAT reserve (mint premiums + HEAT donations/fees).
    // A deposit only happens when both legs can be paired AT the pool ratio
    // (x/h = reserveXfg/reserveHeat) — balanced mints earn fair pro-rata
    // shares (no single-sided over-credit, no LP dilution). The excess leg
    // carries to the next epoch until the other side catches up. Yield
    // compounds inside the reserves and counts toward bootstrap repayment
    // via getAuntPolHearthValue() (both legs, actual amounts).
    if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
      // v11: the mint premium funds both legs — its withheld XFG in
      // m_auntPolHearthPendingXfg, the HEAT it buys in m_auntPolHearthHeatReserve.
      // v12+: the CD creation fee funds the XFG leg and the premium only the
      // HEAT leg. The PWR is never spent to pair AuntPoLHearth.
      const uint64_t availXfg = m_auntPolHearthPendingXfg;
      const uint64_t availHeat = m_auntPolHearthHeatReserve;
      uint64_t depositXfg = 0;
      uint64_t depositHeat = 0;
      if (!m_ammPool.isEmpty() && m_ammPool.totalLpShares > 0 &&
          availXfg > 0 && availHeat > 0 &&
          m_ammPool.reserveXfg > 0 && m_ammPool.reserveHeat > 0 &&
          spotNearOracle(ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat), epochRate)) {
        // x/h = reserveXfg/reserveHeat → x = h × reserveXfg / reserveHeat.
        uint64_t hFromX = static_cast<uint64_t>(
            ((uint128_t)availXfg * m_ammPool.reserveHeat) / m_ammPool.reserveXfg);
        if (hFromX <= availHeat) {
          depositXfg = availXfg;                 // XFG-limited
          depositHeat = hFromX;
        } else {
          depositHeat = availHeat;               // HEAT-limited
          depositXfg = static_cast<uint64_t>(
              ((uint128_t)availHeat * m_ammPool.reserveXfg) / m_ammPool.reserveHeat);
        }
        if (depositXfg > 0 && depositHeat > 0) {
          uint64_t shares = ammMintLpShares(depositXfg, depositHeat,
              m_ammPool.totalLpShares, m_ammPool.reserveXfg, m_ammPool.reserveHeat);
          if (shares > 0) {
            m_ammPool.reserveXfg += depositXfg;
            m_ammPool.reserveHeat += depositHeat;
            m_ammPool.totalLpShares += shares;
            m_protocolLpShares += shares;
            m_auntPolHearthPendingXfg -= depositXfg;
            m_auntPolHearthHeatReserve -= depositHeat;
            m_auntPolHearthReserve += depositXfg;
            uint64_t lpVIdx = (uint64_t(newHeight) << 32) | (++m_vaultUtxoCounter);
            m_vault.addUtxo(lpVIdx, depositXfg, AssetType::XFG,
                            VaultPartition::LP_RESERVE, blockHash);
            logger(INFO) << "AuntPoLHearth: +" << m_currency.formatAmount(depositXfg)
                         << " XFG + " << m_currency.formatAmount(depositHeat)
                         << " HEAT (ratio-paired) → " << shares << " protocol LP shares";
          }
        }
      }
      // shares == 0 or unpaired excess: counters carry to the next epoch
      // (never silently dropped).
    } else {
      // Legacy pre-v11: half-convert XFG to HEAT at pool rate for a balanced
      // deposit (bit-identical to baseline).
      if (m_auntPolHearthPendingXfg > 0 && !m_ammPool.isEmpty()
          && m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
        uint64_t lpXfg = m_auntPolHearthPendingXfg;
        uint64_t lpHeat = lpXfg;
        FixedPoint64 poolRate = FixedPoint64::fromRatio(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
        if (!poolRate.isZero()) {
          FixedPoint64 halfFp = FixedPoint64::fromUint64(lpXfg / 2);
          lpHeat = halfFp.div(poolRate).toUint64();
        }
        uint64_t lpShares = ammMintLpShares(lpXfg / 2, lpHeat,
            m_ammPool.totalLpShares, m_ammPool.reserveXfg, m_ammPool.reserveHeat);
        if (lpShares > 0) {
          m_ammPool.reserveXfg += lpXfg / 2;
          m_ammPool.reserveHeat += lpHeat;
          m_ammPool.totalLpShares += lpShares;
          m_protocolLpShares += lpShares;
          m_auntPolHearthReserve += lpXfg / 2;
          uint64_t lpVIdx = (uint64_t(newHeight) << 32) | (++m_vaultUtxoCounter);
          m_vault.addUtxo(lpVIdx, lpXfg / 2, AssetType::XFG,
                          VaultPartition::LP_RESERVE, blockHash);
          logger(INFO) << "GENERAL_RESERVE → Hearth LP (epoch " << epochNumber << "): "
                       << m_currency.formatAmount(lpXfg / 2) << " XFG + "
                       << m_currency.formatAmount(lpHeat) << " HEAT → "
                       << lpShares << " LP shares"
                       << " [vault LP_RESERVE UTXO " << lpVIdx << "]";
          m_auntPolHearthPendingXfg = 0;
        }
      }
    }

    // PWR collateral conversion: every 8 epochs, convert 50% of XFG → HEAT (counter only, no burn).
    // Converted HEAT stays in PWR as off-chain protocol collateral.
    // TODO(Phase 2): re-enable when collateral demand justifies it — keep PWR in XFG until then.
    // When re-enabled, converted XFG is permanently retired from total supply (m_permanentlyBurned).
    if (false && epochNumber > 0 && epochNumber % CryptoNote::parameters::AUNTPOL_COUNTER_XFG_MINT_EPOCH_INTERVAL == 0) {
      if (m_pwrBurnedXfgPendingHeat > 0) {
        uint64_t xfgToConvert = m_pwrBurnedXfgPendingHeat / 2;
        uint64_t heatConverted = xfgToConvert;
        if (!m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
          if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
            uint64_t poolRate = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
            if (poolRate > 0) {
              heatConverted = static_cast<uint64_t>(
                  ((uint128_t)xfgToConvert * poolRate) / parameters::COIN);
            }
          } else {
            FixedPoint64 poolRate = FixedPoint64::fromRatio(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
            if (!poolRate.isZero()) {
              FixedPoint64 xfgFp = FixedPoint64::fromUint64(xfgToConvert);
              FixedPoint64 heatFp = xfgFp.div(poolRate);
              heatConverted = heatFp.toUint64();
            }
          }
        }
        if (heatConverted > 0) {
          if (m_pwrHeatBalance > UINT64_MAX - heatConverted) {
            logger(ERROR, BRIGHT_RED) << "PWR HEAT balance overflow detected";
            return false;
          }
          m_pwrHeatBalance += heatConverted;
          m_pwrBurnedXfgPendingHeat -= xfgToConvert;
          // Permanent retirement: PWR XFG removed from total supply when converted to HEAT.
          // Not used in baseReward (ethereal only) — display/cap only.
          m_bankingIndex.addPermanentBurn(xfgToConvert, newHeight);
          logger(INFO) << "PWR collateral conversion (epoch " << epochNumber << "): "
                       << m_currency.formatAmount(xfgToConvert) << " XFG → "
                       << m_currency.formatAmount(heatConverted) << " HEAT (counter, permanently retired)";
        }
      }
    }

    // Route regular CD share: 100% to yield pool for HⲶ∆T minting.
    if (m_cdYieldPool > UINT64_MAX - regularCdShare) {
      logger(ERROR, BRIGHT_RED) << "CD yield pool overflow detected";
      return false;
    }
    m_cdYieldPool += regularCdShare;

    // CD yield: mint HⲶ∆T from swap-fee aggregate demand for CD-holder payout.
    // 100% mint, 0% pool buyback. No phantom XFG ever enters the AMM pool.
    if (block.majorVersion < BLOCK_MAJOR_VERSION_11) {
      // Legacy pre-v11: Hearth fee accumulator drains into m_cdYieldPool (XFG units).
      if (m_ammPool.cdHearthFeeAccumulator > 0) {
        if (m_cdYieldPool > UINT64_MAX - m_ammPool.cdHearthFeeAccumulator) {
          logger(ERROR, BRIGHT_RED) << "CD yield pool overflow on Hearth fee";
          return false;
        }
        m_cdYieldPool += m_ammPool.cdHearthFeeAccumulator;
        logger(INFO) << "CD yield pool ← Hearth flat fee: " << m_ammPool.cdHearthFeeAccumulator;
        m_ammPool.cdHearthFeeAccumulator = 0;
      }
      if (m_cdYieldPool > 0) {
        uint64_t heatMinted = m_cdYieldPool;
        if (!m_ammPool.isEmpty() && m_ammPool.reserveHeat > 0 && m_ammPool.reserveXfg > 0) {
          FixedPoint64 poolRate = FixedPoint64::fromRatio(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
          if (!poolRate.isZero()) {
            FixedPoint64 xfgFp = FixedPoint64::fromUint64(m_cdYieldPool);
            FixedPoint64 heatFp = xfgFp.div(poolRate);
            heatMinted = heatFp.toUint64();
          }
        }
        if (heatMinted > 0 && m_heatSupply <= UINT64_MAX - heatMinted) {
          m_heatSupply += heatMinted;
          m_heatCdFeePool += heatMinted;
          if (m_currency.isTestnet() && m_feePoolBalance <= UINT64_MAX - heatMinted)
            m_feePoolBalance += heatMinted;
          uint64_t vI = (uint64_t(newHeight) << 32) | (++m_vaultUtxoCounter);
          m_vault.addUtxo(vI, heatMinted, AssetType::HEAT,
                          VaultPartition::CD_APY_POOL, blockHash);
        }
        m_cdYieldPool = 0;
      }
    } else {
      // V11+: m_cdYieldPool is XFG-denominated (swap fees); cdHearthFeeAccumulator is
      // HEAT-denominated (value already debited from LP reserves at settlement).
      uint64_t heatMinted = 0;
      if (m_cdYieldPool > 0) {
        // Convert XFG-denominated fees at the oracle price of the blocks below
        // this one, never the live spot: epoch work runs after the block's
        // transactions settle, so the live spot let a swap in the closing block
        // set the rate that prices this mint. With no oracle price yet, defer to
        // the next epoch — never mint 1:1 across units. The consumed XFG is
        // burned 50/50 (EF/PWR) like every other fee conversion.
        {
          const uint64_t poolRate = epochRate;
          if (poolRate > 0) {
            heatMinted = static_cast<uint64_t>(
                ((uint128_t)m_cdYieldPool * poolRate) / parameters::COIN);
            uint64_t efShare = (m_cdYieldPool * CryptoNote::parameters::MINT_BURN_EF_PCT) / 100;
            uint64_t pwrShare = (m_cdYieldPool * CryptoNote::parameters::MINT_BURN_PWR_PCT) / 100;
            m_bankingIndex.addForeverDeposit(efShare, newHeight);
            m_bankingIndex.addTotalBurn(m_cdYieldPool, newHeight);
            const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());
             if (m_pwrBurnedXfgPendingHeat > UINT64_MAX - pwrShare) {
              logger(ERROR, BRIGHT_RED) << "PWR balance overflow detected";
              return false;
            }
             m_pwrBurnedXfgPendingHeat += pwrShare;
            logger(INFO) << "CD yield conversion: " << m_currency.formatAmount(m_cdYieldPool)
                         << " XFG burned (" << m_currency.formatAmount(efShare) << " → EF | "
                         << m_currency.formatAmount(pwrShare) << " → PWR) → "
                         << m_currency.formatAmount(heatMinted) << " HEAT";
            m_cdYieldPool = 0;
          }
        }
      }
      if (heatMinted > 0 || m_ammPool.cdHearthFeeAccumulator > 0) {
        if (heatMinted > UINT64_MAX - m_ammPool.cdHearthFeeAccumulator) {
          logger(ERROR, BRIGHT_RED) << "CD yield mint overflow";
          return false;
        }
        const uint64_t newHeat = heatMinted + std::min(m_cdFeeHeatFromXfg, m_ammPool.cdHearthFeeAccumulator);
        heatMinted += m_ammPool.cdHearthFeeAccumulator;
        if (heatMinted > 0 && m_heatSupply <= UINT64_MAX - heatMinted) {
          m_heatSupply += newHeat;
          m_heatCdFeePool += heatMinted;
          // Credit fee pool so the F-001 caps allow CD interest claims.
          // Pool and claims are denominated in the same units (HEAT atomics).
          if (m_feePoolBalance > UINT64_MAX - heatMinted) {
            logger(ERROR, BRIGHT_RED) << "Fee pool overflow detected";
            return false;
          }
          m_feePoolBalance += heatMinted;
          uint64_t vI = (uint64_t(newHeight) << 32) | (++m_vaultUtxoCounter);
          m_vault.addUtxo(vI, heatMinted, AssetType::HEAT,
                          VaultPartition::CD_APY_POOL, blockHash);
          // Consumed only when the mint actually landed. Zeroing it after the
          // supply guard skipped the mint destroyed the accrued fee outright;
          // the AuntPoLHearth counters carry unpaired excess forward for the same
          // reason.
          m_ammPool.cdHearthFeeAccumulator = 0;
          m_cdFeeHeatFromXfg = 0;
        }
      }
    }

    // AuntPoLHearth yield: no longer needed — fees auto-compound into reserves.
    // The protocol's LP shares appreciate proportionally with all other LPs.
    // No separate drain required.

    // Bootstrap repayment (v11+): the AuntPoLHearth provisions the
    // protocol's own Hearth LP position from the AuntPoL fee share. Its value
    // compounds inside the reserves; repayment is complete once the AuntPoLHearth's
    // owned reserves (BOTH legs, actual amounts) cover the seed:
    //   bootstrapRepaid ⇔ owned.xfg ≥ owed.xfg && owned.heat ≥ owed.heat
    if (block.majorVersion >= BLOCK_MAJOR_VERSION_11 &&
        !m_bootstrapRepaid && (m_bootstrapXfgOwed > 0 || m_bootstrapHeatOwed > 0)) {
      auto owned = getAuntPolHearthValue();
      if (owned.xfg >= m_bootstrapXfgOwed && owned.heat >= m_bootstrapHeatOwed) {
        m_bootstrapRepaid = true;
        logger(INFO) << "=== Bootstrap liquidity repaid: AuntPoLHearth-owned LP reserves "
                     << m_currency.formatAmount(owned.xfg) << " XFG + "
                     << m_currency.formatAmount(owned.heat) << " HEAT ≥ owed "
                     << m_currency.formatAmount(m_bootstrapXfgOwed) << " XFG + "
                     << m_currency.formatAmount(m_bootstrapHeatOwed) << " HEAT ===";
      }
    }

    // Record the full epoch accumulator as this block's contribution before resetting.
    // popBlock will subtract this value and pop the matching m_epochFeeRates entry.
    m_blockAuntPolFeeContributions.push_back(epochSwapFees);
    m_blockEpochDistributions.push_back({auntPolHearthShare, 0});
    trimFeeContributionHistory();
    while (m_epochSnapshots.size() > MAX_ROLLBACK_HISTORY)
      m_epochSnapshots.pop_front();

    // Reset epoch accumulator for next epoch
    m_currentEpochAuntPolFees = 0;
    // Also reset epochFeesBefore so the non-epoch path below records a zero delta.
    epochFeesBefore = 0;

    EpochReport report = m_commitmentIndex.generateEpochReport(
        epochNumber, epochStart, epochEnd, newHeight);

    // Fill in fee pool fields
    report.swapFeesCollected = epochSwapFees;
    report.totalCdLockedAtStart = epochCdLocked;
    report.feeRateFixedPoint = epochFeeRate;
    report.auntPolBalance = m_auntPolBalance;
    report.rolloverVaultBalance = 0;
    report.totalBurnedXfg = m_bankingIndex.getBurnedXfgAmount();
    report.totalEternalFlame = m_bankingIndex.getBurnedXfgAmount() * CryptoNote::parameters::MINT_BURN_EF_PCT / 100;
    report.pwrBurnedXfgPendingHeat = m_pwrBurnedXfgPendingHeat;
    m_commitmentIndex.storeEpochReport(report);
    logger(INFO) << "=== Epoch " << epochNumber << " Report ==="
                 << " blocks=" << epochStart << "-" << epochEnd
                 << " swapFees=" << epochSwapFees
                 << " cdShare("
                 << CryptoNote::auntPolFeeCdSharePct(block.majorVersion)
                 << "%)=" << cdShare
                 << " auntPolHearthShare("
                 << CryptoNote::auntPolFeeHearthLegSharePct(block.majorVersion)
                 << "%)=" << auntPolHearthShare
                 << " auntPolBal=" << m_auntPolBalance
                 << " feePoolBal=" << m_feePoolBalance
                 << " cdLocked=" << epochCdLocked
                 << " feeRate=" << epochFeeRate
                 << " burnedXfg=" << m_bankingIndex.getBurnedXfgAmount()
                 << " eternalFlame=" << m_bankingIndex.getBurnedXfgAmount() * CryptoNote::parameters::MINT_BURN_EF_PCT / 100
                  << " pwrBurnedXfgPendingHeat=" << m_pwrBurnedXfgPendingHeat;
  } else {
    // Non-epoch-boundary block: record any swap fees accumulated during this block push.
    uint64_t blockContribution = m_currentEpochAuntPolFees - epochFeesBefore;
    m_blockAuntPolFeeContributions.push_back(blockContribution);
    m_blockEpochDistributions.push_back({0, 0});  // No distribution on non-epoch blocks
    trimFeeContributionHistory();
  }

  // Fees paid in this block belong to the epoch that starts with it when it is
  // the boundary block, so they join the counter after the close. popBlock
  // removes them again from the block's own transactions.
  m_currentEpochAuntPolFees = auntPolFees > UINT64_MAX - m_currentEpochAuntPolFees
      ? UINT64_MAX : m_currentEpochAuntPolFees + auntPolFees;

  processFciBlock(block, height, static_cast<uint32_t>(epochDuration));
  return true;
}

void CryptoNote::Blockchain::processFciBlock(const Block& block,
                                              uint32_t height,
                                              uint32_t epochBlocks) {
  if (epochBlocks == 0) return;

  if (height > 0 && height % epochBlocks == 0) {
    m_fciEpochSnapshots.push_back({height, m_fuegoCostIndex.snapshot()});
    m_fuegoCostIndex.closeEpoch(height / epochBlocks, block.majorVersion,
                                epochBlocks);
    while (m_fciEpochSnapshots.size() > MAX_ROLLBACK_HISTORY)
      m_fciEpochSnapshots.pop_front();
  }

  if (countsFciVote(block))
    m_fuegoCostIndex.addCoinbaseVote(block.baseTransaction.extra);
}

bool CryptoNote::Blockchain::countsFciVote(const Block& block) {
  return block.majorVersion >= BLOCK_MAJOR_VERSION_11;
}

uint64_t CryptoNote::Blockchain::getHearthstoneCents() const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_fuegoCostIndex.hearthstoneCents();
}

void CryptoNote::Blockchain::rebuildFciState(uint32_t blockCount) {
  m_fuegoCostIndex.reset();
  m_fciEpochSnapshots.clear();
  blockCount = std::min<uint32_t>(blockCount, static_cast<uint32_t>(m_blocks.size()));

  const uint32_t epochBlocks = static_cast<uint32_t>(m_currency.isTestnet()
      ? parameters::TESTNET_EPOCH_DURATION_BLOCKS
      : parameters::EPOCH_DURATION_BLOCKS);
  for (uint32_t height = 0; height < blockCount; ++height)
    processFciBlock(m_blocks[height].bl, height, epochBlocks);
}

void CryptoNote::Blockchain::rollbackFciBlock(uint32_t poppedHeight) {
  const uint32_t epochBlocks = static_cast<uint32_t>(m_currency.isTestnet()
      ? parameters::TESTNET_EPOCH_DURATION_BLOCKS
      : parameters::EPOCH_DURATION_BLOCKS);
  if (epochBlocks == 0 || m_blocks.empty()) return;

  if (poppedHeight > 0 && poppedHeight % epochBlocks == 0) {
    if (!m_fciEpochSnapshots.empty() &&
        m_fciEpochSnapshots.back().first == poppedHeight) {
      const auto state = m_fciEpochSnapshots.back().second;
      m_fciEpochSnapshots.pop_back();
      m_fuegoCostIndex.restore(state);
      const uint32_t firstHeight = poppedHeight - epochBlocks;
      for (uint32_t height = firstHeight; height < poppedHeight; ++height) {
        const Block& replayed = m_blocks[height].bl;
        if (countsFciVote(replayed))
          m_fuegoCostIndex.addCoinbaseVote(replayed.baseTransaction.extra);
      }
    } else {
      rebuildFciState(poppedHeight);
    }
    return;
  }

  if (countsFciVote(m_blocks.back().bl))
    m_fuegoCostIndex.removeCoinbaseVote(m_blocks.back().bl.baseTransaction.extra);
}

void CryptoNote::Blockchain::recordBlockSpot(uint32_t height, uint64_t spot) {
  static_assert(parameters::TESTNET_EPOCH_DURATION_BLOCKS <= parameters::EPOCH_DURATION_BLOCKS,
                "BLOCK_SPOT_HISTORY_DEPTH covers the longer epoch");
  m_blockSpotHistory.push_back({height, spot});
  while (m_blockSpotHistory.size() > BLOCK_SPOT_HISTORY_DEPTH) {
    m_blockSpotHistory.pop_front();
  }
}

void CryptoNote::Blockchain::dropBlockSpot(uint32_t height) {
  if (!m_blockSpotHistory.empty() && m_blockSpotHistory.back().first == height) {
    m_blockSpotHistory.pop_back();
  }
}

void CryptoNote::Blockchain::accumulateTwap(const Block& block, uint32_t height) {
  // TWAP accumulation per block (v11+). Shared by the push path and the
  // rebuildCache settlement replay.
  if (block.majorVersion >= BLOCK_MAJOR_VERSION_11 && !m_ammPool.isEmpty()) {
    uint64_t spotPrice = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
    // V11+: canonical price scale (HEAT/XFG × COIN), stored raw.
    m_twapAccumulator += (uint128_t)spotPrice;
    m_twapBlockCount++;
    m_blockTwapContributions.push_back((uint128_t)spotPrice);

    // The mint oracle (see hearthOraclePriceBefore). Use the live AMM spot, not
    // the user-controlled call-auction clearing price; otherwise tiny crossed
    // orders can manufacture an oracle price and mint unbacked HEAT at it.
    recordBlockSpot(height, spotPrice);
  }

  // Epoch boundary: reset TWAP accumulator (v11+)
  uint32_t epochDuration = m_currency.isTestnet() ?
    parameters::TESTNET_EPOCH_DURATION_BLOCKS : parameters::EPOCH_DURATION_BLOCKS;
  if (height > 0 && height % epochDuration == 0 &&
      block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    // Reset TWAP for next epoch. CD yield is processed in processBlockEpochWork
    // (consolidated epoch processing); m_currentEpochAuntPolFees is already
    // consumed+reset there at this point.
    m_twapAccumulator = 0;
    m_twapBlockCount = 0;
  }
}


bool CryptoNote::Blockchain::withdrawAuntPolHearth(uint64_t sharesToBurn) {
  if (sharesToBurn == 0 || sharesToBurn > m_protocolLpShares)
    return false;
  if (m_ammPool.totalLpShares == 0 || m_ammPool.isEmpty())
    return false;

  uint64_t xfgOut = 0, heatOut = 0;
  ammGetWithdrawalAmounts(sharesToBurn, m_ammPool.totalLpShares,
      m_ammPool.reserveXfg, m_ammPool.reserveHeat,
      xfgOut, heatOut);

  if (xfgOut == 0 && heatOut == 0)
    return false;
  if (xfgOut > m_ammPool.reserveXfg || heatOut > m_ammPool.reserveHeat)
    return false;

  if (m_auntPolHearthReserve > UINT64_MAX - xfgOut ||
      m_auntPolHearthHeatReserve > UINT64_MAX - heatOut) {
    logger(ERROR, BRIGHT_RED) << "AuntPoLHearth withdrawal: reserve overflow";
    return false;
  }

  // Spend LP_RESERVE vault UTXOs for XFG withdrawn from AMM.
  // The vault LP_RESERVE balance tracks protocol capital locked in the pool:
  // reject up-front when it cannot cover the full XFG leg — a partial release
  // would break pro-rata share math and inflate AuntPoL accounting.
  uint64_t vaultBalance = m_vault.partitionBalance(VaultPartition::LP_RESERVE, AssetType::XFG);
  if (vaultBalance < xfgOut) {
    logger(WARNING) << "AuntPoLHearth withdrawal rejected: LP_RESERVE vault holds "
                    << m_currency.formatAmount(vaultBalance) << " XFG, requested "
                    << m_currency.formatAmount(xfgOut);
    return false;
  }
  auto spendResult = m_vault.spendUtxos(VaultPartition::LP_RESERVE, AssetType::XFG, xfgOut);
  mintVaultChangeUtxo(spendResult, VaultPartition::LP_RESERVE, AssetType::XFG,
                      getCurrentBlockchainHeight(), Crypto::Hash{});

  m_ammPool.totalLpShares -= sharesToBurn;
  m_ammPool.reserveXfg    -= xfgOut;
  m_ammPool.reserveHeat   -= heatOut;
  m_protocolLpShares      -= sharesToBurn;
  m_auntPolHearthReserve     += xfgOut;
  m_auntPolHearthHeatReserve   += heatOut;

  logger(INFO, BRIGHT_GREEN) << "AuntPoLHearth withdrawal: "
    << "shares=" << sharesToBurn << " -> "
    << m_currency.formatAmount(xfgOut) << " XFG + "
    << m_currency.formatAmount(heatOut) << " HEAT"
    << " | protocolLpShares=" << m_protocolLpShares
    << " | lpReserve=" << m_currency.formatAmount(m_auntPolHearthReserve)
    << " | auntPolHeatRes=" << m_currency.formatAmount(m_auntPolHearthHeatReserve)
    << " | vault LP_RESERVE spent=" << spendResult.spentIndices.size() << " UTXOs";
  return true;
}

void CryptoNote::Blockchain::reverseOrderFillsFor(uint32_t poppedHeight) {
  // Reverse OOB limit-order fills BEFORE reversing settlement. The push path
  // settles transactions first and executes fills second, so rollback must
  // undo fills first: this restores the pending escrow exactly when a deposit
  // is filled (and/or withdrawn) in the same block it was placed.
  if (!m_blockOrderFills.empty() && m_blockOrderFills.back().first == poppedHeight) {
    const uint64_t feeBps = parameters::HEARTH_FEE_BPS;
    const uint64_t feeDiv = parameters::HEARTH_FEE_DIVISOR;
    const auto& fills = m_blockOrderFills.back().second;
    for (auto it = fills.rbegin(); it != fills.rend(); ++it) {
      const auto& rec = *it;
      auto depIt = m_limitDeposits.find(rec.orderId);
      if (rec.newlyExpired) {
        if (depIt != m_limitDeposits.end()) {
          depIt->second.expired = false;
          indexLimitOrder(rec.orderId);
        }
        continue;
      }
      if (rec.side == 1) {
        // Three distinct forward paths produce fills; they touch different
        // state and must be unwound by the matching inverse. Neither isAuction
        // (user auction fills set it too) nor the orderId 0xF0 prefix (the
        // orderId is attacker-supplied) can discriminate — rec.isPoolFill is
        // set by the forward path itself.
        if (!rec.isPoolFill) m_ammPool.pendingXfg += rec.xfg;
        uint64_t heatPaid = 0;
        if (rec.isPoolFill) {
          // pending* is the limit-order escrow float; pool fills never touch it.
          ammRevertPoolMakerFill(m_ammPool, rec.side, rec.xfg, rec.heat, rec.rebateHeat);
        } else if (!rec.isAuction) {
          // Backstop fill. Forward removed (heatPaid + cdFeeHeat) from
          // reserveHeat and credited heatPaid to proceeds. Recompute heatPaid
          // with the exact same floor as settlement (rec.heat is the gross pool
          // payout).
          heatPaid = static_cast<uint64_t>(
              ((uint128_t)rec.heat * (feeDiv - feeBps)) / feeDiv);
          m_ammPool.reserveXfg -= rec.xfg;
          m_ammPool.reserveHeat += heatPaid + rec.feeHeat;
          if (m_ammPool.cdHearthFeeAccumulator >= rec.feeHeat)
            m_ammPool.cdHearthFeeAccumulator -= rec.feeHeat;
        } else {
          // User order matched in the auction: forward moved only the escrow
          // leg and the deposit's proceeds, never the reserves.
          if (rec.feeHeat > 0 && m_ammPool.cdHearthFeeAccumulator >= rec.feeHeat)
            m_ammPool.cdHearthFeeAccumulator -= rec.feeHeat;
        }
        if (depIt != m_limitDeposits.end()) {
          depIt->second.amount += rec.xfg;
          if (rec.isAuction) {
            uint64_t credit = rec.isTaker
                ? (rec.priceHeat - rec.feeHeat - rec.rebateHeat)
                : (rec.priceHeat + rec.rebateHeat);
            depIt->second.proceedsHeat -= credit;
          } else {
            depIt->second.proceedsHeat -= heatPaid;
          }
        }
      } else {
        if (!rec.isPoolFill) m_ammPool.pendingHeat += rec.heat;
        if (rec.isPoolFill) {
          ammRevertPoolMakerFill(m_ammPool, rec.side, rec.xfg, rec.heat, rec.rebateHeat);
        } else if (!rec.isAuction) {
          // Backstop fill.
          m_ammPool.reserveHeat -= rec.heat;
          m_ammPool.reserveXfg += rec.xfg;
          if (m_ammPool.cdHearthFeeAccumulator >= rec.feeHeat)
            m_ammPool.cdHearthFeeAccumulator -= rec.feeHeat;
          m_cdFeeHeatFromXfg = m_cdFeeHeatFromXfg >= rec.feeHeat ? m_cdFeeHeatFromXfg - rec.feeHeat : 0;
        } else {
          // User order matched in the auction: escrow leg + proceeds only.
          if (rec.feeHeat > 0 && m_ammPool.cdHearthFeeAccumulator >= rec.feeHeat)
            m_ammPool.cdHearthFeeAccumulator -= rec.feeHeat;
        }
        if (depIt != m_limitDeposits.end()) {
          depIt->second.amount += rec.heat;
          depIt->second.proceedsXfg -= rec.netXfg;
          if (rec.isAuction && !rec.isTaker && rec.rebateHeat > 0) {
            depIt->second.proceedsHeat -= rec.rebateHeat;
          }
        }
      }
    }
    m_blockOrderFills.pop_back();
  } else if (!m_blockOrderFills.empty() && m_blockOrderFills.back().first < poppedHeight) {
    logger(ERROR, BRIGHT_RED)
      << "popBlock: order-fill rollback records evicted before height "
      << poppedHeight << " — pool state may diverge (reorg deeper than rollback history)";
  }
}

void CryptoNote::Blockchain::popBlock(const Crypto::Hash& blockHash) {
  if (m_blocks.empty()) {
    logger(ERROR, BRIGHT_RED) <<
      "Attempt to pop block from empty blockchain.";
    return;
  }

  std::vector<Transaction> transactions(m_blocks.back().transactions.size() - 1);
  for (size_t i = 0; i < m_blocks.back().transactions.size() - 1; ++i) {
    transactions[i] = m_blocks.back().transactions[1 + i].tx;
  }

  uint32_t height = m_blocks.size(); //height of popped block should be same as number of blocks
  saveTransactions(transactions, height, m_blocks.back().bl.majorVersion);

  uint32_t poppedHeight = m_blocks.back().height;
  rollbackFciBlock(poppedHeight);
  unrecordRemint(poppedHeight);

  reverseOrderFillsFor(poppedHeight);

  // Reverse this block's alias register/release/transfer mutations. Must
  // undo LIFO (applyAliasUndo's own contract) so a block that both
  // registers and releases the same alias lands back at "never existed".
  if (!m_aliasUndoLog.empty() && m_aliasUndoLog.back().first == poppedHeight) {
    applyAliasUndo(m_aliasIndex, m_aliasUndoLog.back().second);
    m_aliasUndoLog.pop_back();
  } else if (!m_aliasUndoLog.empty() && m_aliasUndoLog.back().first < poppedHeight) {
    logger(ERROR, BRIGHT_RED)
      << "popBlock: alias rollback records evicted before height "
      << poppedHeight << " — alias index may diverge (reorg deeper than rollback history)";
  }

  popTransactions(m_blocks.back(), getObjectHash(m_blocks.back().bl.baseTransaction));

  m_timestampIndex.remove(m_blocks.back().bl.timestamp, blockHash);
  m_generatedTransactionsIndex.remove(m_blocks.back().bl);

  // Remove commitments from popped block
  size_t commitmentsRemoved = m_commitmentIndex.rollbackToHeight(poppedHeight);
  if (commitmentsRemoved > 0) {
    logger(DEBUGGING) << "Removed " << commitmentsRemoved << " commitments during block rollback at height " << poppedHeight;
  }

  // Undo the PWR shares pushToBankingIndex credited for this block's burns.
  // The banking index drops the block's tally and Eternal Flame entries
  // itself; nothing undid the PWR share, so every reorg across a burn left it
  // credited. (Epoch-boundary blocks also restore it from their snapshot.)
  for (const auto& blockTx : m_blocks.back().transactions) {
    std::vector<TransactionExtraField> fields;
    if (!parseTransactionExtraAt(blockTx.tx.extra, fields, m_blocks.back().bl.majorVersion)) continue;
    for (const auto& f : fields) {
      const uint64_t burned = bankedBurn(f, m_blocks.back().bl.majorVersion);
      const uint64_t pwrShare = static_cast<uint64_t>(
          ((uint128_t)burned * parameters::MINT_BURN_PWR_PCT) / 100);
      m_pwrBurnedXfgPendingHeat = m_pwrBurnedXfgPendingHeat >= pwrShare
          ? m_pwrBurnedXfgPendingHeat - pwrShare : 0;
    }
  }

  m_bankingIndex.popBlock();

  const uint64_t blockAuntPolFees = auntPolFeesInBlock(m_blocks.back());
  m_currentEpochAuntPolFees = m_currentEpochAuntPolFees >= blockAuntPolFees
      ? m_currentEpochAuntPolFees - blockAuntPolFees : 0;

  // Undo per-block swap-fee contribution to the epoch accumulator.
  if (!m_blockAuntPolFeeContributions.empty()) {
    uint64_t contribution = m_blockAuntPolFeeContributions.back();
    m_blockAuntPolFeeContributions.pop_back();
    // processBlockEpochWork pushes one epoch-distribution entry per block, so one
    // is popped for every block; only a boundary block's entry carries a share.
    std::pair<uint64_t, uint64_t> epochDistribution{0, 0};
    if (!m_blockEpochDistributions.empty()) {
      epochDistribution = m_blockEpochDistributions.back();
      m_blockEpochDistributions.pop_back();
    }

    uint64_t epochDuration = m_currency.isTestnet()
        ? CryptoNote::parameters::TESTNET_EPOCH_DURATION_BLOCKS
        : CryptoNote::parameters::EPOCH_DURATION_BLOCKS;

    if (poppedHeight > 0 && poppedHeight % epochDuration == 0) {
      // This block was an epoch boundary: reverse the epoch distributions
      m_commitmentIndex.popEpochFeeRate();
      
      // Reverse AuntPoL distribution. auntPolHearthShare is routed to
      // m_auntPolHearthPendingXfg, not m_auntPolBalance — reverse the right counter.
      // m_totalAuntPolAccrued is never incremented anywhere; do not decrement it.
      if (epochDistribution.first > 0 && m_auntPolHearthPendingXfg >= epochDistribution.first) {
        m_auntPolHearthPendingXfg -= epochDistribution.first;
      }
    } else {
      // Non-boundary block: simply subtract the fee delta that was added.
      m_currentEpochAuntPolFees -= contribution;
    }
  }

  // Reverse per-block dir-1 swap CD-fee HEAT equivalents (recorded at settle;
  // the pop-time pool rate differs from push-time).


  // Reverse per-block LP-removal reserve deltas (recorded at settle).
  if (!m_blockLpRemoveAmounts.empty() && m_blockLpRemoveAmounts.back().first == poppedHeight) {
    m_blockLpRemoveAmounts.pop_back();
  }

  if (!m_epochSnapshots.empty() && m_epochSnapshots.back().first == poppedHeight) {
    const auto& snap = m_epochSnapshots.back().second;
    m_heatSupply = snap.heatSupply;
    m_heatOnDeposit = snap.heatOnDeposit;
    m_heatCdFeePool = snap.heatCdFeePool;
    m_cdYieldPool = snap.cdYieldPool;
    m_cdReserve = snap.cdReserve;
    m_auntPolBalance = snap.auntPolBalance;
    m_auntPolHearthHeatReserve = snap.auntPolHearthHeatReserve;
    m_auntPolHearthXfgReserve = snap.auntPolHearthXfgReserve;
    m_auntPolHearthReserve = snap.auntPolHearthReserve;
    m_auntPolSwapFeeXfg = snap.auntPolSwapFeeXfg;
    m_auntPolHearthPendingXfg = snap.auntPolHearthPendingXfg;
    m_pwrHeatBalance = snap.pwrHeatBalance;
    m_protocolLpShares = snap.protocolLpShares;
    m_auntPolHearthYield = snap.auntPolHearthYield;
    m_bootstrapRepaymentVault = snap.bootstrapRepaymentVault;
    m_bootstrapRepaid = snap.bootstrapRepaid;
    m_bonusVaultBalance = snap.bonusVaultBalance;
    m_bonusVaultPendingXfg = snap.bonusVaultPendingXfg;
    m_currentEpochAuntPolFees = snap.epochAuntPolFees;
    m_totalAuntPolFeesCollected = snap.totalAuntPolFeesCollected;
    m_auntPolFeeCarryXfg = snap.auntPolFeeCarryXfg;
     m_pwrBurnedXfgPendingHeat = snap.pwrBurnedXfgPendingHeat;
    m_twapAccumulator = ((uint128_t)snap.twapAccumulatorHi << 64) | snap.twapAccumulatorLo;
    m_twapBlockCount = snap.twapBlockCount;
    m_ammPool.reserveXfg = snap.ammReserveXfg;
    m_ammPool.reserveHeat = snap.ammReserveHeat;
    m_ammPool.totalLpShares = snap.ammTotalLpShares;
    m_feePoolBalance = snap.feePoolBalance;
    m_ammPool.cdHearthFeeAccumulator = snap.cdHearthFeeAccumulator;
    m_cdFeeHeatFromXfg = snap.cdFeeHeatFromXfg;
    m_vault.removeAboveIndex(uint64_t(poppedHeight) << 32);
    m_epochSnapshots.pop_back();
  } else if (!m_epochSnapshots.empty() && m_epochSnapshots.back().first < poppedHeight) {
    logger(ERROR, BRIGHT_RED)
      << "popBlock: epoch snapshot records evicted before height "
      << poppedHeight << " — consensus state may diverge (reorg deeper than rollback history)";
  }

  // Remove vault UTXOs created by the popped block at ANY height (epoch-boundary
  // mints and W-3 claim change UTXOs both index above the popped height).
  m_vault.removeAboveIndex(uint64_t(poppedHeight) << 32);

  restoreOrderbookSnapshotFor(poppedHeight);

  // Reverse per-block TWAP contribution.
  // Epoch-boundary blocks: snapshot already restored correct accumulator — just pop the deque.
  // Non-boundary blocks: subtract the contribution from accumulator.
  if (!m_blockTwapContributions.empty()) {
    uint64_t epochDuration = m_currency.isTestnet()
        ? CryptoNote::parameters::TESTNET_EPOCH_DURATION_BLOCKS
        : CryptoNote::parameters::EPOCH_DURATION_BLOCKS;
    bool isEpochBoundary = (poppedHeight > 0 && poppedHeight % epochDuration == 0);
    if (!isEpochBoundary) {
      uint128_t q64 = m_blockTwapContributions.back();
      if (m_twapAccumulator >= q64 && m_twapBlockCount > 0) {
        m_twapAccumulator -= q64;
        m_twapBlockCount--;
      }
    }
    m_blockTwapContributions.pop_back();
  }

  dropBlockSpot(poppedHeight);

  m_blocks.pop_back();
  m_blockIndex.pop();

  assert(m_blockIndex.size() == m_blocks.size());

  // Sync currency eternal-flame from banking index after rollback
  const_cast<Currency&>(m_currency).syncEternalFlame(m_bankingIndex.getBurnedXfgAmount());

  m_upgradeDetectorV2.blockPopped();
  m_upgradeDetectorV3.blockPopped();
  m_upgradeDetectorV4.blockPopped();
  m_upgradeDetectorV5.blockPopped();
  m_upgradeDetectorV6.blockPopped();
  m_upgradeDetectorV7.blockPopped();
  m_upgradeDetectorV8.blockPopped();
  m_upgradeDetectorV9.blockPopped();
  m_upgradeDetectorV10.blockPopped();
  m_upgradeDetectorV11.blockPopped();
  m_upgradeDetectorV12.blockPopped();


}

bool CryptoNote::Blockchain::pushTransaction(BlockEntry& block, const Crypto::Hash& transactionHash, TxIndex transactionIndex) {
  auto result = m_indexManager.transactionMap().insert(std::make_pair(transactionHash, transactionIndex));
  if (!result.second) {
    logger(ERROR, BRIGHT_RED) <<
      "Duplicate transaction was pushed to blockchain.";
    return false;
  }

  TransactionEntry& transaction = block.transactions[transactionIndex.transaction];

  // The miner transaction is always pushed first, so it opens the block.
  if (transactionIndex.transaction == 0) {
    m_blockCdCreatedHeat = 0;
  }

  if (!checkMultisignatureInputsDiff(transaction.tx)) {
    logger(ERROR, BRIGHT_RED) <<
      "Double spending transaction was pushed to blockchain.";
    m_indexManager.transactionMap().erase(transactionHash);
    return false;
  }

  // H-1(b)/M-1: RAII guard. Owns every key-image insert and the vault/counter
  // mutations made by this call. On any exit (return, exception) that has not
  // called commit(), it reverses them. Unified remains gated for v12.
  //
  // NOTE: AMM reserve updates, output-index insertions, heat-supply, digm/pool
  // counters and other late mutations are intentionally left outside this guard
  // for now. They sit after the pre-check loop and validateSettlement, so late
  // failure is rare under current code. The long-term goal is to bring every
  // mutation this function performs under the same rollback model so the
  // transactional boundary is uniform and future edits cannot re-open a partial
  // mutation window. Extend the guard (or the pop path) when that work is done.
  struct PushRollbackGuard {
    Blockchain& bc;
    std::vector<Crypto::KeyImage> insertedKeyImages;
    std::vector<uint64_t> vaultIndices;
    int64_t cdLockedDelta = 0;
    bool committed = false;

    explicit PushRollbackGuard(Blockchain& b) : bc(b) {}
    ~PushRollbackGuard() {
      if (committed) return;
      for (const auto& ki : insertedKeyImages) {
        bc.m_indexManager.spentKeys().erase(ki);
      }
      if (!vaultIndices.empty()) {
        bc.m_vault.unSpendUtxos(vaultIndices);
      }
      if (cdLockedDelta != 0) {
        if (cdLockedDelta < 0) {
          bc.m_totalCdLocked += static_cast<uint64_t>(-cdLockedDelta);
        } else {
          bc.m_totalCdLocked = (bc.m_totalCdLocked >= static_cast<uint64_t>(cdLockedDelta))
              ? bc.m_totalCdLocked - static_cast<uint64_t>(cdLockedDelta) : 0;
        }
      }
    }
    void commit() { committed = true; }
  };
  PushRollbackGuard guard(*this);

  // Pre-mutation collection of every key-image-carrying input (pre-v12 types).
  // Unified is intentionally left for the v12 cutover.
  for (size_t i = 0; i < transaction.tx.inputs.size(); ++i)
  {
    const Crypto::KeyImage* keyImage = nullptr;
    if (transaction.tx.inputs[i].type() == typeid(KeyInput))
    {
      keyImage = &::boost::get<KeyInput>(transaction.tx.inputs[i]).keyImage;
    }
    else if (transaction.tx.inputs[i].type() == typeid(TransactionInputSwapEscrow))
    {
      keyImage = &::boost::get<TransactionInputSwapEscrow>(transaction.tx.inputs[i]).keyImage;
    }
    else if (transaction.tx.inputs[i].type() == typeid(TransactionInputSwapNoteRefund))
    {
      keyImage = &::boost::get<TransactionInputSwapNoteRefund>(transaction.tx.inputs[i]).keyImage;
    }
    else if (transaction.tx.inputs[i].type() == typeid(TransactionInputCommitmentSpend))
    {
      keyImage = &::boost::get<TransactionInputCommitmentSpend>(transaction.tx.inputs[i]).keyImage;
    }
    else if (transaction.tx.inputs[i].type() == typeid(TransactionInputCommitmentTransfer))
    {
      keyImage = &::boost::get<TransactionInputCommitmentTransfer>(transaction.tx.inputs[i]).keyImage;
    }
    if (!keyImage) continue;

    auto result = m_indexManager.spentKeys().insert(std::make_pair(*keyImage, block.height));
    if (!result.second)
    {
      logger(ERROR, BRIGHT_RED) << "Double spending transaction was pushed to blockchain.";
      // guard destructor rolls back the inserts already made
      m_indexManager.transactionMap().erase(transactionHash);
      return false;
    }
    guard.insertedKeyImages.push_back(*keyImage);
  }

  // v11+: explicit BV-backed bonus attribution per CommitmentSpend input.
  // Validation already enforced structure and aggregate caps; re-derive here
  // for the partition draws (defense-in-depth).
  std::map<uint32_t, uint64_t> bonusByInput;
  if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    uint64_t txClaimedBonus = 0;
    if (!getCdBonusClaims(transaction.tx, bonusByInput, txClaimedBonus)) {
      logger(ERROR, BRIGHT_RED) << "Malformed CD bonus claims at connect";
      m_indexManager.transactionMap().erase(transactionHash);
      return false;
    }
  }

  // M-1: the connect loop below mixes checks with mutations (usage flags, vault
  // draws, supply counters), so a failure on a *later* input used to strand every
  // mutation the *earlier* inputs had already made — permanently burning key
  // images, freezing multisig/escrow outputs and draining vault UTXOs, on a block
  // that then got accepted because the return value was ignored. Resolve every
  // fallible lookup and collision read-only first, so the mutating loop that
  // follows cannot fail partway through.
  for (const auto& inv : transaction.tx.inputs) {
    if (inv.type() == typeid(TransactionInputSwapEscrow)) {
      const auto& in = ::boost::get<TransactionInputSwapEscrow>(inv);
      auto txIt = m_indexManager.transactionMap().find(in.escrowTxId);
      if (txIt == m_indexManager.transactionMap().end()) {
        logger(ERROR, BRIGHT_RED) << "Swap escrow spend references unknown funding tx on connect";
          m_indexManager.transactionMap().erase(transactionHash);
        return false;
      }
      auto amountIt = m_indexManager.swapEscrowOutputs().find(in.amount);
      if (amountIt == m_indexManager.swapEscrowOutputs().end()) {
        logger(ERROR, BRIGHT_RED) << "Swap escrow spend amount not indexed on connect";
          m_indexManager.transactionMap().erase(transactionHash);
        return false;
      }
      bool foundUnused = false;
      for (const auto& usage : amountIt->second) {
        if (usage.transactionIndex.block == txIt->second.block &&
            usage.transactionIndex.transaction == txIt->second.transaction &&
            usage.outputIndex == in.escrowOutputIndex) {
          if (usage.isUsed) {
            logger(ERROR, BRIGHT_RED) << "Swap escrow output double-spent on connect";
                  m_indexManager.transactionMap().erase(transactionHash);
            return false;
          }
          foundUnused = true;
          break;
        }
      }
      if (!foundUnused) {
        logger(ERROR, BRIGHT_RED) << "Swap escrow output usage entry missing on connect";
          m_indexManager.transactionMap().erase(transactionHash);
        return false;
      }
    }
  }

  VaultSpendRecord vaultSpendRecord;
  for (size_t inputIndex = 0; inputIndex < transaction.tx.inputs.size(); ++inputIndex) {
    const auto& inv = transaction.tx.inputs[inputIndex];
    if (inv.type() == typeid(MultisignatureInput)) {
      const MultisignatureInput& in = ::boost::get<MultisignatureInput>(inv);
      auto& amountOutputs = m_indexManager.multisigOutputs()[in.amount];
      amountOutputs[in.outputIndex].isUsed = true;
    } else if (inv.type() == typeid(TransactionInputSwapEscrow)) {
      const TransactionInputSwapEscrow& in = ::boost::get<TransactionInputSwapEscrow>(inv);
      // Mark the escrow output used via its funding-tx reference. Both
      // claim and refund paths land here, so either spend invalidates the
      // other regardless of key-image differences.
      auto txIt = m_indexManager.transactionMap().find(in.escrowTxId);
      if (txIt == m_indexManager.transactionMap().end()) {
        logger(ERROR, BRIGHT_RED) << "Swap escrow spend references unknown funding tx on connect";
        m_indexManager.transactionMap().erase(transactionHash);
        return false;
      }
      auto amountIt = m_indexManager.swapEscrowOutputs().find(in.amount);
      if (amountIt == m_indexManager.swapEscrowOutputs().end()) {
        logger(ERROR, BRIGHT_RED) << "Swap escrow spend amount not indexed on connect";
        m_indexManager.transactionMap().erase(transactionHash);
        return false;
      }
      bool marked = false;
      for (auto& usage : amountIt->second) {
        if (usage.transactionIndex.block == txIt->second.block &&
            usage.transactionIndex.transaction == txIt->second.transaction &&
            usage.outputIndex == in.escrowOutputIndex) {
          if (usage.isUsed) {
            logger(ERROR, BRIGHT_RED) << "Swap escrow output double-spent on connect";
            m_indexManager.transactionMap().erase(transactionHash);
            return false;
          }
          usage.isUsed = true;
          marked = true;
          break;
        }
      }
      if (!marked) {
        logger(ERROR, BRIGHT_RED) << "Swap escrow output usage entry missing on connect";
        m_indexManager.transactionMap().erase(transactionHash);
        return false;
      }
    } else if (inv.type() == typeid(TransactionInputCommitmentSpend)) {
      const auto& cin = ::boost::get<TransactionInputCommitmentSpend>(inv);
      // Key image already inserted in the pre-mutation pass above.
      // CD redemption: reduce locked supply, spend vault UTXOs for claimed interest
      if (m_totalCdLocked >= cin.amount) {
        m_totalCdLocked -= cin.amount;
        guard.cdLockedDelta -= static_cast<int64_t>(cin.amount);
      }
      // m_heatOnDeposit is not touched here: CDs leave it at maturity (see
      // the commitment-output branch below and processBlockEpochWork).
      if (cin.claimedInterest > 0) {
        // v11+: split the claim — the explicit bonus portion draws from
        // BONUS_VAULT, the remainder (base) from CD_APY_POOL.
        uint64_t bonusForInput = 0;
        auto bIt = bonusByInput.find(static_cast<uint32_t>(inputIndex));
        if (bIt != bonusByInput.end()) bonusForInput = bIt->second;
        uint64_t baseClaim = (cin.claimedInterest > bonusForInput)
            ? (cin.claimedInterest - bonusForInput) : 0;

        if (baseClaim > 0) {
          uint64_t vaultAvailable = m_vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
          uint64_t effectiveCap = std::min(m_feePoolBalance, vaultAvailable);
          if (baseClaim <= effectiveCap) {
            auto spendResult = m_vault.spendUtxos(VaultPartition::CD_APY_POOL, AssetType::HEAT, baseClaim);
            // spendUtxos overshoots BY DESIGN (the surplus is minted back as
            // change immediately below), so `== baseClaim` was the rare branch:
            // the normal `>` case skipped recording the rollback indices and
            // logged a false shortfall. Without those indices the pop path
            // cannot un-spend, so a reorg permanently consumed the whole source
            // UTXO. Append rather than assign — a withdrawal spending several
            // deposits reaches this once per input.
            if (spendResult.amountSpent >= baseClaim) {
              vaultSpendRecord.cdPoolIndices.insert(vaultSpendRecord.cdPoolIndices.end(),
                  spendResult.spentIndices.begin(), spendResult.spentIndices.end());
              guard.vaultIndices.insert(guard.vaultIndices.end(),
                  spendResult.spentIndices.begin(), spendResult.spentIndices.end());
            } else {
              logger(ERROR, BRIGHT_RED) << "Vault CD_APY_POOL spend shortfall: needed "
                  << baseClaim << " but could only spend " << spendResult.amountSpent;
            }
            // W-3: return the overshoot surplus to the partition as change.
            mintVaultChangeUtxo(spendResult, VaultPartition::CD_APY_POOL, AssetType::HEAT,
                                block.height, transactionHash);
            m_feePoolBalance -= baseClaim;
          } else {
            // Defense-in-depth: the per-transaction aggregate fee-pool cap in the
            // block-validation loop (F-001 fix) guarantees this branch is
            // unreachable for accepted blocks. If it is ever hit the pool
            // accounting is inconsistent — log loudly instead of silently leaving
            // unbacked interest minted into the outputs.
            logger(ERROR, BRIGHT_RED) << "Fee-pool invariant violated: CD claimedInterest "
                << cin.claimedInterest << " exceeds pool " << m_feePoolBalance
                << " at connect for tx " << transactionHash;
          }
        }

        if (bonusForInput > 0) {
          uint64_t bvAvailable = m_vault.partitionBalance(VaultPartition::BONUS_VAULT, AssetType::HEAT);
          if (bonusForInput <= bvAvailable && bonusForInput <= m_bonusVaultBalance) {
            auto bonusSpend = m_vault.spendUtxos(VaultPartition::BONUS_VAULT, AssetType::HEAT, bonusForInput);
            if (bonusSpend.amountSpent >= bonusForInput) {
              vaultSpendRecord.bonusVaultIndices.insert(vaultSpendRecord.bonusVaultIndices.end(),
                  bonusSpend.spentIndices.begin(), bonusSpend.spentIndices.end());
              guard.vaultIndices.insert(guard.vaultIndices.end(),
                  bonusSpend.spentIndices.begin(), bonusSpend.spentIndices.end());
            } else {
              logger(ERROR, BRIGHT_RED) << "Vault BONUS_VAULT spend shortfall: needed "
                  << bonusForInput << " but could only spend " << bonusSpend.amountSpent;
            }
            // W-3: return the overshoot surplus to the partition as change.
            mintVaultChangeUtxo(bonusSpend, VaultPartition::BONUS_VAULT, AssetType::HEAT,
                                block.height, transactionHash);
            m_bonusVaultBalance -= bonusForInput;
          } else {
            logger(ERROR, BRIGHT_RED) << "Bonus-vault invariant violated: CD bonus "
                << bonusForInput << " exceeds vault " << bvAvailable
                << " or counter " << m_bonusVaultBalance
                << " at connect for tx " << transactionHash;
          }
        }
        m_totalCdInterestPaid += cin.claimedInterest;
      }
    } else if (inv.type() == typeid(TransactionInputCommitmentTransfer)) {
      const auto& xfer = ::boost::get<TransactionInputCommitmentTransfer>(inv);
      // Key image already inserted in the pre-mutation pass above.
      // Transfer doesn't change locked supply (old CD consumed, new CD produced — net zero)
    }
  }

  if (!vaultSpendRecord.cdPoolIndices.empty() || !vaultSpendRecord.bonusVaultIndices.empty()) {
    m_vaultSpentByTx[transactionHash] = std::move(vaultSpendRecord);
  }

  // HEAT supply counts HEAT created by burning XFG — the mint tag's amount,
  // which validation holds to the transaction's HEAT outputs. Counting every
  // excess of HEAT out over HEAT in also counted the pool's and escrow's
  // payouts, which move HEAT that already exists. (Epoch work credits the
  // HEAT it mints itself.)
  {
    std::vector<TransactionExtraField> supplyFields;
    if (parseTransactionExtraAt(transaction.tx.extra, supplyFields, block.bl.majorVersion)) {
      for (const auto& f : supplyFields) {
        if (f.type() == typeid(TransactionExtraHeatMintAuth)) {
          const auto& auth = boost::get<TransactionExtraHeatMintAuth>(f);
          // The declared burn buys heat(xfgBurned) in total: the minter's
          // outputs plus the premium settlement reserved for the AuntPoLHearth HEAT
          // leg. The premium HEAT is real supply credited to the AuntPoLHearth
          // reserve, not to the minter.
          const uint64_t premiumXfg = heatMintPremiumXfg(
              auth.xfgBurned, block.bl.majorVersion);
          const uint64_t premiumHeat = m_heatMintEngine.premiumHeatFor(
              auth.xfgBurned, hearthOraclePriceBefore(block.height), block.bl.majorVersion);
          m_heatSupply = (m_heatSupply > UINT64_MAX - auth.heatMinted) ? UINT64_MAX : m_heatSupply + auth.heatMinted;
          m_heatSupply = (m_heatSupply > UINT64_MAX - premiumHeat) ? UINT64_MAX : m_heatSupply + premiumHeat;
          if (premiumXfg > 0) {
            // The premium XFG is the AuntPoLHearth XFG leg: withheld from the
            // minter but not burned, so it pairs with the premium HEAT.
            // validateSettlement bounded both additions for the same tx.
            if (mintPremiumFundsXfgLeg(block.bl.majorVersion)) {
              m_auntPolHearthPendingXfg =
                  (m_auntPolHearthPendingXfg > UINT64_MAX - premiumXfg)
                      ? UINT64_MAX
                      : m_auntPolHearthPendingXfg + premiumXfg;
            }
            if (premiumHeat > 0) {
              // Saturate like every sibling counter in this block. The addition
              // is bounded upstream by validateSettlement, but that guard lives
              // in another function for another purpose — a connect path that
              // ever reaches here without it must not wrap silently.
              m_auntPolHearthHeatReserve =
                  (m_auntPolHearthHeatReserve > UINT64_MAX - premiumHeat)
                      ? UINT64_MAX
                      : m_auntPolHearthHeatReserve + premiumHeat;
            }
            m_mintPremiumHeatByTx[transactionHash] = premiumHeat;
          }
          break;
        }
      }
    }
  }

  if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    m_remintBurnedXfg += declaredRemintBurn(transaction.tx);
    const uint64_t cdFee = declaredCdCreationFee(transaction.tx);
    m_auntPolHearthPendingXfg = m_auntPolHearthPendingXfg > UINT64_MAX - cdFee ? UINT64_MAX : m_auntPolHearthPendingXfg + cdFee;
  }
  if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    const uint64_t heatDust = declaredHeatDust(transaction.tx);
    m_auntPolHearthHeatReserve = m_auntPolHearthHeatReserve > UINT64_MAX - heatDust ? UINT64_MAX : m_auntPolHearthHeatReserve + heatDust;
  }

  struct CreatedCommitment { RingSpendability spendability; AssetType asset; uint64_t amount; };
  std::vector<CreatedCommitment> commitmentsCreated;
  transaction.m_global_output_indexes.resize(transaction.tx.outputs.size());
  for (uint16_t output = 0; output < transaction.tx.outputs.size(); ++output) {
    if (transaction.tx.outputs[output].target.type() == typeid(KeyOutput)) {
      auto& amountOutputs = m_indexManager.outputs()[transaction.tx.outputs[output].amount];
      transaction.m_global_output_indexes[output] = static_cast<uint32_t>(amountOutputs.size());
      amountOutputs.push_back(std::make_pair<>(transactionIndex, output));
    } else if (transaction.tx.outputs[output].target.type() == typeid(MultisignatureOutput)) {
      auto& amountOutputs = m_indexManager.multisigOutputs()[transaction.tx.outputs[output].amount];
      transaction.m_global_output_indexes[output] = static_cast<uint32_t>(amountOutputs.size());
      MultisignatureOutputUsage outputUsage = { transactionIndex, output, false };
      amountOutputs.push_back(outputUsage);
    } else if (transaction.tx.outputs[output].target.type() == typeid(TransactionOutputSwapEscrow)) {
      auto& amountOutputs = m_indexManager.swapEscrowOutputs()[transaction.tx.outputs[output].amount];
      transaction.m_global_output_indexes[output] = static_cast<uint32_t>(amountOutputs.size());
      SwapEscrowOutputUsage outputUsage = { transactionIndex, output, false };
      amountOutputs.push_back(outputUsage);
    } else if (isTermKeyOutput(transaction.tx.outputs[output].target)) {
      const TermKeyOutput commitOut = *termKeyOutputOf(transaction.tx.outputs[output].target);
      auto& amountOutputs = m_indexManager.commitmentOutputs()[transaction.tx.outputs[output].amount];
      transaction.m_global_output_indexes[output] = static_cast<uint32_t>(amountOutputs.size());
      CommitmentOutputRef ref;
      ref.transactionIndex    = transactionIndex;
      ref.outputInTransaction = output;
      ref.commitKey           = commitOut.key;
      ref.term                = commitOut.term;
      amountOutputs.push_back(ref);
      commitmentsCreated.push_back({ringSpendabilityOf(commitOut.term, block.bl.majorVersion, transactionIndex.transaction == 0),
                                    classifyCommitmentTermAsset(commitOut.term), transaction.tx.outputs[output].amount});
      // Track total XFG locked in CDs
      m_totalCdLocked += transaction.tx.outputs[output].amount;
      // Track DIGM supply for DIGM colored coin outputs
      if (commitOut.term == parameters::DIGM_TERM) {
        if (m_digmSupply <= UINT64_MAX - transaction.tx.outputs[output].amount)
          m_digmSupply += transaction.tx.outputs[output].amount;
      }
      // Track pool-locked reserves for invariant verification
      if (commitOut.term == parameters::DEPOSIT_TERM_POOL_XFG) {
        m_poolLockedXfg += transaction.tx.outputs[output].amount;
      } else if (commitOut.term == parameters::DEPOSIT_TERM_POOL_HEAT) {
        m_poolLockedHeat += transaction.tx.outputs[output].amount;
      }
      // HEAT earning in CDs: the v11+ epoch-rate denominator. A CD is counted
      // from creation until the epoch boundary that closes its last credited
      // epoch — the same window calculateCdInterest pays, (c/D ..(c+T)/D) —
      // and dropped there by processBlockEpochWork. It is never adjusted at
      // spend: a ring signature hides which member was really spent, so a
      // spend-side decrement could not be attributed. It also missed every
      // CD that left through CommitmentTransfer, subtracted HEAT_TERM spends
      // that were never counted, and kept matured-but-unwithdrawn CDs in the
      // denominator after they stopped earning.
      // LP and swap-receive markers are not CDs and never earn.
      if (isCdOutputTerm(commitOut.term)) {
        const uint64_t cdAmount = transaction.tx.outputs[output].amount;
        const uint64_t lastCreditedEpoch =
            m_currency.cdLastCreditedEpoch(block.height, commitOut.term);
        uint64_t& expiring = m_cdExpiryByEpoch[lastCreditedEpoch];
        expiring = (expiring > UINT64_MAX - cdAmount) ? UINT64_MAX : expiring + cdAmount;
        if (m_heatOnDeposit <= UINT64_MAX - cdAmount)
          m_heatOnDeposit += cdAmount;
        if (m_blockCdCreatedHeat <= UINT64_MAX - cdAmount)
          m_blockCdCreatedHeat += cdAmount;
      }
    }
  }

  m_paymentIdIndex.add(transaction.tx);

  // AMM state mutation — swap settlement + LP operations
  if (heatwaveStateTagsApply(block.bl.majorVersion)) {
    std::vector<TransactionExtraField> tx_extra_fields;
    if (parseTransactionExtraAt(transaction.tx.extra, tx_extra_fields, block.bl.majorVersion)) {
      // AMM swap settlement: update pool reserves and collect flat fee
      for (const auto& field : tx_extra_fields) {
        if (field.type() == typeid(TransactionExtraAmmSwapAuth)) {
          const auto& auth = boost::get<TransactionExtraAmmSwapAuth>(field);
          if (block.bl.majorVersion < BLOCK_MAJOR_VERSION_11) {
            // Legacy pre-v11 settlement from declared amounts — bit-identical to baseline.
            if (auth.direction == 0) {
              // XFG→HEAT: pool gains XFG, loses HEAT
              if (m_ammPool.reserveXfg <= UINT64_MAX - auth.inputAmount)
                m_ammPool.reserveXfg += auth.inputAmount;
              if (m_ammPool.reserveHeat >= auth.outputAmount)
                m_ammPool.reserveHeat -= auth.outputAmount;
              // Flat fee: 1% of HEAT output → 50% CD yield pool, 50% auto-compound into LP reserves
              uint64_t totalFee = (auth.outputAmount * parameters::HEARTH_FEE_BPS) / parameters::HEARTH_FEE_DIVISOR;
              uint64_t cdFee = totalFee / 2;
              uint64_t lpFee = totalFee - cdFee;
              m_ammPool.cdHearthFeeAccumulator = (m_ammPool.cdHearthFeeAccumulator > UINT64_MAX - cdFee)
                ? UINT64_MAX : m_ammPool.cdHearthFeeAccumulator + cdFee;
              m_ammPool.reserveHeat = (m_ammPool.reserveHeat > UINT64_MAX - lpFee)
                ? UINT64_MAX : m_ammPool.reserveHeat + lpFee;
              logger(INFO) << "AMM swap XFG→HEAT settled: pool +"
                           << m_currency.formatAmount(auth.inputAmount) << " XFG, -"
                           << m_currency.formatAmount(auth.outputAmount) << " HEAT, cdFee="
                           << m_currency.formatAmount(cdFee) << ", lpFee="
                           << m_currency.formatAmount(lpFee);
            } else {
              // HEAT→XFG: pool gains HEAT, loses XFG
              if (m_ammPool.reserveHeat <= UINT64_MAX - auth.inputAmount)
                m_ammPool.reserveHeat += auth.inputAmount;
              if (m_ammPool.reserveXfg >= auth.outputAmount)
                m_ammPool.reserveXfg -= auth.outputAmount;
              // Flat fee: 1% of XFG output → 50% CD yield pool, 50% auto-compound into LP reserves
              uint64_t totalFee = (auth.outputAmount * parameters::HEARTH_FEE_BPS) / parameters::HEARTH_FEE_DIVISOR;
              uint64_t cdFee = totalFee / 2;
              uint64_t lpFee = totalFee - cdFee;
              m_ammPool.cdHearthFeeAccumulator = (m_ammPool.cdHearthFeeAccumulator > UINT64_MAX - cdFee)
                ? UINT64_MAX : m_ammPool.cdHearthFeeAccumulator + cdFee;
              m_ammPool.reserveXfg = (m_ammPool.reserveXfg > UINT64_MAX - lpFee)
                ? UINT64_MAX : m_ammPool.reserveXfg + lpFee;
              logger(INFO) << "AMM swap HEAT→XFG settled: pool +"
                           << m_currency.formatAmount(auth.inputAmount) << " HEAT, -"
                           << m_currency.formatAmount(auth.outputAmount) << " XFG, cdFee="
                           << m_currency.formatAmount(cdFee) << ", lpFee="
                           << m_currency.formatAmount(lpFee);
            }
            break;  // one swap auth per tx
          }
          // V11+: settle the declared amounts. validateSettlement priced them
          // on the curve, balanced them against the transaction's inputs and
          // outputs, and checked the reserves can absorb them.
          const bool xfgIn = auth.direction == 0;
          uint64_t& reserveIn = xfgIn ? m_ammPool.reserveXfg : m_ammPool.reserveHeat;
          uint64_t& reserveOut = xfgIn ? m_ammPool.reserveHeat : m_ammPool.reserveXfg;
          const SwapCdShare cd = swapCdShare(auth.direction, auth.outputAmount,
                                             hearthOraclePriceBefore(block.height), block.bl.majorVersion);
          reserveIn += auth.inputAmount;
          reserveOut -= auth.outputAmount + cd.fromReserve;
          m_ammPool.cdHearthFeeAccumulator += cd.heat;
          if (!xfgIn) m_cdFeeHeatFromXfg += cd.heat;
          logger(INFO) << "AMM swap " << (xfgIn ? "XFG→HEAT" : "HEAT→XFG") << " settled: pool +"
                       << m_currency.formatAmount(auth.inputAmount) << ", -"
                       << m_currency.formatAmount(auth.outputAmount + cd.fromReserve)
                       << ", cdFee(HEAT)=" << m_currency.formatAmount(cd.heat);
          break;  // one swap auth per tx
        }
      }

      uint64_t authLpAddXfg = 0, authLpAddHeat = 0, authLpAddShares = 0;
      uint64_t authLpRemoveShares = 0, authLpRemoveXfg = 0, authLpRemoveHeat = 0;
      for (const auto& f : tx_extra_fields) {
        if (f.type() == typeid(TransactionExtraLpAddAuth)) {
          const auto& a = boost::get<TransactionExtraLpAddAuth>(f);
          if (a.amountXfg > 0 || a.amountHeat > 0) {
            authLpAddXfg = a.amountXfg; authLpAddHeat = a.amountHeat; authLpAddShares = a.lpShares;
          }
        }
        if (f.type() == typeid(TransactionExtraLpRemoveAuth)) {
          const auto& r = boost::get<TransactionExtraLpRemoveAuth>(f);
          authLpRemoveShares = r.lpSharesBurned;
          authLpRemoveXfg = r.minAmountXfg;
          authLpRemoveHeat = r.minAmountHeat;
        }
      }
      // The RETIRED legacy LP tags (TransactionExtraAmmAddLiquidity /
      // TransactionExtraAmmRemoveLiquidity) used to be settled here, applying the
      // tag's self-asserted amounts straight into m_ammPool. They were removed
      // because that code is unreachable AND dangerous:
      //   - unreachable for v11+ regular transactions: validateSettlement rejects
      //     both tags ("legacy AMM LP tag is retired") under the same
      //     majorVersion >= BLOCK_MAJOR_VERSION_11 gate, before pushTransaction runs.
      //     Pre-v11 blocks never entered this branch either.
      //   - unreachable for the coinbase: prevalidate_miner_transaction rejects
      //     them via the isHeatwaveTag-derived check, and runs before
      //     pushTransaction.
      //   - dangerous: it took amounts with no input backing, and `+=` could wrap
      //     (reserveXfg += UINT64_MAX yields reserveXfg - 1).
      // Only the v11+ LpAddAuth / LpRemoveAuth path below settles LP now.
      //
      // CAVEAT (checked, not assumed): rebuildCache() replays blocks via
      // pushTransaction WITHOUT running validateSettlement or
      // prevalidate_miner_transaction, so a mined block carrying one of these tags
      // would replay differently under this code. No such block exists: v11 is the
      // HEATWAVE/HEARTH release and mainnet has never activated it (commit
      // 35ef0b7b5: "Mainnet v11 is not active"), so no HEARTH, CD, HEAT, LP or
      // atomic-swap transaction has ever been mined, and the deleted branch could
      // never have run. Testnet has been at v11 since height 30 but its history is
      // already scheduled for a reset by that same commit, so it is moot there too.
      // The archive version bump below (15 -> 16) still forces a clean rebuild so
      // no cache can carry reserves computed by the deleted branch.

      // v11+ auth-only LP add
      if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11 &&
          (authLpAddXfg > 0 || authLpAddHeat > 0)) {
        // The declared shares — validateSettlement held them to at most what
        // the deposit earns — so the reversal can remove exactly these.
        const uint64_t shares = authLpAddShares;
        m_ammPool.reserveXfg += authLpAddXfg;
        m_ammPool.reserveHeat += authLpAddHeat;
        m_ammPool.totalLpShares += shares;
        for (uint16_t o = 0; o < transaction.tx.outputs.size(); ++o) {
          if (termOf(transaction.tx.outputs[o].target) == parameters::DEPOSIT_TERM_LP) {
            uint64_t gidx = transaction.m_global_output_indexes[o];
            m_lpCommitmentShares[gidx] = shares;
            m_lpCommitTxGidx[transactionHash] = gidx;
            break;
          }
        }
        logger(INFO) << "LP add settled (auth): +" << m_currency.formatAmount(authLpAddXfg)
                     << " XFG, +" << m_currency.formatAmount(authLpAddHeat)
                     << " HEAT → " << shares << " LP shares";
      }

      // v11+ auth-only LP remove
      if (block.bl.majorVersion >= BLOCK_MAJOR_VERSION_11 &&
          authLpRemoveShares > 0) {
        uint64_t formulaXfg = 0, formulaHeat = 0;
        ammGetWithdrawalAmounts(authLpRemoveShares, m_ammPool.totalLpShares,
          m_ammPool.reserveXfg, m_ammPool.reserveHeat, formulaXfg, formulaHeat);
        const uint64_t amountXfg = authLpRemoveXfg;
        const uint64_t amountHeat = authLpRemoveHeat;
        if (formulaXfg < amountXfg || formulaHeat < amountHeat ||
            m_ammPool.reserveXfg < amountXfg || m_ammPool.reserveHeat < amountHeat ||
            m_ammPool.totalLpShares < authLpRemoveShares) {
          logger(ERROR, BRIGHT_RED) << "LP remove settlement: invariant violation";
          return false;
        }
        m_ammPool.reserveXfg -= amountXfg;
        m_ammPool.reserveHeat -= amountHeat;
        m_ammPool.totalLpShares -= authLpRemoveShares;
        // Record actual deltas for exact popBlock reversal.
        if (m_blockLpRemoveAmounts.empty() ||
            m_blockLpRemoveAmounts.back().first != block.height) {
          m_blockLpRemoveAmounts.push_back({block.height, {}});
        }
        m_blockLpRemoveAmounts.back().second.push_back({amountXfg, amountHeat});
        logger(INFO) << "LP remove settled (auth): -" << m_currency.formatAmount(amountXfg)
                     << " XFG, -" << m_currency.formatAmount(amountHeat)
                     << " HEAT, burned " << authLpRemoveShares << " LP shares";
      }

      // Limit order deposit/withdraw state mutations (v11+)
      for (const auto& field : tx_extra_fields) {
        if (field.type() == typeid(TransactionExtraLimitDeposit)) {
          const auto& dep = boost::get<TransactionExtraLimitDeposit>(field);
          if (dep.side == 1) {
            // SELL_XFG: deposit XFG into pending reserves
            if (m_ammPool.pendingXfg > UINT64_MAX - dep.amount) {
              logger(ERROR, BRIGHT_RED) << "Limit deposit: pending XFG reserve overflow";
              return false;
            }
            m_ammPool.pendingXfg += dep.amount;
          } else {
            // BUY_XFG: deposit HEAT into pending reserves
            if (m_ammPool.pendingHeat > UINT64_MAX - dep.amount) {
              logger(ERROR, BRIGHT_RED) << "Limit deposit: pending HEAT reserve overflow";
              return false;
            }
            m_ammPool.pendingHeat += dep.amount;
          }
          m_limitDeposits[dep.orderId] = LimitDepositInfo{
            dep.side, dep.amount, dep.targetPrice, dep.expiration,
            dep.addressHash, false};
          m_limitDeposits[dep.orderId].depositedAmount = dep.amount;
          m_limitDeposits[dep.orderId].createdHeight = block.height;
          indexLimitOrder(dep.orderId);
        } else if (field.type() == typeid(TransactionExtraAuntPolFund)) {
          const auto& fund = boost::get<TransactionExtraAuntPolFund>(field);
          if (m_auntPolHearthHeatReserve > UINT64_MAX - fund.amount) {
            logger(ERROR, BRIGHT_RED) << "AuntPoLHearth HEAT reserve overflow";
            return false;
          }
          m_auntPolHearthHeatReserve += fund.amount;
        } else if (field.type() == typeid(TransactionExtraOrderCancel)) {
          const auto& cancel = boost::get<TransactionExtraOrderCancel>(field);
          auto depIt = m_limitDeposits.find(cancel.orderId);
          if (depIt != m_limitDeposits.end() && !depIt->second.withdrawn) {
            depIt->second.expired = true;
            indexLimitOrder(cancel.orderId);
          }
        } else if (field.type() == typeid(TransactionExtraLimitWithdraw)) {
          const auto& wd = boost::get<TransactionExtraLimitWithdraw>(field);
          auto depIt = m_limitDeposits.find(wd.orderId);
          // Apply only after validation already enforced conservation; double-check.
          // Expired deposits are claimable (remaining deposit + fill proceeds).
          if (depIt != m_limitDeposits.end() && !depIt->second.withdrawn) {
            uint8_t addressData[sizeof(wd.spendPublicKey) + sizeof(wd.viewPublicKey)];
            memcpy(addressData, wd.spendPublicKey.data, sizeof(wd.spendPublicKey));
            memcpy(addressData + sizeof(wd.spendPublicKey), wd.viewPublicKey.data, sizeof(wd.viewPublicKey));
            Crypto::Hash computedAddressHash;
            Crypto::cn_fast_hash(addressData, sizeof(addressData), computedAddressHash);
            if (memcmp(computedAddressHash.data, depIt->second.addressHash.data, 32) != 0) {
              logger(ERROR, BRIGHT_RED) << "Limit withdraw ownership check failed: address hash mismatch";
              return false;
            }
            Crypto::Hash authHash = getLimitWithdrawAuthHash(wd.orderId, depIt->second.addressHash, wd.outputsHash);
            if (!Crypto::check_signature(authHash, wd.spendPublicKey, wd.proof)) {
              logger(ERROR, BRIGHT_RED) << "Limit withdraw ownership check failed: signature mismatch";
              return false;
            }
            if (depIt->second.side == 1) {
              if (m_ammPool.pendingXfg >= depIt->second.amount)
                m_ammPool.pendingXfg -= depIt->second.amount;
            } else {
              if (m_ammPool.pendingHeat >= depIt->second.amount)
                m_ammPool.pendingHeat -= depIt->second.amount;
            }
            depIt->second.withdrawnAmount = depIt->second.amount;
            depIt->second.withdrawn = true;
            depIt->second.withdrawnHeight = block.height;
            indexLimitOrder(wd.orderId);
            g_orderbookMempool.cancelOrder(wd.orderId);
          }
        }
      }
    }
  }

  SpendTally spends;
  tallyLegacySpends(transaction.tx, spends);
  m_legacySpendCap.addSpends(spends, block.bl.majorVersion < BLOCK_MAJOR_VERSION_11);
  for (const auto& created : commitmentsCreated) {
    addCreatedCommitment(created.spendability, created.asset, created.amount);
  }
  for (const UsableRingOutput& usable : usableRingOutputsOf(transaction.tx, block.height, block.bl.majorVersion)) {
    m_usableRingOutputs.add(usable);
  }

  guard.commit();
  return true;
}

void CryptoNote::Blockchain::popTransaction(const Transaction& transaction, const Crypto::Hash& transactionHash,
                                            uint32_t height, uint8_t majorVersion) {
  TxIndex transactionIndex = m_indexManager.transactionMap().at(transactionHash);

  // v11+: re-derive the explicit bonus attribution for split reversal.
  std::map<uint32_t, uint64_t> bonusByInput;
  if (majorVersion >= BLOCK_MAJOR_VERSION_11) {
    uint64_t txClaimedBonus = 0;
    if (!getCdBonusClaims(transaction, bonusByInput, txClaimedBonus)) {
      logger(ERROR, BRIGHT_RED) << "Blockchain consistency broken - cannot parse CD bonus claims on pop for tx " << transactionHash;
    }
  }

  for (size_t outputIndex = 0; outputIndex < transaction.outputs.size(); ++outputIndex) {
    const TransactionOutput& output = transaction.outputs[transaction.outputs.size() - 1 - outputIndex];
    if (output.target.type() == typeid(KeyOutput)) {
      auto amountOutputs = m_indexManager.outputs().find(output.amount);
      if (amountOutputs == m_indexManager.outputs().end()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find specific amount in outputs map.";
        continue;
      }

      if (amountOutputs->second.empty()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - output array for specific amount is empty.";
        continue;
      }

      if (amountOutputs->second.back().first.block != transactionIndex.block || amountOutputs->second.back().first.transaction != transactionIndex.transaction) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - invalid transaction index.";
        continue;
      }

      if (amountOutputs->second.back().second != transaction.outputs.size() - 1 - outputIndex) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - invalid output index.";
        continue;
      }

      amountOutputs->second.pop_back();
      if (amountOutputs->second.empty()) {
        m_indexManager.outputs().erase(amountOutputs);
      }
    } else if (output.target.type() == typeid(MultisignatureOutput)) {
      auto amountOutputs = m_indexManager.multisigOutputs().find(output.amount);
      if (amountOutputs == m_indexManager.multisigOutputs().end()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find specific amount in outputs map.";
        continue;
      }

      if (amountOutputs->second.empty()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - output array for specific amount is empty.";
        continue;
      }

      if (amountOutputs->second.back().isUsed) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - attempting to remove used output.";
        continue;
      }

      if (amountOutputs->second.back().transactionIndex.block != transactionIndex.block || amountOutputs->second.back().transactionIndex.transaction != transactionIndex.transaction) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - invalid transaction index.";
        continue;
      }

      if (amountOutputs->second.back().outputIndex != transaction.outputs.size() - 1 - outputIndex) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - invalid output index.";
        continue;
      }

      amountOutputs->second.pop_back();
      if (amountOutputs->second.empty()) {
        m_indexManager.multisigOutputs().erase(amountOutputs);
      }
    } else if (output.target.type() == typeid(TransactionOutputSwapEscrow)) {
      auto amountOutputs = m_indexManager.swapEscrowOutputs().find(output.amount);
      if (amountOutputs == m_indexManager.swapEscrowOutputs().end()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find specific amount in swap escrow outputs map.";
        continue;
      }

      if (amountOutputs->second.empty()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - swap escrow output array for specific amount is empty.";
        continue;
      }

      if (amountOutputs->second.back().isUsed) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - attempting to remove used swap escrow output.";
        continue;
      }

      if (amountOutputs->second.back().transactionIndex.block != transactionIndex.block || amountOutputs->second.back().transactionIndex.transaction != transactionIndex.transaction) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - invalid swap escrow transaction index.";
        continue;
      }

      if (amountOutputs->second.back().outputIndex != transaction.outputs.size() - 1 - outputIndex) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - invalid swap escrow output index.";
        continue;
      }

      amountOutputs->second.pop_back();
      if (amountOutputs->second.empty()) {
        m_indexManager.swapEscrowOutputs().erase(amountOutputs);
      }
    } else if (isTermKeyOutput(output.target)) {
      auto amountOutputs = m_indexManager.commitmentOutputs().find(output.amount);
      if (amountOutputs == m_indexManager.commitmentOutputs().end()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find specific amount in commitment outputs map.";
        continue;
      }

      if (amountOutputs->second.empty()) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - commitment output array for specific amount is empty.";
        continue;
      }

      const uint32_t poppedTerm = termKeyOutputOf(output.target)->term;
      removeCreatedCommitment(ringSpendabilityOf(poppedTerm, majorVersion, transactionIndex.transaction == 0),
                              classifyCommitmentTermAsset(poppedTerm), output.amount);
      amountOutputs->second.pop_back();
      if (amountOutputs->second.empty()) {
        m_indexManager.commitmentOutputs().erase(amountOutputs);
      }
      // Reverse CD locked supply tracking
      if (m_totalCdLocked >= output.amount) {
        m_totalCdLocked -= output.amount;
      }
      // Reverse DIGM supply for DIGM colored coin outputs
      if (m_digmSupply >= output.amount) {
        const TermKeyOutput commitOut = *termKeyOutputOf(output.target);
        if (commitOut.term == parameters::DIGM_TERM) {
          m_digmSupply -= output.amount;
        }
      }
      // Reverse pool-locked reserves
      {
        const TermKeyOutput commitOut = *termKeyOutputOf(output.target);
        if (commitOut.term == parameters::DEPOSIT_TERM_POOL_XFG) {
          if (m_poolLockedXfg >= output.amount) m_poolLockedXfg -= output.amount;
        } else if (commitOut.term == parameters::DEPOSIT_TERM_POOL_HEAT) {
          if (m_poolLockedHeat >= output.amount) m_poolLockedHeat -= output.amount;
        }
      }
      // Reverse the CD's entry in the earning denominator and its maturity
      // schedule. Mirrors the pushTransaction branch exactly (same exclusions,
      // same creation height). If this block closed an epoch, popBlock then
      // restores m_heatOnDeposit wholesale from the pre-block snapshot, which
      // also undoes that boundary's maturity drop; the schedule itself is
      // never edited by the boundary, so it needs no restore.
      {
        const TermKeyOutput commitOut = *termKeyOutputOf(output.target);
        if (commitOut.term > 0 && commitOut.term != parameters::HEAT_TERM &&
            commitOut.term != parameters::DEPOSIT_TERM_POOL_XFG &&
            commitOut.term != parameters::DEPOSIT_TERM_POOL_HEAT &&
            commitOut.term != parameters::DEPOSIT_TERM_LP &&
            commitOut.term != parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG) {
          if (m_heatOnDeposit >= output.amount) m_heatOnDeposit -= output.amount;
          const uint64_t lastCreditedEpoch =
              m_currency.cdLastCreditedEpoch(transactionIndex.block, commitOut.term);
          auto expIt = m_cdExpiryByEpoch.find(lastCreditedEpoch);
          if (expIt != m_cdExpiryByEpoch.end()) {
            expIt->second = (expIt->second >= output.amount) ? (expIt->second - output.amount) : 0;
            if (expIt->second == 0) m_cdExpiryByEpoch.erase(expIt);
          }
        }
      }
    }
  }

  SpendTally spends;
  tallyLegacySpends(transaction, spends);
  m_legacySpendCap.removeSpends(spends, majorVersion < BLOCK_MAJOR_VERSION_11);
  const std::vector<UsableRingOutput> usable = usableRingOutputsOf(transaction, height, majorVersion);
  for (auto output = usable.rbegin(); output != usable.rend(); ++output) {
    m_usableRingOutputs.remove(*output);
  }

  for (size_t inputIndex = 0; inputIndex < transaction.inputs.size(); ++inputIndex) {
    const auto& input = transaction.inputs[inputIndex];
    if (input.type() == typeid(KeyInput)) {
      size_t count = m_indexManager.spentKeys().erase(::boost::get<KeyInput>(input).keyImage);
      if (count != 1) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find spent key.";
      }
    } else if (input.type() == typeid(MultisignatureInput)) {
      const MultisignatureInput& in = ::boost::get<MultisignatureInput>(input);
      auto& amountOutputs = m_indexManager.multisigOutputs()[in.amount];
      if (!amountOutputs[in.outputIndex].isUsed) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - multisignature output not marked as used.";
      }

      amountOutputs[in.outputIndex].isUsed = false;
    } else if (input.type() == typeid(TransactionInputSwapNoteRefund)) {
      size_t count = m_indexManager.spentKeys().erase(::boost::get<TransactionInputSwapNoteRefund>(input).keyImage);
      if (count != 1) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find spent swap note refund key.";
      }
    } else if (input.type() == typeid(TransactionInputSwapEscrow)) {
      const TransactionInputSwapEscrow& in = ::boost::get<TransactionInputSwapEscrow>(input);
      size_t count = m_indexManager.spentKeys().erase(in.keyImage);
      if (count != 1) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find spent swap escrow key.";
      }
      auto txIt = m_indexManager.transactionMap().find(in.escrowTxId);
      auto amountIt = m_indexManager.swapEscrowOutputs().find(in.amount);
      if (txIt != m_indexManager.transactionMap().end() && amountIt != m_indexManager.swapEscrowOutputs().end()) {
        for (auto& usage : amountIt->second) {
          if (usage.transactionIndex.block == txIt->second.block &&
              usage.transactionIndex.transaction == txIt->second.transaction &&
              usage.outputIndex == in.escrowOutputIndex) {
            usage.isUsed = false;
            break;
          }
        }
      } else {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot unmark swap escrow output usage.";
      }
    } else if (input.type() == typeid(TransactionInputCommitmentSpend)) {
      const auto& cin = ::boost::get<TransactionInputCommitmentSpend>(input);
      size_t count = m_indexManager.spentKeys().erase(cin.keyImage);
      if (count != 1) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find spent commitment key.";
      }
      // Reverse: restore locked supply and fee pool, un-spend vault UTXOs
      m_totalCdLocked += cin.amount;
      if (cin.claimedInterest > 0) {
        // v11+: reverse the base/bonus split using the same explicit
        // attribution as connect.
        uint64_t bonusForInput = 0;
        auto bIt = bonusByInput.find(static_cast<uint32_t>(inputIndex));
        if (bIt != bonusByInput.end()) bonusForInput = bIt->second;
        uint64_t baseClaim = (cin.claimedInterest > bonusForInput)
            ? (cin.claimedInterest - bonusForInput) : 0;
        if (m_feePoolBalance <= UINT64_MAX - baseClaim)
          m_feePoolBalance += baseClaim;
        if (m_bonusVaultBalance <= UINT64_MAX - bonusForInput)
          m_bonusVaultBalance += bonusForInput;
        if (m_totalCdInterestPaid >= cin.claimedInterest) {
          m_totalCdInterestPaid -= cin.claimedInterest;
        }
        // NOTE: the vault spend record is per-TRANSACTION, not per-input. It is
        // consumed once, after the input loop — erasing it here let the first
        // interest-claiming input swallow the record while later inputs restored
        // m_feePoolBalance with nothing un-spent behind it.
      }
    } else if (input.type() == typeid(TransactionInputCommitmentTransfer)) {
      const auto& xfer = ::boost::get<TransactionInputCommitmentTransfer>(input);
      size_t count = m_indexManager.spentKeys().erase(xfer.keyImage);
      if (count != 1) {
        logger(ERROR, BRIGHT_RED) <<
          "Blockchain consistency broken - cannot find spent commitment transfer key.";
      }
    }
  }

  // Un-spend the vault UTXOs this transaction consumed. The record is keyed by
  // transaction, so it is consumed exactly once here rather than inside the
  // input loop above.
  {
    auto vaultIt = m_vaultSpentByTx.find(transactionHash);
    if (vaultIt != m_vaultSpentByTx.end()) {
      m_vault.unSpendUtxos(vaultIt->second.cdPoolIndices);
      m_vault.unSpendUtxos(vaultIt->second.bonusVaultIndices);
      m_vaultSpentByTx.erase(vaultIt);
    }
  }

  // Mirror of the HEAT-supply credit in pushTransaction. The premium is taken
  // from the connect record, not recomputed: by the time this runs the block's
  // TWAP contribution has already been unwound. The premium XFG is
  // deterministic from the tag, so it is recomputed from the block version.
  {
    auto premiumIt = m_mintPremiumHeatByTx.find(transactionHash);
    const uint64_t premiumHeat = premiumIt != m_mintPremiumHeatByTx.end() ? premiumIt->second : 0;
    if (premiumIt != m_mintPremiumHeatByTx.end()) m_mintPremiumHeatByTx.erase(premiumIt);

    std::vector<TransactionExtraField> supplyFields;
    if (parseTransactionExtraAt(transaction.extra, supplyFields, majorVersion)) {
      for (const auto& f : supplyFields) {
        if (f.type() == typeid(TransactionExtraHeatMintAuth)) {
          const auto& auth = boost::get<TransactionExtraHeatMintAuth>(f);
          const uint64_t minted = auth.heatMinted;
          const uint64_t created = (minted > UINT64_MAX - premiumHeat) ? UINT64_MAX : minted + premiumHeat;
          m_heatSupply = (m_heatSupply >= created) ? (m_heatSupply - created) : 0;
          m_auntPolHearthHeatReserve = (m_auntPolHearthHeatReserve >= premiumHeat)
              ? (m_auntPolHearthHeatReserve - premiumHeat) : 0;
          if (mintPremiumFundsXfgLeg(majorVersion)) {
            const uint64_t premiumXfg = heatMintPremiumXfg(auth.xfgBurned, majorVersion);
            m_auntPolHearthPendingXfg = (m_auntPolHearthPendingXfg >= premiumXfg)
                ? (m_auntPolHearthPendingXfg - premiumXfg) : 0;
          }
          break;
        }
      }
    }
  }

  if (majorVersion >= BLOCK_MAJOR_VERSION_11) {
    const uint64_t remintBurn = declaredRemintBurn(transaction);
    m_remintBurnedXfg = m_remintBurnedXfg >= remintBurn ? m_remintBurnedXfg - remintBurn : 0;
    const uint64_t cdFee = declaredCdCreationFee(transaction);
    m_auntPolHearthPendingXfg = m_auntPolHearthPendingXfg >= cdFee ? m_auntPolHearthPendingXfg - cdFee : 0;
  }
  if (majorVersion >= BLOCK_MAJOR_VERSION_11) {
    const uint64_t heatDust = declaredHeatDust(transaction);
    m_auntPolHearthHeatReserve = m_auntPolHearthHeatReserve >= heatDust ? m_auntPolHearthHeatReserve - heatDust : 0;
  }

  m_paymentIdIndex.remove(transaction);

  size_t count = m_indexManager.transactionMap().erase(transactionHash);
  if (count != 1) {
    logger(ERROR, BRIGHT_RED) <<
      "Blockchain consistency broken - cannot find transaction by hash.";
  }

  // Reverse AMM state mutations — swap settlement + LP operations
  std::vector<TransactionExtraField> tx_extra_fields;
  if (heatwaveStateTagsApply(majorVersion) &&
      parseTransactionExtraAt(transaction.extra, tx_extra_fields, majorVersion)) {
    for (auto it = tx_extra_fields.rbegin(); it != tx_extra_fields.rend(); ++it) {
      const auto& field = *it;
      if (field.type() == typeid(TransactionExtraAmmSwapAuth)) {
        const auto& auth = boost::get<TransactionExtraAmmSwapAuth>(field);
        // Exact inverse of the settlement in pushTransaction — the same
        // TWAP (blocks below this one), so the same CD share.
        const bool xfgIn = auth.direction == 0;
        const SwapCdShare cd = swapCdShare(auth.direction, auth.outputAmount,
                                           hearthOraclePriceBefore(height), majorVersion);
        uint64_t& reserveIn = xfgIn ? m_ammPool.reserveXfg : m_ammPool.reserveHeat;
        uint64_t& reserveOut = xfgIn ? m_ammPool.reserveHeat : m_ammPool.reserveXfg;
        reserveIn = reserveIn >= auth.inputAmount ? reserveIn - auth.inputAmount : 0;
        reserveOut += auth.outputAmount + cd.fromReserve;
        m_ammPool.cdHearthFeeAccumulator = m_ammPool.cdHearthFeeAccumulator >= cd.heat
            ? m_ammPool.cdHearthFeeAccumulator - cd.heat : 0;
        if (!xfgIn) m_cdFeeHeatFromXfg = m_cdFeeHeatFromXfg >= cd.heat ? m_cdFeeHeatFromXfg - cd.heat : 0;
        break;
      } else if (field.type() == typeid(TransactionExtraLpAddAuth)) {
        // Auth-only LP add reversal. The legacy-tag path that used to be handled
        // alongside this is gone, so there is no hasLegacy disambiguation left.
        const auto& a = boost::get<TransactionExtraLpAddAuth>(field);
        if (majorVersion >= BLOCK_MAJOR_VERSION_11 && (a.amountXfg > 0 || a.amountHeat > 0)) {
          // Exactly the shares the push minted (the declared ones). Recomputing
          // them from the post-deposit pool was off by rounding, and for the
          // first deposit used the proportional formula instead of the root.
          const uint64_t shares = a.lpShares;
          if (m_ammPool.reserveHeat >= a.amountHeat) m_ammPool.reserveHeat -= a.amountHeat;
          if (m_ammPool.reserveXfg >= a.amountXfg) m_ammPool.reserveXfg -= a.amountXfg;
          if (m_ammPool.totalLpShares >= shares) m_ammPool.totalLpShares -= shares;
          auto lpIt = m_lpCommitTxGidx.find(transactionHash);
          if (lpIt != m_lpCommitTxGidx.end()) {
            m_lpCommitmentShares.erase(lpIt->second);
            m_lpCommitTxGidx.erase(lpIt);
          }
        }
      } else if (field.type() == typeid(TransactionExtraLpRemoveAuth)) {
        // Auth-only LP remove reversal.
        const auto& a = boost::get<TransactionExtraLpRemoveAuth>(field);
        if (a.lpSharesBurned > 0 && majorVersion >= BLOCK_MAJOR_VERSION_11) {
          uint64_t amountXfg = 0, amountHeat = 0;
          if (!m_blockLpRemoveAmounts.empty() &&
              m_blockLpRemoveAmounts.back().first == height &&
              !m_blockLpRemoveAmounts.back().second.empty()) {
            amountXfg  = m_blockLpRemoveAmounts.back().second.back().first;
            amountHeat = m_blockLpRemoveAmounts.back().second.back().second;
            m_blockLpRemoveAmounts.back().second.pop_back();
          } else {
            amountXfg = a.minAmountXfg;
            amountHeat = a.minAmountHeat;
          }
          m_ammPool.totalLpShares += a.lpSharesBurned;
          m_ammPool.reserveHeat += amountHeat;
          m_ammPool.reserveXfg += amountXfg;
        }
      } else if (field.type() == typeid(TransactionExtraAuntPolFund)) {
        const auto& fund = boost::get<TransactionExtraAuntPolFund>(field);
        if (m_auntPolHearthHeatReserve >= fund.amount) m_auntPolHearthHeatReserve -= fund.amount;
      } else if (field.type() == typeid(TransactionExtraLimitDeposit)) {
        const auto& dep = boost::get<TransactionExtraLimitDeposit>(field);
        // Rollback: undo the pending deposit addition. Use the ORIGINAL deposit
        // amount (fills may have already consumed part of it this block; their
        // reversal runs separately and the two are commutative).
        uint64_t deposited = dep.amount;
        auto depIt = m_limitDeposits.find(dep.orderId);
        if (depIt != m_limitDeposits.end()) deposited = depIt->second.depositedAmount;
        if (dep.side == 1) {
          if (m_ammPool.pendingXfg >= deposited)
            m_ammPool.pendingXfg -= deposited;
        } else {
          if (m_ammPool.pendingHeat >= deposited)
            m_ammPool.pendingHeat -= deposited;
        }
        m_limitDeposits.erase(dep.orderId);
        indexLimitOrder(dep.orderId);
      } else if (field.type() == typeid(TransactionExtraOrderCancel)) {
        const Crypto::Hash& orderId = boost::get<TransactionExtraOrderCancel>(field).orderId;
        auto depIt = m_limitDeposits.find(orderId);
        if (depIt != m_limitDeposits.end()) {
          depIt->second.expired = false;
          indexLimitOrder(orderId);
        }
      } else if (field.type() == typeid(TransactionExtraLimitWithdraw)) {
        const auto& wd = boost::get<TransactionExtraLimitWithdraw>(field);
        auto depIt = m_limitDeposits.find(wd.orderId);
        if (depIt != m_limitDeposits.end()) {
          // Rollback: restore exactly what the withdraw consumed. Settlement
          // runs before fills, so the consumed amount is the pre-fill balance
          // recorded at settlement time — not the current amount (fills of
          // this block have already been reversed when this runs).
          uint64_t restored = depIt->second.withdrawnAmount;
          if (restored == 0 && depIt->second.withdrawn) {
            // Upgrade edge case: withdrawn by a pre-withdrawnAmount binary.
            // With fills already reversed, the current amount equals what the
            // withdraw consumed at settlement time.
            restored = depIt->second.amount;
          }
          if (depIt->second.side == 1) {
            m_ammPool.pendingXfg += restored;
          } else {
            m_ammPool.pendingHeat += restored;
          }
          depIt->second.withdrawnAmount = 0;
          depIt->second.withdrawn = false;
          depIt->second.withdrawnHeight = 0;
          indexLimitOrder(wd.orderId);
        }
      }
    }
  }

}

void CryptoNote::Blockchain::popTransactions(const BlockEntry& block, const Crypto::Hash& minerTransactionHash) {
  for (size_t i = 0; i < block.transactions.size() - 1; ++i) {
    popTransaction(block.transactions[block.transactions.size() - 1 - i].tx, block.bl.transactionHashes[block.transactions.size() - 2 - i], block.height, block.bl.majorVersion);
  }

  popTransaction(block.bl.baseTransaction, minerTransactionHash, block.height, block.bl.majorVersion);
}

  bool CryptoNote::Blockchain::validateSwapEscrowInput(const TransactionInputSwapEscrow &input, const Crypto::Hash &transactionHash, const Crypto::Hash &transactionPrefixHash, const std::vector<Crypto::Signature> &transactionSignatures) {
    (void)transactionHash;
    if (input.mode > 1) {
      logger(DEBUGGING) << "Swap escrow input with invalid mode";
      return false;
    }
    if (transactionSignatures.size() != 1) {
      logger(DEBUGGING) << "Swap escrow input must carry exactly one signature";
      return false;
    }

    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

    // M-2: subgroup check. Every other spendable input type rejects key images
    // outside the prime-order subgroup (check_tx_input, checkCommitmentSpendInput,
    // checkCommitmentTransferInput, core::handle_incoming_tx). SwapEscrow was the
    // one type missing it — contained today by dual marking (spentKeys + the
    // escrow usage entry), but it must not rely on that alone.
    static const Crypto::KeyImage I = { { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
    static const Crypto::KeyImage L = { { 0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10 } };
    if (!(scalarmultKey(input.keyImage, L) == I)) {
      logger(ERROR, BRIGHT_RED) << "Swap escrow key image not in valid Ed25519 domain";
      return false;
    }

    // Resolve the funding transaction and its output.
    auto txIt = m_indexManager.transactionMap().find(input.escrowTxId);
    if (txIt == m_indexManager.transactionMap().end()) {
      logger(DEBUGGING) << "Swap escrow input references unknown funding tx";
      return false;
    }
    const TransactionEntry& entry = transactionByIndex(txIt->second);
    if (input.escrowOutputIndex >= entry.tx.outputs.size()) {
      logger(DEBUGGING) << "Swap escrow input output index out of range";
      return false;
    }
    const TransactionOutput& out = entry.tx.outputs[input.escrowOutputIndex];
    if (out.target.type() != typeid(TransactionOutputSwapEscrow)) {
      logger(DEBUGGING) << "Swap escrow input references a non-escrow output";
      return false;
    }
    if (out.amount != input.amount) {
      logger(DEBUGGING) << "Swap escrow input amount mismatch";
      return false;
    }
    const TransactionOutputSwapEscrow& escrow = ::boost::get<TransactionOutputSwapEscrow>(out.target);

    // The funding transaction must be mature (all its outputs unlockable).
    if (!is_tx_spendtime_unlocked(entry.tx.unlockTime)) {
      logger(DEBUGGING) << "Swap escrow funding tx is still locked";
      return false;
    }

    // Double-spend: both claim and refund mark the same usage entry.
    auto amountIt = m_indexManager.swapEscrowOutputs().find(input.amount);
    if (amountIt == m_indexManager.swapEscrowOutputs().end()) {
      logger(DEBUGGING) << "Swap escrow output not indexed";
      return false;
    }
    bool foundUsage = false;
    for (auto& usage : amountIt->second) {
      if (usage.transactionIndex.block == txIt->second.block &&
          usage.transactionIndex.transaction == txIt->second.transaction &&
          usage.outputIndex == input.escrowOutputIndex) {
        if (usage.isUsed) {
          logger(DEBUGGING) << "Swap escrow output already spent";
          return false;
        }
        foundUsage = true;
        break;
      }
    }
    if (!foundUsage) {
      logger(DEBUGGING) << "Swap escrow output usage entry missing";
      return false;
    }

    // Timeout gating: claim before, refund after.
    const uint32_t currentHeight = getCurrentBlockchainHeight();
    if (input.mode == 0) {
      if (currentHeight >= escrow.refundTimeout) {
        logger(DEBUGGING) << "Swap escrow claim after refund timeout";
        return false;
      }
      // The claim signature is the completed MuSig2 adaptor aggregate over
      // the deterministic claim tx prefix. The session challenge commits to
      // R_agg + T and the partials use s_i = k_eff - c*a_i*x_i — the same
      // convention as generate_signature — so the adapted aggregate is a
      // standard Schnorr signature under the joint claim key.
      if (!Crypto::check_signature(transactionPrefixHash, escrow.claimKey, transactionSignatures[0])) {
        logger(DEBUGGING) << "Swap escrow claim signature invalid";
        return false;
      }
    } else {
      if (currentHeight < escrow.refundTimeout) {
        logger(DEBUGGING) << "Swap escrow refund before refund timeout";
        return false;
      }
      if (!Crypto::check_signature(transactionPrefixHash, escrow.refundKey, transactionSignatures[0])) {
        logger(DEBUGGING) << "Swap escrow refund signature invalid";
        return false;
      }
    }

    return true;
  }

  bool CryptoNote::Blockchain::validateSwapNoteRefundInput(const TransactionInputSwapNoteRefund &input, const Crypto::Hash &transactionPrefixHash, const std::vector<Crypto::Signature> &transactionSignatures, uint32_t *pmaxRelatedBlockHeight, uint8_t blockMajorVersion) {
    std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

    const uint8_t version = blockMajorVersion != 0 ? blockMajorVersion : nextBlockMajorVersion();
    if (version < BLOCK_MAJOR_VERSION_11) {
      logger(DEBUGGING) << "Swap note refund input before v11";
      return false;
    }
    if (transactionSignatures.size() != 1) {
      logger(DEBUGGING) << "Swap note refund input must carry exactly one signature";
      return false;
    }
    if (getCurrentBlockchainHeight() < input.refundHeight) {
      logger(DEBUGGING) << "Swap note refund before refund height";
      return false;
    }

    auto asPoint = [](const Crypto::KeyImage& image) {
      Crypto::EllipticCurvePoint point;
      std::memcpy(&point, &image, sizeof(point));
      return point;
    };
    if (!Crypto::isKnownSignatureScheme(input.refundScheme)) {
      logger(DEBUGGING) << "Swap note refund carries an unknown signature scheme";
      return false;
    }
    if (!Crypto::isPrimeOrderPoint(input.partyAKey) || !Crypto::isPrimeOrderPoint(input.partyBKey) ||
        !Crypto::isPrimeOrderPoint(input.refundKey) || !Crypto::isPrimeOrderPoint(asPoint(input.keyImage)) ||
        !Crypto::isPrimeOrderPoint(asPoint(input.partyAKeyImage)) ||
        !Crypto::isPrimeOrderPoint(asPoint(input.partyBKeyImage))) {
      logger(DEBUGGING) << "Swap note refund carries a key outside the prime-order subgroup";
      return false;
    }

    if (have_tx_keyimg_as_spent(input.keyImage)) {
      logger(DEBUGGING) << "Swap note refund key image already spent: " << Common::podToHex(input.keyImage);
      return false;
    }

    auto txIt = m_indexManager.transactionMap().find(input.fundingTxId);
    if (txIt == m_indexManager.transactionMap().end()) {
      logger(DEBUGGING) << "Swap note refund references unknown funding tx";
      return false;
    }
    const TransactionEntry& entry = transactionByIndex(txIt->second);
    if (input.outputIndex >= entry.tx.outputs.size()) {
      logger(DEBUGGING) << "Swap note refund output index out of range";
      return false;
    }
    const TransactionOutput& out = entry.tx.outputs[input.outputIndex];
    if (out.target.type() != typeid(KeyOutput) || out.amount != input.amount) {
      logger(DEBUGGING) << "Swap note refund references a different output";
      return false;
    }
    if (!is_tx_spendtime_unlocked(entry.tx.unlockTime)) {
      logger(DEBUGGING) << "Swap note refund funding tx is still locked";
      return false;
    }

    Crypto::SwapNoteTerms terms;
    terms.partyAKey = input.partyAKey;
    terms.partyBKey = input.partyBKey;
    terms.refundScheme = input.refundScheme;
    terms.refundKey = input.refundKey;
    terms.refundHeight = input.refundHeight;
    terms.binding = input.binding;
    terms.noteIndex = input.noteIndex;
    terms.amount = input.amount;
    Crypto::PublicKey noteKey;
    Crypto::PublicKey partyAPublic;
    if (!Crypto::swapNoteKey(terms, noteKey) || !Crypto::swapNotePartyAPublic(terms, partyAPublic)) {
      return false;
    }
    if (noteKey != ::boost::get<KeyOutput>(out.target).key) {
      logger(DEBUGGING) << "Swap note refund terms do not derive the funded key";
      return false;
    }

    Crypto::EllipticCurvePoint imageSum;
    if (!Crypto::addPoints(asPoint(input.partyAKeyImage), asPoint(input.partyBKeyImage), imageSum) ||
        std::memcmp(&imageSum, &input.keyImage, sizeof(imageSum)) != 0) {
      logger(DEBUGGING) << "Swap note refund key image is not the sum of the party key images";
      return false;
    }

    auto toProof = [](const SwapNoteKeyImageProof& proof) {
      Crypto::DLEQProof converted;
      converted.challenge = proof.challenge;
      converted.response = proof.response;
      return converted;
    };
    if (!Crypto::checkSwapNotePartialKeyImage(partyAPublic, noteKey, input.partyAKeyImage,
            Crypto::swapNoteKeyImageContext(input.binding, input.noteIndex, Crypto::SwapNoteRole::PartyA),
            toProof(input.partyAProof)) ||
        !Crypto::checkSwapNotePartialKeyImage(input.partyBKey, noteKey, input.partyBKeyImage,
            Crypto::swapNoteKeyImageContext(input.binding, input.noteIndex, Crypto::SwapNoteRole::PartyB),
            toProof(input.partyBProof))) {
      logger(DEBUGGING) << "Swap note refund key image proof invalid";
      return false;
    }

    if (!Crypto::check_signature(transactionPrefixHash, input.refundKey, transactionSignatures[0])) {
      logger(DEBUGGING) << "Swap note refund signature invalid";
      return false;
    }

    if (pmaxRelatedBlockHeight && txIt->second.block > *pmaxRelatedBlockHeight) {
      *pmaxRelatedBlockHeight = txIt->second.block;
    }
    return true;
  }

  bool CryptoNote::Blockchain::validateInput(const MultisignatureInput& input, const Crypto::Hash& transactionHash, const Crypto::Hash& transactionPrefixHash, const std::vector<Crypto::Signature>& transactionSignatures) {
  assert(input.signatureCount == transactionSignatures.size());
  MultisignatureOutputsContainer::const_iterator amountOutputs = m_indexManager.multisigOutputs().find(input.amount);
  if (amountOutputs == m_indexManager.multisigOutputs().end()) {
    logger(DEBUGGING) <<
      "Transaction << " << transactionHash << " contains multisignature input with invalid amount.";
    return false;
  }

  if (input.outputIndex >= amountOutputs->second.size()) {
    logger(DEBUGGING) <<
      "Transaction << " << transactionHash << " contains multisignature input with invalid outputIndex.";
    return false;
  }

  const MultisignatureOutputUsage& outputIndex = amountOutputs->second[input.outputIndex];
  if (outputIndex.isUsed) {
    logger(DEBUGGING) <<
      "Transaction << " << transactionHash << " contains double spending multisignature input.";
    return false;
  }

  const Transaction& outputTransaction = m_blocks[outputIndex.transactionIndex.block].transactions[outputIndex.transactionIndex.transaction].tx;
  if (!is_tx_spendtime_unlocked(outputTransaction.unlockTime)) {
    logger(DEBUGGING) <<
      "Transaction << " << transactionHash << " contains multisignature input which points to a locked transaction.";
    return false;
  }

  assert(outputTransaction.outputs[outputIndex.outputIndex].amount == input.amount);
  assert(outputTransaction.outputs[outputIndex.outputIndex].target.type() == typeid(MultisignatureOutput));
  const MultisignatureOutput& output = ::boost::get<MultisignatureOutput>(outputTransaction.outputs[outputIndex.outputIndex].target);
  if (input.signatureCount != output.requiredSignatureCount) {
    logger(DEBUGGING) <<
      "Transaction << " << transactionHash << " contains multisignature input with invalid signature count.";
    return false;
  }

  if (input.term != output.term) {
    logger(DEBUGGING) << "Transaction << " << transactionHash << " contains multisignature input with invalid term.";
    return false;
  }

  if (output.term != 0 && outputIndex.transactionIndex.block + output.term > getCurrentBlockchainHeight()) {
    logger(DEBUGGING) << "Transaction << " << transactionHash << " contains multisignature input that spends locked deposit output";
    return false;
  }

  size_t inputSignatureIndex = 0;
  size_t outputKeyIndex = 0;
  while (inputSignatureIndex < input.signatureCount) {
    if (outputKeyIndex == output.keys.size()) {
      logger(DEBUGGING) <<
        "Transaction << " << transactionHash << " contains multisignature input with invalid signatures.";
      return false;
    }

    if (Crypto::check_signature(transactionPrefixHash, output.keys[outputKeyIndex], transactionSignatures[inputSignatureIndex])) {
      ++inputSignatureIndex;
    }

    ++outputKeyIndex;
  }

  return true;
}

  bool CryptoNote::Blockchain::rollbackBlockchainTo(uint32_t height)
  {
    logger(INFO) << "Rolling back blockchain to " << height;
    while (height + 1 < m_blocks.size())
    {
      removeLastBlock();
    }
    logger(INFO) << "Rollback complete. Synchronization will resume.";
    return true;
  }
  bool CryptoNote::Blockchain::removeLastBlock()
  {
    if (m_blocks.empty())
    {
      logger(ERROR, BRIGHT_RED) << "Attempt to pop block from empty blockchain.";
      return false;
    }
    // Delegate to popBlock for full HEAT/AMM/epoch state reversal.
    Crypto::Hash blockHash = getBlockIdByHeight(m_blocks.back().height);
    popBlock(blockHash);
    return true;
  }

// Stored block versions never decrease with height, so the first block of each
// version is found by binary search and compared with the schedule's first block
// of that version. Versions without a fixed height (voted upgrades) are skipped.
// Requires fixed upgrade heights that do not decrease with version
// (Currency::hasIncreasingUpgradeSchedule, checked by core tests).
uint32_t CryptoNote::Blockchain::firstBlockWithWrongMajorVersion() {
  const uint32_t chainSize = static_cast<uint32_t>(m_blocks.size());
  if (!m_currency.hasIncreasingUpgradeSchedule()) {
    return chainSize;
  }
  uint32_t firstWrong = chainSize;
  for (uint8_t version = BLOCK_MAJOR_VERSION_2; version <= BLOCK_MAJOR_VERSION_12; ++version) {
    const uint32_t upgradeHeight = m_currency.upgradeHeight(version);
    if (upgradeHeight == UpgradeDetectorBase::UNDEF_HEIGHT) {
      continue;
    }
    const uint32_t scheduledFirst = upgradeHeight + 1;
    const auto storedIt = std::lower_bound(m_blocks.begin(), m_blocks.end(), version,
      [](const BlockEntry& block, uint8_t v) { return block.bl.majorVersion < v; });
    const uint32_t storedFirst = static_cast<uint32_t>(storedIt - m_blocks.begin());
    const uint32_t earlier = std::min(storedFirst, scheduledFirst);
    if (storedFirst != scheduledFirst && earlier < chainSize) {
      firstWrong = std::min(firstWrong, earlier);
    }
  }
  return firstWrong;
}

bool CryptoNote::Blockchain::checkUpgradeHeight(const UpgradeDetector& upgradeDetector) {
  uint32_t upgradeHeight = upgradeDetector.upgradeHeight();
  if (upgradeHeight != UpgradeDetectorBase::UNDEF_HEIGHT && upgradeHeight + 1 < m_blocks.size()) {
    logger(INFO) << "Checking block version at " << upgradeHeight + 1;
    if (m_blocks[upgradeHeight + 1].bl.majorVersion != upgradeDetector.targetVersion()) {
      return false;
    }
  }

  return true;
}

bool CryptoNote::Blockchain::getLowerBound(uint64_t timestamp, uint64_t startOffset, uint32_t& height) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  assert(startOffset < m_blocks.size());

  auto bound = std::lower_bound(m_blocks.begin() + startOffset, m_blocks.end(), timestamp - m_currency.blockFutureTimeLimit(),
    [](const BlockEntry& b, uint64_t timestamp) { return b.bl.timestamp < timestamp; });

  if (bound == m_blocks.end()) {
    return false;
  }

  height = static_cast<uint32_t>(std::distance(m_blocks.begin(), bound));
  return true;
}

std::vector<Crypto::Hash> CryptoNote::Blockchain::getBlockIds(uint32_t startHeight, uint32_t maxCount) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_blockIndex.getBlockIds(startHeight, maxCount);
}

bool CryptoNote::Blockchain::getBlockContainingTransaction(const Crypto::Hash& txId, Crypto::Hash& blockId, uint32_t& blockHeight) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  auto it = m_indexManager.transactionMap().find(txId);
  if (it == m_indexManager.transactionMap().end()) {
    return false;
  } else {
    blockHeight = m_blocks[it->second.block].height;
    blockId = getBlockIdByHeight(blockHeight);
    return true;
  }
}

bool CryptoNote::Blockchain::getAlreadyGeneratedCoins(const Crypto::Hash& hash, uint64_t& generatedCoins) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  // try to find block in main chain
  uint32_t height = 0;
  if (m_blockIndex.getBlockHeight(hash, height)) {
    generatedCoins = m_blocks[height].already_generated_coins;
    return true;
  }

  // try to find block in alternative chain
  auto blockByHashIterator = m_alternative_chains.find(hash);
  if (blockByHashIterator != m_alternative_chains.end()) {
    generatedCoins = blockByHashIterator->second.already_generated_coins;
    return true;
  }

  logger(DEBUGGING) << "Can't find block with hash " << hash << " to get already generated coins.";
  return false;
}

bool CryptoNote::Blockchain::getBlockSize(const Crypto::Hash& hash, size_t& size) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  // try to find block in main chain
  uint32_t height = 0;
  if (m_blockIndex.getBlockHeight(hash, height)) {
    size = m_blocks[height].block_cumulative_size;
    return true;
  }

  // try to find block in alternative chain
  auto blockByHashIterator = m_alternative_chains.find(hash);
  if (blockByHashIterator != m_alternative_chains.end()) {
    size = blockByHashIterator->second.block_cumulative_size;
    return true;
  }

  logger(DEBUGGING) << "Can't find block with hash " << hash << " to get block size.";
  return false;
}

bool CryptoNote::Blockchain::getMultisigOutputReference(const MultisignatureInput& txInMultisig, std::pair<Crypto::Hash, size_t>& outputReference) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  MultisignatureOutputsContainer::const_iterator amountIter = m_indexManager.multisigOutputs().find(txInMultisig.amount);
  if (amountIter == m_indexManager.multisigOutputs().end()) {
    logger(DEBUGGING) << "Transaction contains multisignature input with invalid amount.";
    return false;
  }
  if (amountIter->second.size() <= txInMultisig.outputIndex) {
    logger(DEBUGGING) << "Transaction contains multisignature input with invalid outputIndex.";
    return false;
  }
  const MultisignatureOutputUsage& outputIndex = amountIter->second[txInMultisig.outputIndex];
  const Transaction& outputTransaction = m_blocks[outputIndex.transactionIndex.block].transactions[outputIndex.transactionIndex.transaction].tx;
  outputReference.first = getObjectHash(outputTransaction);
  outputReference.second = outputIndex.outputIndex;
  return true;
}

bool CryptoNote::Blockchain::storeBlockchainIndices() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  logger(INFO, BRIGHT_WHITE) << "Saving blockchain indices...";
  BlockchainIndicesSerializer ser(*this, getTailId(), logger.getLogger());

  if (!storeToBinaryFile(ser, appendPath(m_config_folder, m_currency.blockchinIndicesFileName()))) {
    logger(ERROR, BRIGHT_RED) << "Failed to save blockchain indices";
    return false;
  }

  return true;
}

bool CryptoNote::Blockchain::loadBlockchainIndices() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);

  logger(INFO, BRIGHT_WHITE) << "Loading blockchain indices for BlockchainExplorer...";
  BlockchainIndicesSerializer loader(*this, get_block_hash(m_blocks.back().bl), logger.getLogger());

  loadFromBinaryFile(loader, appendPath(m_config_folder, m_currency.blockchinIndicesFileName()));

  if (!loader.loaded()) {
    logger(WARNING, BRIGHT_MAGENTA) << "No actual blockchain indices for BlockchainExplorer found, rebuilding...";
    std::chrono::steady_clock::time_point timePoint = std::chrono::steady_clock::now();

    m_paymentIdIndex.clear();
    m_timestampIndex.clear();
    m_generatedTransactionsIndex.clear();

    for (uint32_t b = 0; b < m_blocks.size(); ++b) {
      if (b % 1000 == 0) {
        logger(INFO, BRIGHT_WHITE) << "Height " << b << " of " << m_blocks.size();
      }
      const BlockEntry& block = m_blocks[b];
      m_timestampIndex.add(block.bl.timestamp, get_block_hash(block.bl));
      m_generatedTransactionsIndex.add(block.bl);
      for (uint16_t t = 0; t < block.transactions.size(); ++t) {
        const TransactionEntry& transaction = block.transactions[t];
        m_paymentIdIndex.add(transaction.tx);
      }
    }

    std::chrono::duration<double> duration = std::chrono::steady_clock::now() - timePoint;
    logger(INFO, BRIGHT_WHITE) << "Rebuilding blockchain indices took: " << duration.count();
  }
  return true;
}

bool CryptoNote::Blockchain::getGeneratedTransactionsNumber(uint32_t height, uint64_t& generatedTransactions) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_generatedTransactionsIndex.find(height, generatedTransactions);
}

bool CryptoNote::Blockchain::getOrphanBlockIdsByHeight(uint32_t height, std::vector<Crypto::Hash>& blockHashes) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_orthanBlocksIndex.find(height, blockHashes);
}

bool CryptoNote::Blockchain::getBlockIdsByTimestamp(uint64_t timestampBegin, uint64_t timestampEnd, uint32_t blocksNumberLimit, std::vector<Crypto::Hash>& hashes, uint32_t& blocksNumberWithinTimestamps) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_timestampIndex.find(timestampBegin, timestampEnd, blocksNumberLimit, hashes, blocksNumberWithinTimestamps);
}

bool CryptoNote::Blockchain::getTransactionIdsByPaymentId(const Crypto::Hash& paymentId, std::vector<Crypto::Hash>& transactionHashes) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return m_paymentIdIndex.find(paymentId, transactionHashes);
}

bool CryptoNote::Blockchain::loadTransactions(const Block& block, std::vector<Transaction>& transactions, uint32_t height) {
  transactions.resize(block.transactionHashes.size());
  size_t transactionSize;
  uint64_t fee;
  for (size_t i = 0; i < block.transactionHashes.size(); ++i) {
    if (!m_tx_pool.take_tx(block.transactionHashes[i], transactions[i], transactionSize, fee)) {
      tx_verification_context context;
      for (size_t j = 0; j < i; ++j) {
        if (!m_tx_pool.add_tx(transactions[i - 1 - j], context, true, height, block.majorVersion)) {
          throw std::runtime_error("CryptoNote::Blockchain::loadTransactions, failed to add transaction to pool");
        }
      }

      return false;
    }
  }

  return true;
}

void CryptoNote::Blockchain::saveTransactions(const std::vector<Transaction>& transactions, uint32_t height, uint8_t blockMajorVersion) {
  tx_verification_context context;
  for (size_t i = 0; i < transactions.size(); ++i) {
    if (!m_tx_pool.add_tx(transactions[transactions.size() - 1 - i], context, true, height, blockMajorVersion)) {
      logger(WARNING, BRIGHT_MAGENTA) << "CryptoNote::Blockchain::saveTransactions, failed to add transaction to pool";
    }
  }
}

bool CryptoNote::Blockchain::addMessageQueue(MessageQueue<BlockchainMessage>& messageQueue) {
  return m_messageQueueList.insert(messageQueue);
}

bool CryptoNote::Blockchain::removeMessageQueue(MessageQueue<BlockchainMessage>& messageQueue) {
  return m_messageQueueList.remove(messageQueue);
}

void CryptoNote::Blockchain::sendMessage(const BlockchainMessage& message) {
  for (IntrusiveLinkedList<MessageQueue<BlockchainMessage>>::iterator iter = m_messageQueueList.begin(); iter != m_messageQueueList.end(); ++iter) {
    iter->push(message);
  }
}

bool CryptoNote::Blockchain::isBlockInMainChain(const Crypto::Hash& blockId) {
  return m_blockIndex.hasBlock(blockId);
}

bool CryptoNote::Blockchain::isInCheckpointZone(const uint32_t height) {
  return m_checkpoints.is_in_checkpoint_zone(height);
}


CryptoNote::Blockchain::AuntPolHearthValue CryptoNote::Blockchain::getAuntPolHearthValue() const {
  AuntPolHearthValue v;
  if (m_ammPool.totalLpShares == 0 || m_protocolLpShares == 0) return v;
  v.xfg = static_cast<uint64_t>(
      ((uint128_t)m_protocolLpShares * m_ammPool.reserveXfg) / m_ammPool.totalLpShares);
  v.heat = static_cast<uint64_t>(
      ((uint128_t)m_protocolLpShares * m_ammPool.reserveHeat) / m_ammPool.totalLpShares);
  return v;
}

CryptoNote::Blockchain::PublicAuditSnapshot CryptoNote::Blockchain::getPublicAuditSnapshot() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  PublicAuditSnapshot snap;

  if (!m_blocks.empty()) {
    snap.snapshotHeight = static_cast<uint32_t>(m_blocks.size()) - 1;
    snap.snapshotBlockHash = m_blockIndex.getTailId();
  }

  snap.xfgRemovedFromCirculation = m_bankingIndex.getTotalBurnedXfg();
  snap.eternalFlameBurnTotal = m_bankingIndex.getBurnedXfgAmount();
  snap.pwrCollateralPendingXfg = m_pwrBurnedXfgPendingHeat;
  snap.pwrXfgPermanentlyRetiredTotal = m_bankingIndex.getPermanentlyBurnedXfg();

  snap.auntPolLegacyCounterXfg = m_auntPolBalance;
  snap.auntPolHearthPendingXfg = m_auntPolHearthPendingXfg;
  snap.auntPolHearthHeatReserve = m_auntPolHearthHeatReserve;
  snap.bonusVaultCounterHeat = m_bonusVaultBalance;
  snap.vaultGeneralXfg = m_vault.partitionBalance(VaultPartition::GENERAL_RESERVE, AssetType::XFG);
  snap.vaultGeneralHeat = m_vault.partitionBalance(VaultPartition::GENERAL_RESERVE, AssetType::HEAT);
  snap.vaultLpReserveXfg = m_vault.partitionBalance(VaultPartition::LP_RESERVE, AssetType::XFG);
  snap.vaultLpReserveHeat = m_vault.partitionBalance(VaultPartition::LP_RESERVE, AssetType::HEAT);

  snap.cdYieldPendingXfg = m_cdYieldPool;
  snap.cdYieldClaimsCounterHeat = m_feePoolBalance;
  snap.cdApyPoolVaultHeat = m_vault.partitionBalance(VaultPartition::CD_APY_POOL, AssetType::HEAT);
  snap.cdBaseClaimCapHeat = std::min(snap.cdYieldClaimsCounterHeat, snap.cdApyPoolVaultHeat);

  snap.poolReserveXfg = m_ammPool.reserveXfg;
  snap.poolReserveHeat = m_ammPool.reserveHeat;
  snap.poolTotalLpShares = m_ammPool.totalLpShares;
  snap.protocolLpShares = m_protocolLpShares;
  const AuntPolHearthValue lp = getAuntPolHearthValue();
  snap.protocolLpValueXfg = lp.xfg;
  snap.protocolLpValueHeat = lp.heat;

  snap.pwrHeatCounter = m_pwrHeatBalance;
  snap.vaultPwrXfg = m_vault.partitionBalance(VaultPartition::PWR, AssetType::XFG);
  snap.vaultPwrHeat = m_vault.partitionBalance(VaultPartition::PWR, AssetType::HEAT);

  return snap;
}

CryptoNote::CdClaimEstimate CryptoNote::Blockchain::estimateCdClaim(
    uint64_t amount, uint32_t creationHeight, uint32_t currentHeight, uint32_t term) const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  CdClaimEstimate est;
  const bool v11 = m_currency.blockMajorVersionAtHeight(currentHeight) >= BLOCK_MAJOR_VERSION_11;
  est.baseInterest = m_currency.calculateCdInterest(
      amount, creationHeight, currentHeight, m_commitmentIndex, term, false);
  est.feePoolBalance = m_feePoolBalance;
  est.cdApyVaultBalance = getCdApyVaultBalance();
  est.claimableBase = std::min(est.baseInterest, std::min(est.feePoolBalance, est.cdApyVaultBalance));
  if (v11) {
    est.bonusInterest = m_currency.calculateCdBonus(
        amount, creationHeight, currentHeight, m_commitmentIndex, term);
    est.bonusVaultBacking = std::min(m_bonusVaultBalance, getBonusVaultUtxoBalance());
    est.claimableBonus = std::min(est.bonusInterest, est.bonusVaultBacking);
  }
  if (currentHeight > creationHeight) {
    const uint64_t epochDuration = m_currency.isTestnet()
        ? CryptoNote::parameters::TESTNET_EPOCH_DURATION_BLOCKS
        : CryptoNote::parameters::EPOCH_DURATION_BLOCKS;
    const uint64_t first = creationHeight / epochDuration;
    uint64_t last = currentHeight / epochDuration;
    if (term > 0) last = std::min(last, m_currency.cdLastCreditedEpoch(creationHeight, term));
    const uint64_t recorded = m_commitmentIndex.getEpochCount();
    if (recorded > 0) last = std::min(last, recorded - 1);
    if (recorded > 0 && last >= first) {
      est.creditedEpochs = static_cast<uint32_t>(std::min<uint64_t>(last - first + 1, UINT32_MAX));
    }
  }
  return est;
}

CryptoNote::AssetType CryptoNote::Blockchain::classifyInputAsset(const TransactionInput& in) const {
  if (in.type() == typeid(KeyInput) || in.type() == typeid(MultisignatureInput)) {
    return AssetType::XFG;
  }
  // A commitment spend or transfer is valued as the asset of its ring. The
  // ring hides which member is real, so the input can only be classified by a
  // member it names; check{CommitmentSpend,CommitmentTransfer}Input reject any
  // ring whose members are not all the same asset, which makes member 0 exact.
  // Both sides use Currency::classifyCommitmentTermAsset. Classifying the
  // input side separately had drifted: term 0 was minted as HEAT but spent as
  // XFG, and every CommitmentTransfer was XFG — each a 1:1 HEAT → XFG
  // conversion outside the pool.
  const std::vector<uint32_t>* outputIndexes = nullptr;
  uint64_t amount = 0;
  if (in.type() == typeid(TransactionInputCommitmentSpend)) {
    const auto& cs = boost::get<TransactionInputCommitmentSpend>(in);
    outputIndexes = &cs.outputIndexes;
    amount = cs.amount;
  } else if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
    const auto& ct = boost::get<TransactionInputCommitmentTransfer>(in);
    outputIndexes = &ct.outputIndexes;
    amount = ct.amount;
  }
  if (outputIndexes) {
    // Unresolvable rings fail input validation; the value here is moot.
    auto it = m_indexManager.commitmentOutputs().find(amount);
    if (it == m_indexManager.commitmentOutputs().end() || it->second.empty() ||
        outputIndexes->empty())
      return AssetType::XFG;
    uint64_t absIdx = (*outputIndexes)[0];  // first member = absolute (cumulative first offset)
    if (absIdx >= it->second.size())
      return AssetType::XFG;
    return Currency::classifyCommitmentTermAsset(it->second[absIdx].term);
  }
  return AssetType::XFG;
}


bool CryptoNote::Blockchain::validateSettlement(const Transaction& tx, uint32_t height,
                                                SettlementScratch& scratch, AssetFlows& flows,
                                                uint64_t& xfgFee, std::string& error) const {
  flows = AssetFlows();
  xfgFee = 0;

  for (const auto& in : tx.inputs) {
    const AssetType asset = classifyInputAsset(in);
    uint64_t& slot = asset == AssetType::HEAT ? flows.in.heat
                   : asset == AssetType::LP   ? flows.in.lp
                                              : flows.in.xfg;
    if (!addChecked(slot, m_currency.getTransactionInputAmount(in, height))) {
      error = "input amounts overflow";
      return false;
    }
  }

  // A pool marker is value locked to the pool key — no ring may spend one — so
  // it is not an output the sender keeps. Markers are held apart and must be
  // covered by what the transaction declares it deposits into the pool.
  uint64_t markerXfg = 0, markerHeat = 0;
  const bool notesOnly = m_currency.blockMajorVersionAtHeight(height) >= BLOCK_MAJOR_VERSION_11;
  for (const auto& out : tx.outputs) {
    if (notesOnly && !followsNoteRule(m_currency, out)) {
      error = "output amount " + std::to_string(out.amount) + " is not a note of its asset, or its type has none";
      return false;
    }
    const bool commitment = isTermKeyOutput(out.target);
    const uint32_t term = commitment ? *termOf(out.target) : 0;
    uint64_t* slot;
    if (commitment && term == parameters::DEPOSIT_TERM_POOL_XFG) {
      slot = &markerXfg;
    } else if (commitment && term == parameters::DEPOSIT_TERM_POOL_HEAT) {
      slot = &markerHeat;
    } else {
      const AssetType asset = Currency::classifyOutputAsset(out.target, term);
      slot = asset == AssetType::HEAT ? &flows.out.heat
           : asset == AssetType::LP   ? &flows.out.lp
                                      : &flows.out.xfg;
    }
    if (!addChecked(*slot, out.amount)) {
      error = "output amounts overflow";
      return false;
    }
  }

  // An extra that does not parse carries no settlement tag — pushTransaction
  // and popTransaction read it the same way.
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) {
    fields.clear();
  }
  // At most one settlement tag per transaction: validation and settlement then
  // cannot disagree about which one applies.
  const TransactionExtraField* tag = nullptr;
  for (const auto& f : fields) {
    if (f.type() == typeid(TransactionExtraHeatCommitment)) {
      // Its amount was never checked against a burn, yet it fed the Eternal
      // Flame and with it the block reward.
      error = "legacy burn tag 0x08 is retired";
      return false;
    }
    if (f.type() == typeid(TransactionExtraAmmAddLiquidity) ||
        f.type() == typeid(TransactionExtraAmmRemoveLiquidity)) {
      error = "legacy AMM LP tag is retired; use LpAddAuth / LpRemoveAuth";
      return false;
    }
    if (!isSettlementTag(f)) continue;
    if (tag) {
      error = "more than one settlement tag";
      return false;
    }
    tag = &f;
  }

  // Sources and sinks. Only deposits into the pool or escrow may be carried by
  // pool markers.
  uint64_t poolSinkXfg = 0, poolSinkHeat = 0;
  const std::type_info& kind = tag ? tag->type() : typeid(void);
  const LimitDepositInfo* withdrawnOrder = nullptr;
  uint64_t lpRemoveXfg = 0, lpRemoveHeat = 0;
  if (kind == typeid(TransactionExtraHeatMintAuth)) {
    const auto& a = boost::get<TransactionExtraHeatMintAuth>(*tag);
    flows.xfgSink = a.xfgBurned;
    flows.heatSource = a.heatMinted;
  } else if (kind == typeid(TransactionExtraAmmSwapAuth)) {
    const auto& a = boost::get<TransactionExtraAmmSwapAuth>(*tag);
    if (a.direction > 1 || a.inputAmount == 0 || a.outputAmount == 0) {
      error = "AMM swap: invalid direction or zero amount";
      return false;
    }
    if (a.direction == 0) {
      flows.xfgSink = poolSinkXfg = a.inputAmount;
      flows.heatSource = a.outputAmount;
    } else {
      flows.heatSink = poolSinkHeat = a.inputAmount;
      flows.xfgSource = a.outputAmount;
    }
  } else if (kind == typeid(TransactionExtraLimitDeposit)) {
    const auto& d = boost::get<TransactionExtraLimitDeposit>(*tag);
    if (d.side > 1 || d.amount == 0) {
      error = "limit deposit: invalid side or zero amount";
      return false;
    }
    if (d.side == 1) {
      flows.xfgSink = poolSinkXfg = d.amount;  // SELL_XFG escrows XFG
    } else {
      flows.heatSink = poolSinkHeat = d.amount;  // BUY_XFG escrows HEAT
    }
  } else if (kind == typeid(TransactionExtraLimitWithdraw)) {
    const auto& w = boost::get<TransactionExtraLimitWithdraw>(*tag);
    auto it = m_limitDeposits.find(w.orderId);
    if (w.orderId == Crypto::Hash() || it == m_limitDeposits.end() || it->second.withdrawn) {
      error = "limit withdraw: unknown or already-withdrawn order";
      return false;
    }
    withdrawnOrder = &it->second;
    // The whole remaining escrow and every fill's proceeds leave together.
    if (withdrawnOrder->side == 1) {
      flows.xfgSource = withdrawnOrder->amount;
      flows.heatSource = withdrawnOrder->proceedsHeat;
    } else {
      flows.heatSource = withdrawnOrder->amount;
      flows.xfgSource = withdrawnOrder->proceedsXfg;
    }
  } else if (kind == typeid(TransactionExtraLpAddAuth)) {
    const auto& a = boost::get<TransactionExtraLpAddAuth>(*tag);
    flows.xfgSink = poolSinkXfg = a.amountXfg;
    flows.heatSink = poolSinkHeat = a.amountHeat;
    flows.lpSource = a.lpShares;
  } else if (kind == typeid(TransactionExtraLpRemoveAuth)) {
    const auto& a = boost::get<TransactionExtraLpRemoveAuth>(*tag);
    if (a.lpSharesBurned == 0 || a.lpSharesBurned > m_ammPool.totalLpShares) {
      error = "LP remove: shares exceed the pool's share supply";
      return false;
    }
    ammGetWithdrawalAmounts(a.lpSharesBurned, m_ammPool.totalLpShares,
                            m_ammPool.reserveXfg, m_ammPool.reserveHeat, lpRemoveXfg, lpRemoveHeat);
    flows.lpSink = a.lpSharesBurned;
    flows.xfgSource = a.minAmountXfg;
    flows.heatSource = a.minAmountHeat;
  } else if (kind == typeid(TransactionExtraAuntPolFund)) {
    const auto& f = boost::get<TransactionExtraAuntPolFund>(*tag);
    if (f.amount == 0 || f.asset != AUNTPOL_FUND_ASSET_HEAT) {
      error = "AuntPoL fund: HEAT only; pay XFG with the AuntPoL fee tag";
      return false;
    }
    flows.heatSink = f.amount;
  }
  // HEAT sends and market buy/sell move nothing in or out: plain balance.

  // HEAT dust (v11+): HEAT below the smallest note leaves to the AuntPoLHearth HEAT
  // reserve. A mint scan values commitment spends as XFG (AssetType.h), so a
  // mint may not move HEAT out this way.
  {
    const TransactionExtraHeatDust* dust = nullptr;
    for (const auto& f : fields) {
      if (f.type() != typeid(TransactionExtraHeatDust)) continue;
      if (dust) {
        error = "HEAT dust declared twice";
        return false;
      }
      dust = &boost::get<TransactionExtraHeatDust>(f);
    }
    if (dust) {
      if (m_currency.blockMajorVersionAtHeight(height) < BLOCK_MAJOR_VERSION_11) {
        error = "HEAT dust before v11";
        return false;
      }
      if (kind == typeid(TransactionExtraHeatMintAuth)) {
        error = "HEAT dust on a mint";
        return false;
      }
      if (dust->amountHeat == 0 || dust->amountHeat >= smallestNote(AssetType::HEAT)) {
        error = "HEAT dust must be above zero and below the smallest HEAT note";
        return false;
      }
      if (m_auntPolHearthHeatReserve > UINT64_MAX - dust->amountHeat || !addChecked(flows.heatSink, dust->amountHeat)) {
        error = "HEAT dust overflow";
        return false;
      }
    }
  }

  if (markerXfg > poolSinkXfg || markerHeat > poolSinkHeat) {
    error = "pool marker output exceeds the declared pool deposit";
    return false;
  }
  if (!settleAssetFlows(flows, xfgFee)) {
    error = "per-asset balance violation (xfg " + std::to_string(flows.in.xfg) + "+" +
            std::to_string(flows.xfgSource) + " vs " + std::to_string(flows.out.xfg) + "+" +
            std::to_string(flows.xfgSink) + ", heat " + std::to_string(flows.in.heat) + "+" +
            std::to_string(flows.heatSource) + " vs " + std::to_string(flows.out.heat) + "+" +
            std::to_string(flows.heatSink) + ", lp " + std::to_string(flows.in.lp) + "+" +
            std::to_string(flows.lpSource) + " vs " + std::to_string(flows.out.lp) + "+" +
            std::to_string(flows.lpSink) + ")";
    return false;
  }

  // CD creation fee: declared in its own tag, withheld whole from the miner's
  // XFG fee and credited whole to the AuntPoLHearth XFG leg at settlement.
  {
    const TransactionExtraCdCreationFee* declared = nullptr;
    for (const auto& f : fields) {
      if (f.type() != typeid(TransactionExtraCdCreationFee)) continue;
      if (declared) {
        error = "CD creation fee declared twice";
        return false;
      }
      declared = &boost::get<TransactionExtraCdCreationFee>(f);
    }
    bool createsCd = false;
    const uint64_t requiredFee = cdCreationFeeXfgFor(tx, height, createsCd);
    if (!createsCd && declared) {
      error = "CD creation fee declared without a CD output";
      return false;
    }
    if (createsCd) {
      if (requiredFee == 0) {
        error = "CD creation: no oracle price to value the fee";
        return false;
      }
      if (!declared || declared->amountXfg < requiredFee) {
        error = "CD creation: declared CD creation fee below the required " + std::to_string(requiredFee);
        return false;
      }
      if (xfgFee < declared->amountXfg) {
        error = "CD creation: XFG surplus does not cover the declared CD creation fee";
        return false;
      }
      if (m_auntPolHearthPendingXfg > UINT64_MAX - declared->amountXfg) {
        error = "CD creation: AuntPoLHearth XFG leg overflow";
        return false;
      }
      xfgFee -= declared->amountXfg;
    }
  }

  if (!aliasTagsApply(fields, m_currency.blockMajorVersionAtHeight(height), scratch, error)) {
    return false;
  }

  // Re-mint burn: withheld from the miner, counted in its own total. Alias
  // registrations pay their fee with one.
  {
    const TransactionExtraRemintBurn* burn = nullptr;
    for (const auto& f : fields) {
      if (f.type() != typeid(TransactionExtraRemintBurn)) continue;
      if (burn) {
        error = "re-mint burn declared twice";
        return false;
      }
      burn = &boost::get<TransactionExtraRemintBurn>(f);
    }
    const uint64_t burnAmount = burn ? burn->amountXfg : 0;
    if (burn && burnAmount == 0) {
      error = "re-mint burn of zero";
      return false;
    }
    if (burnAmount < aliasRegistrationFees(fields, m_currency.isTestnet())) {
      error = "alias registration: re-mint burn below the registration fee";
      return false;
    }
    if (xfgFee < burnAmount) {
      error = "re-mint burn: XFG surplus does not cover it";
      return false;
    }
    if (m_remintBurnedXfg > UINT64_MAX - burnAmount) {
      error = "re-mint burn: total overflow";
      return false;
    }
    xfgFee -= burnAmount;
  }

  // AuntPoL fee: withheld from the miner and counted into the epoch fee
  // counter when the block connects.
  {
    const TransactionExtraAuntPolFee* fee = nullptr;
    for (const auto& f : fields) {
      if (f.type() != typeid(TransactionExtraAuntPolFee)) continue;
      if (fee) {
        error = "AuntPoL fee declared twice";
        return false;
      }
      fee = &boost::get<TransactionExtraAuntPolFee>(f);
    }
    if (fee) {
      if (fee->amount == 0) {
        error = "AuntPoL fee of zero";
        return false;
      }
      if (xfgFee < fee->amount) {
        error = "AuntPoL fee: XFG surplus does not cover it";
        return false;
      }
      if (m_currentEpochAuntPolFees > UINT64_MAX - fee->amount) {
        error = "AuntPoL fee: epoch counter overflow";
        return false;
      }
      xfgFee -= fee->amount;
    }
  }

  // Each tag's own rules, including every condition its settlement in
  // pushTransaction relies on — pushBlock does not act on a settlement
  // failure, so none may be left for settlement to discover.
  if (kind == typeid(TransactionExtraHeatMintAuth)) {
    const auto& a = boost::get<TransactionExtraHeatMintAuth>(*tag);
    // Never the live spot: a swap earlier in the same block would set the
    // price a mint pays.
    const uint64_t price = hearthOraclePriceBefore(height);
    if (price == 0) {
      error = "HEAT mint: no oracle price yet";
      return false;
    }
    // With the XFG fee the scan's burn is exactly the declared burn, so the
    // mint is priced by the XFG that is actually destroyed. Pricing it with
    // the minimum fee counted any fee above the minimum as burned too.
    uint64_t premiumHeat = 0;
    if (!m_heatMintEngine.validateMintAuth(tx, xfgFee, price, a.xfgBurned,
                                           a.heatMinted,
                                           getBlockMajorVersionForHeight(height),
                                           premiumHeat)) {
      error = "HEAT mint: minted HEAT exceeds the burn at the oracle price";
      return false;
    }
    const uint64_t minMint = m_currency.isTestnet() ? TESTNET_HEAT_MINT_MIN_HEAT : parameters::HEAT_MINT_MIN_HEAT;
    if (a.heatMinted < minMint) {
      error = "HEAT mint: below the minimum mint";
      return false;
    }
    if (a.heatMinted > scratch.mintCapHeatLeft) {
      error = "HEAT mint: exceeds the block's mint cap";
      return false;
    }
    scratch.mintCapHeatLeft -= a.heatMinted;
    // Read-only bound: the connect path credits premiumHeat to the AuntPoL
    // HEAT reserve (AuntPoLHearth HEAT leg) and premiumXfg to the AuntPoLHearth XFG
    // reserve (AuntPoLHearth XFG leg). Settlement must never mutate state — the
    // mempool runs it too — so overflow is rejected here and applied in
    // pushTransaction.
    if (m_auntPolHearthHeatReserve > UINT64_MAX - premiumHeat) {
      error = "HEAT mint: AuntPoLHearth HEAT reserve overflow";
      return false;
    }
    const uint8_t mintVersion = getBlockMajorVersionForHeight(height);
    const uint64_t premiumXfg = mintPremiumFundsXfgLeg(mintVersion) ? heatMintPremiumXfg(a.xfgBurned, mintVersion) : 0;
    if (m_auntPolHearthPendingXfg > UINT64_MAX - premiumXfg) {
      error = "HEAT mint: AuntPoLHearth XFG reserve overflow";
      return false;
    }
  } else if (kind == typeid(TransactionExtraAmmSwapAuth)) {
    // Constant-product pricing. The earlier v11 rule priced a swap linearly at
    // the spot price, so a large swap took far more than the curve allows.
    const auto& a = boost::get<TransactionExtraAmmSwapAuth>(*tag);
    const bool xfgIn = a.direction == 0;
    const uint64_t reserveIn = xfgIn ? m_ammPool.reserveXfg : m_ammPool.reserveHeat;
    const uint64_t reserveOut = xfgIn ? m_ammPool.reserveHeat : m_ammPool.reserveXfg;
    const uint64_t net = ammSwapNetOutput(a.inputAmount, reserveIn, reserveOut);
    if (net == 0) {
      error = "AMM swap: the pool cannot price this swap";
      return false;
    }
    if (a.outputAmount > net || a.outputAmount < a.minOutput) {
      error = "AMM swap: output " + std::to_string(a.outputAmount) + " outside [" +
              std::to_string(a.minOutput) + ", " + std::to_string(net) + "] on the curve";
      return false;
    }
    const SwapCdShare cd = swapCdShare(a.direction, a.outputAmount, hearthOraclePriceBefore(height),
                                       getBlockMajorVersionForHeight(height));
    if (reserveIn > UINT64_MAX - a.inputAmount || reserveOut < a.outputAmount ||
        reserveOut - a.outputAmount < cd.fromReserve) {
      error = "AMM swap: reserves cannot settle it";
      return false;
    }
    if (m_ammPool.cdHearthFeeAccumulator > UINT64_MAX - cd.heat) {
      error = "AMM swap: CD fee accumulator overflow";
      return false;
    }
    // Per-block price band: from the block's opening price, the pool may at
    // most double or halve (HEARTH_MAX_BLOCK_PRICE_MOVE_PCT). Swaps had no
    // limit: one trade could move the price ~100× — for the trader, a fill far
    // worse than any sane minimum; for everyone, the price the TWAP averages.
    if (scratch.openingSpot > 0) {
      const uint64_t postIn = reserveIn + a.inputAmount;
      const uint64_t postOut = reserveOut - a.outputAmount - cd.fromReserve;
      const uint64_t postSpot = xfgIn ? ammGetSpotPrice(postIn, postOut) : ammGetSpotPrice(postOut, postIn);
      const uint128_t band = 100 + parameters::HEARTH_MAX_BLOCK_PRICE_MOVE_PCT;
      if ((uint128_t)postSpot * 100 > (uint128_t)scratch.openingSpot * band ||
          (uint128_t)postSpot * band < (uint128_t)scratch.openingSpot * 100) {
        error = "AMM swap: would move the pool price past the block's band (spot " +
                std::to_string(scratch.openingSpot) + " -> " + std::to_string(postSpot) + ")";
        return false;
      }
    }
  } else if (kind == typeid(TransactionExtraLimitDeposit)) {
    const auto& d = boost::get<TransactionExtraLimitDeposit>(*tag);
    if (d.orderId == Crypto::Hash() || scratch.limitDepositIds.count(d.orderId) ||
        m_limitDeposits.find(d.orderId) != m_limitDeposits.end()) {
      error = "limit deposit: duplicate or reused orderId";
      return false;
    }
    if (d.targetPrice == 0 || d.targetPrice % parameters::ORDER_PRICE_TICK != 0) {
      error = "limit deposit: price violates the tick";
      return false;
    }
    if (d.amount < limitOrderMinAmount(d.side)) {
      error = "limit deposit: below the minimum order size";
      return false;
    }
    if (!limitOrderExpiryValid(d.expiration, height)) {
      error = "limit deposit: expiry must be after this block and within LIMIT_ORDER_MAX_TTL_BLOCKS";
      return false;
    }
    if (scratch.limitDepositIds.size() >= parameters::LIMIT_DEPOSITS_MAX_PER_BLOCK) {
      error = "limit deposit: block deposit cap reached";
      return false;
    }
    // 0xF0 is the reserved pool-order prefix (OrderbookAuction.h). Without this
    // a user order carrying it is dispatched to the pool-as-maker branch, which
    // moves real reserves without debiting the order's escrow — an unbounded
    // pool drain. Mirrors OrderbookMempool::addOrder, which only guards the
    // gossip path and is never reached by a tx-extra deposit.
    if (d.orderId.data[0] == POOL_ORDER_ID_PREFIX) {
      error = "limit deposit: orderId uses the reserved pool prefix";
      return false;
    }
    const uint64_t pending = d.side == 1 ? m_ammPool.pendingXfg : m_ammPool.pendingHeat;
    if (pending > UINT64_MAX - d.amount) {
      error = "limit deposit: pending reserve overflow";
      return false;
    }
    scratch.limitDepositIds.insert(d.orderId);
  } else if (kind == typeid(TransactionExtraLimitWithdraw)) {
    const auto& w = boost::get<TransactionExtraLimitWithdraw>(*tag);
    uint8_t addressData[sizeof(w.spendPublicKey.data) + sizeof(w.viewPublicKey.data)];
    memcpy(addressData, w.spendPublicKey.data, sizeof(w.spendPublicKey.data));
    memcpy(addressData + sizeof(w.spendPublicKey.data), w.viewPublicKey.data, sizeof(w.viewPublicKey.data));
    Crypto::Hash addressHash{};
    Crypto::cn_fast_hash(addressData, sizeof(addressData), addressHash);
    const Crypto::Hash outputsHash = getLimitWithdrawOutputHash(tx.outputs);
    const Crypto::Hash authHash =
        getLimitWithdrawAuthHash(w.orderId, withdrawnOrder->addressHash, w.outputsHash);
    if (memcmp(addressHash.data, withdrawnOrder->addressHash.data, sizeof(addressHash.data)) != 0 ||
        memcmp(outputsHash.data, w.outputsHash.data, sizeof(outputsHash.data)) != 0 ||
        !Crypto::check_signature(authHash, w.spendPublicKey, w.proof)) {
      error = "limit withdraw: ownership proof failed";
      return false;
    }
    if (scratch.limitWithdrawIds.count(w.orderId)) {
      error = "limit withdraw: order already withdrawn in this block";
      return false;
    }
    const uint64_t pending = withdrawnOrder->side == 1 ? m_ammPool.pendingXfg : m_ammPool.pendingHeat;
    if (pending < withdrawnOrder->amount) {
      error = "limit withdraw: pending reserve shortfall";
      return false;
    }
    scratch.limitWithdrawIds.insert(w.orderId);
  } else if (kind == typeid(TransactionExtraOrderCancel)) {
    const auto& c = boost::get<TransactionExtraOrderCancel>(*tag);
    auto it = m_limitDeposits.find(c.orderId);
    if (it == m_limitDeposits.end() || it->second.withdrawn || it->second.expired) {
      error = "order cancel: unknown, withdrawn or already stopped order";
      return false;
    }
    if (!limitOrderKeysProve(it->second.addressHash, c.spendPublicKey, c.viewPublicKey,
                             getLimitCancelAuthHash(c.orderId, it->second.addressHash), c.proof)) {
      error = "order cancel: ownership proof failed";
      return false;
    }
    if (scratch.limitWithdrawIds.count(c.orderId)) {
      error = "order cancel: order already cancelled or withdrawn in this block";
      return false;
    }
    scratch.limitWithdrawIds.insert(c.orderId);
  } else if (kind == typeid(TransactionExtraLpAddAuth)) {
    const auto& a = boost::get<TransactionExtraLpAddAuth>(*tag);
    const uint64_t shares = ammMintLpShares(a.amountXfg, a.amountHeat, m_ammPool.totalLpShares,
                                            m_ammPool.reserveXfg, m_ammPool.reserveHeat);
    // The depositor may take fewer shares than the formula gives — slippage
    // room for reserves that move before inclusion — never more. Settlement
    // mints exactly the declared shares, which the LP output carries.
    if (a.lpShares == 0 || a.lpShares > shares) {
      error = "LP add: declared shares " + std::to_string(a.lpShares) + " exceed the " +
              std::to_string(shares) + " the deposit earns";
      return false;
    }
    if (!ammValidateDepositRatio(a.amountXfg, a.amountHeat, m_ammPool.reserveXfg,
                                 m_ammPool.reserveHeat, 100)) {
      error = "LP add: deposit ratio out of tolerance";
      return false;
    }
    if (m_ammPool.reserveXfg > UINT64_MAX - a.amountXfg ||
        m_ammPool.reserveHeat > UINT64_MAX - a.amountHeat ||
        m_ammPool.totalLpShares > UINT64_MAX - a.lpShares) {
      error = "LP add: pool overflow";
      return false;
    }
  } else if (kind == typeid(TransactionExtraLpRemoveAuth)) {
    const auto& a = boost::get<TransactionExtraLpRemoveAuth>(*tag);
    if (lpRemoveXfg == 0 || lpRemoveHeat == 0 ||
        lpRemoveXfg > m_ammPool.reserveXfg || lpRemoveHeat > m_ammPool.reserveHeat) {
      error = "LP remove: payout cannot settle";
      return false;
    }
    if (lpRemoveXfg < a.minAmountXfg || lpRemoveHeat < a.minAmountHeat) {
      error = "LP remove: declared payout exceeds what the shares withdraw";
      return false;
    }
    if (a.minAmountXfg == 0 && a.minAmountHeat == 0) {
      error = "LP remove: no declared payout";
      return false;
    }
  } else if (kind == typeid(TransactionExtraAuntPolFund)) {
    const auto& f = boost::get<TransactionExtraAuntPolFund>(*tag);
    if (m_auntPolHearthHeatReserve > UINT64_MAX - f.amount) {
      error = "AuntPoL fund: ledger overflow";
      return false;
    }
  }
  return true;
}

std::string CryptoNote::Blockchain::aliasReleaseRejection(const TransactionExtraAliasRelease& release,
                                                         uint8_t blockMajorVersion) const {
  AccountPublicAddress owner;
  if (!release.isValid() || release.alias.size() != 8) {
    return "invalid data";
  }
  if (!parseAliasOwnerAddress(m_currency, release.ownerAddress, blockMajorVersion, owner)) {
    return "cannot parse owner address for @" + release.alias;
  }
  const Crypto::Hash ownerHash = aliasOwnerHash(owner);
  const auto entry = m_aliasIndex.getAliasByName(release.alias);
  if (!entry.has_value()) {
    return "alias @" + release.alias + " not found";
  }
  if (entry->addressHash != ownerHash) {
    return "ownership mismatch for @" + release.alias;
  }
  const Crypto::Hash challenge = aliasOwnershipChallenge(release.alias, ownerHash, nullptr, ALIAS_RELEASE_OPERATION);
  if (!Crypto::check_signature(challenge, owner.spendPublicKey, release.proof)) {
    return "invalid ownership proof for @" + release.alias;
  }
  return {};
}

std::string CryptoNote::Blockchain::aliasTransferRejection(const TransactionExtraAliasTransfer& transfer,
                                                          uint8_t blockMajorVersion) const {
  AccountPublicAddress oldOwner;
  AccountPublicAddress newOwner;
  if (!transfer.isValid() || transfer.alias.size() != 8) {
    return "invalid data";
  }
  if (!parseAliasOwnerAddress(m_currency, transfer.oldOwnerAddress, blockMajorVersion, oldOwner)) {
    return "cannot parse old owner address";
  }
  const Crypto::Hash oldOwnerHash = aliasOwnerHash(oldOwner);
  const auto entry = m_aliasIndex.getAliasByName(transfer.alias);
  if (!entry.has_value()) {
    return "alias @" + transfer.alias + " not found";
  }
  if (entry->addressHash != oldOwnerHash) {
    return "ownership mismatch for @" + transfer.alias;
  }
  const Crypto::Hash challenge =
      aliasOwnershipChallenge(transfer.alias, oldOwnerHash, &transfer.newAddressHash, ALIAS_TRANSFER_OPERATION);
  if (!Crypto::check_signature(challenge, oldOwner.spendPublicKey, transfer.proof)) {
    return "invalid ownership proof for @" + transfer.alias;
  }
  if (!parseAliasOwnerAddress(m_currency, transfer.newOwnerAddress, blockMajorVersion, newOwner)) {
    return "cannot parse new owner address";
  }
  if (transfer.newAddressHash != aliasOwnerHash(newOwner)) {
    return "signed destination hash does not match address for @" + transfer.alias;
  }
  if (m_aliasIndex.addressHasAliasByHash(transfer.newAddressHash)) {
    return "new owner of @" + transfer.alias + " already has an alias";
  }
  return {};
}

bool CryptoNote::Blockchain::aliasTagsApply(const std::vector<TransactionExtraField>& fields, uint8_t blockMajorVersion,
                                            SettlementScratch& scratch, std::string& error) const {
  if (aliasTagsRefused(blockMajorVersion) && carriesAliasTag(fields)) {
    error = "alias tags are not accepted before v12";
    return false;
  }
  for (const auto& field : fields) {
    if (field.type() == typeid(TransactionExtraAliasRelease)) {
      const auto& release = boost::get<TransactionExtraAliasRelease>(field);
      const std::string rejection = aliasReleaseRejection(release, blockMajorVersion);
      if (!rejection.empty()) {
        error = "alias release: " + rejection;
        return false;
      }
      if (!scratch.aliasNames.insert(AliasIndex::canonicalName(release.alias)).second) {
        error = "alias: @" + release.alias + " claimed twice in this block";
        return false;
      }
      continue;
    }
    if (field.type() == typeid(TransactionExtraAliasTransfer)) {
      const auto& transfer = boost::get<TransactionExtraAliasTransfer>(field);
      const std::string rejection = aliasTransferRejection(transfer, blockMajorVersion);
      if (!rejection.empty()) {
        error = "alias transfer: " + rejection;
        return false;
      }
      if (!scratch.aliasNames.insert(AliasIndex::canonicalName(transfer.alias)).second ||
          !scratch.aliasAddressHashes.insert(transfer.newAddressHash).second) {
        error = "alias: @" + transfer.alias + " or its new owner claimed twice in this block";
        return false;
      }
      continue;
    }
    if (field.type() != typeid(TransactionExtraAliasRegistration)) {
      continue;
    }
    const auto& registration = boost::get<TransactionExtraAliasRegistration>(field);
    if (!registration.isValid()) {
      error = "alias registration: invalid data";
      return false;
    }
    if (registration.networkId != 0 && !m_currency.validateNetworkId(registration.networkId)) {
      error = "alias registration: built for another network";
      return false;
    }
    AccountPublicAddress owner;
    if (!parseAliasOwnerAddress(m_currency, registration.ownerAddress, blockMajorVersion, owner) ||
        aliasOwnerHash(owner) != registration.addressHash) {
      error = "alias registration: owner hash is not the hash of the owner address";
      return false;
    }
    AliasEntry entry;
    entry.alias = registration.alias;
    entry.ownerAddress = registration.ownerAddress;
    entry.aliasHash = registration.aliasHash;
    entry.addressHash = registration.addressHash;
    entry.aliasType = registration.aliasType;
    const std::string rejection = m_aliasIndex.registrationRejection(entry);
    if (!rejection.empty()) {
      error = "alias registration: @" + registration.alias + " " + rejection;
      return false;
    }
    if (!scratch.aliasNames.insert(AliasIndex::canonicalName(registration.alias)).second ||
        !scratch.aliasAddressHashes.insert(registration.addressHash).second) {
      error = "alias registration: @" + registration.alias + " or its owner is claimed twice in this block";
      return false;
    }
  }
  return true;
}

bool CryptoNote::Blockchain::aliasTagsCannotApply(const Transaction& tx) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  if (m_blocks.empty()) {
    return false;
  }
  const uint32_t height = static_cast<uint32_t>(m_blocks.size());
  const uint8_t majorVersion = getBlockMajorVersionForHeight(height);
  if (majorVersion < BLOCK_MAJOR_VERSION_11) {
    return false;
  }
  std::vector<TransactionExtraField> fields;
  if (!parseTransactionExtra(tx.extra, fields)) {
    return false;
  }
  if (aliasTagsRefused(majorVersion)) {
    return carriesAliasTag(fields);
  }
  if (!validateAliasOwners(tx, majorVersion, m_currency, nullptr)) {
    return true;
  }
  SettlementScratch scratch;
  std::string unused;
  return !aliasTagsApply(fields, majorVersion, scratch, unused);
}

bool CryptoNote::Blockchain::checkTransactionSettlement(const Transaction& tx, uint64_t& fee) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  const uint32_t height = static_cast<uint32_t>(m_blocks.size());
  if (getBlockMajorVersionForHeight(height) >= BLOCK_MAJOR_VERSION_11) {
    SettlementScratch scratch;
    scratch.openingSpot = ammGetSpotPrice(m_ammPool.reserveXfg, m_ammPool.reserveHeat);
    scratch.mintCapHeatLeft = hearthMintCapHeat(m_ammPool.reserveHeat);
    AssetFlows flows;
    std::string error;
    if (!validateSettlement(tx, height, scratch, flows, fee, error)) {
      logger(DEBUGGING) << "Transaction " << getObjectHash(tx) << " settlement rejected: " << error;
      return false;
    }
    return true;
  }
  // Before v11 no HEAT, Hearth or 0x08 tag is relayed, whatever the cutoff
  // height: v10 has no price rule for mints and never checked a 0x08 burn.
  if (carriesHeatwaveTag(tx)) {
    logger(DEBUGGING) << "Transaction " << getObjectHash(tx) << " carries a HEAT/Hearth tag before v11";
    return false;
  }
  // Before v11 the fee is inputs minus outputs. The pool used to admit
  // outputs above inputs for mint and swap tags; the fee then underflowed and
  // the block template carried it into the coinbase.
  const uint64_t in = m_currency.getTransactionAllInputsAmount(tx, height);
  const uint64_t out = getOutputAmount(tx);
  if (out > in) {
    return false;
  }
  fee = in - out;
  return true;
}

uint64_t CryptoNote::Blockchain::cdCreationFeeXfgFor(const Transaction& tx, uint32_t height,
                                                     bool& createsCd) const {
  uint64_t fee = 0;
  createsCd = false;
  const uint64_t epochBlocks = m_currency.isTestnet()
      ? parameters::TESTNET_EPOCH_DURATION_BLOCKS : parameters::EPOCH_DURATION_BLOCKS;
  const uint64_t price = hearthOraclePriceBefore(height);
  for (const auto& out : tx.outputs) {
    const auto termOutput = termOf(out.target);
    if (!termOutput) continue;
    const uint32_t term = *termOutput;
    if (!isCdOutputTerm(term) || Currency::classifyCommitmentTermAsset(term) != AssetType::HEAT) continue;
    createsCd = true;
    const uint64_t outFee = cdCreationFeeXfg(out.amount, term, epochBlocks, price);
    if (outFee == 0) return 0;
    fee = fee > UINT64_MAX - outFee ? UINT64_MAX : fee + outFee;
  }
  return fee;
}

CryptoNote::HearthState CryptoNote::Blockchain::currentHearthState() const {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  HearthState state;
  state.mintPrice = hearthOraclePriceBefore(static_cast<uint32_t>(m_blocks.size()));
  state.reserveXfg = m_ammPool.reserveXfg;
  state.reserveHeat = m_ammPool.reserveHeat;
  state.clearingPrice = g_orderbookLastClearingPrice;
  state.hearthstoneCents = m_fuegoCostIndex.hearthstoneCents();
  state.fciIndexCents = m_fuegoCostIndex.indexCents();
  return state;
}

uint64_t CryptoNote::Blockchain::remintDue(uint32_t height, uint8_t blockMajorVersion) const {
  if (blockMajorVersion < BLOCK_MAJOR_VERSION_11 || height == 0) return 0;
  const uint64_t epochBlocks = m_currency.isTestnet()
      ? parameters::TESTNET_EPOCH_DURATION_BLOCKS : parameters::EPOCH_DURATION_BLOCKS;
  if (height % (parameters::FCI_EPOCHS_PER_QUARTER * epochBlocks) != 0) return 0;
  const uint64_t due = m_remintBurnedXfg > m_remintedXfg ? m_remintBurnedXfg - m_remintedXfg : 0;
  return payableInNotes(AssetType::XFG, due, parameters::REMINT_PAYOUT_MAX_NOTES);
}

// Before v11 the re-mint is the coinbase's last output; from v11 it is the
// last outputs, one per note of its split.
bool CryptoNote::Blockchain::coinbasePaysRemint(const Transaction& coinbase, uint64_t amount,
                                                uint8_t blockMajorVersion) const {
  std::vector<uint64_t> payout;
  if (blockMajorVersion >= BLOCK_MAJOR_VERSION_11) {
    if (splitIntoNotes(AssetType::XFG, amount, payout) != 0) return false;
  } else {
    payout.push_back(amount);
  }
  if (payout.empty() || coinbase.outputs.size() < payout.size()) return false;
  AccountPublicAddress devFund;
  Crypto::SecretKey devViewSecret;
  Crypto::KeyDerivation derivation;
  if (!m_currency.devFundAddress(devFund) ||
      !Common::podFromHex(std::string(FUEGO_DEV_FUND_VIEW_SECRET_KEY_HEX), devViewSecret) ||
      !Crypto::generate_key_derivation(getTransactionPublicKeyFromExtra(coinbase.extra), devViewSecret, derivation)) {
    return false;
  }
  const size_t first = coinbase.outputs.size() - payout.size();
  for (size_t i = 0; i < payout.size(); ++i) {
    const TransactionOutput& out = coinbase.outputs[first + i];
    Crypto::PublicKey expected;
    if (out.amount != payout[i] || out.target.type() != typeid(KeyOutput) ||
        !Crypto::derive_public_key(derivation, first + i, devFund.spendPublicKey, expected) ||
        expected != boost::get<KeyOutput>(out.target).key) {
      return false;
    }
  }
  return true;
}

bool CryptoNote::Blockchain::coinbasePaysMinerNoteSplit(const Transaction& coinbase, uint64_t remint) const {
  std::vector<uint64_t> remintNotes;
  splitIntoNotes(AssetType::XFG, remint, remintNotes);
  if (coinbase.outputs.size() < remintNotes.size()) return false;
  std::vector<uint64_t> minerAscending;
  uint64_t minerTotal = 0;
  for (size_t i = coinbase.outputs.size() - remintNotes.size(); i-- > 0;) {
    const TransactionOutput& out = coinbase.outputs[i];
    if (out.target.type() != typeid(KeyOutput) || out.amount > UINT64_MAX - minerTotal) return false;
    minerTotal += out.amount;
    minerAscending.push_back(out.amount);
  }
  return isNoteSplitOf(AssetType::XFG, minerTotal, minerAscending);
}

void CryptoNote::Blockchain::recordRemint(uint32_t height, uint64_t amount) {
  if (amount == 0) return;
  m_remintedXfg += amount;
  m_remintByHeight[height] = amount;
}

void CryptoNote::Blockchain::unrecordRemint(uint32_t height) {
  auto it = m_remintByHeight.find(height);
  if (it == m_remintByHeight.end()) return;
  m_remintedXfg = m_remintedXfg >= it->second ? m_remintedXfg - it->second : 0;
  m_remintByHeight.erase(it);
}

bool CryptoNote::Blockchain::outputsValidForBlock(const Transaction& tx, uint32_t height, uint8_t blockMajorVersion,
                                                  std::optional<bool>& keysArePrimeOrder) {
  return check_tx_outputs(tx, height, blockMajorVersion, &keysArePrimeOrder);
}

bool CryptoNote::Blockchain::templateSizes(size_t& medianSize, size_t& maxCumulativeSize) {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  medianSize = getCurrentCumulativeBlocksizeLimit() / 2;
  maxCumulativeSize = m_currency.maxBlockCumulativeSize(m_blocks.size());
  return true;
}

// From v11 a block enforces the minimum fee itself; before, only the pool did.
// A fusion transaction pays none.
bool CryptoNote::Blockchain::paysMinimumFee(const Transaction& tx, size_t blobSize, uint64_t fee,
                                            uint8_t blockMajorVersion) const {
  if (blockMajorVersion < BLOCK_MAJOR_VERSION_11) return true;
  if (fee >= m_currency.minimumFee(blockMajorVersion, tx.outputs.size())) return true;
  return fee == 0 && m_currency.isFusionTransaction(tx, blobSize, blockMajorVersion);
}

uint64_t CryptoNote::Blockchain::nextBlockMinimumFee(size_t outputCount) {
  const uint8_t version = nextBlockMajorVersion();
  return version >= BLOCK_MAJOR_VERSION_11 ? m_currency.minimumFee(version, outputCount) : 0;
}

uint8_t CryptoNote::Blockchain::nextBlockMajorVersion() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return getBlockMajorVersionForHeight(static_cast<uint32_t>(m_blocks.size()));
}

uint64_t CryptoNote::Blockchain::blockMintCapHeat() {
  std::lock_guard<decltype(m_blockchain_lock)> lk(m_blockchain_lock);
  return hearthMintCapHeat(m_ammPool.reserveHeat);
}

CryptoNote::AssetBalance CryptoNote::Blockchain::getTransactionInputAssetAmounts(const Transaction& tx, uint32_t height) const {
  AssetBalance bal;
  for (const auto& in : tx.inputs) {
    AssetType asset = classifyInputAsset(in);
    uint64_t amount = m_currency.getTransactionInputAmount(in, height);
    switch (asset) {
      case AssetType::HEAT: bal.heat += amount; break;
      case AssetType::LP:   bal.lp   += amount; break;
      default:              bal.xfg  += amount; break;
    }
  }
  return bal;
}

}  // namespace CryptoNote
