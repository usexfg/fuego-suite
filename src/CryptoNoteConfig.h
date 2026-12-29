// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2014-2018 The Monero project
// Copyright (c) 2014-2018 The Forknote developers
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
// Copyright (c) 2018-2019 Conceal Network developers
// Copyright (c) 2018-2019 The Ryo Currency developers

// This file is part of Fuego.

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

#include <boost/uuid/uuid.hpp>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace CryptoNote {
namespace parameters {
const uint64_t DIFFICULTY_TARGET = 480;
const uint64_t DIFFICULTY_TARGET_TESTNET = 10;
const uint64_t CRYPTONOTE_MAX_BLOCK_NUMBER = 500000000;
const size_t CRYPTONOTE_MAX_BLOCK_BLOB_SIZE = 8000000;
const size_t CRYPTONOTE_MAX_TX_SIZE = 4000000; // 4 MB hard cap on a single tx
const size_t MAX_TX_EXTRA_SIZE = 4096;         // 4 KB hard cap on tx.extra
const size_t MEMPOOL_SIZE_LIMIT =
    800 * 1024 * 1024; // 800 MB total mempool cap.
const uint64_t CRYPTONOTE_PUBLIC_ADDRESS_BASE58_PREFIX =
    1753191; /* "fire" address prefix */
const uint64_t CRYPTONOTE_SUBADDRESS_BASE58_PREFIX =
    23047589992ULL; /* "funsa1" V2 subaddress prefix, 101 chars */
const size_t CRYPTONOTE_MINED_MONEY_UNLOCK_WINDOW = 60;
const size_t CRYPTONOTE_MINED_MONEY_UNLOCK_WINDOW_TESTNET = 0;
const uint64_t DIFFICULTY_TARGET_DRGL = 81;
const unsigned EMISSION_SPEED_FACTOR = 18;
const unsigned EMISSION_SPEED_FACTOR_FANGO = 19; // major version 8
const unsigned EMISSION_SPEED_FACTOR_FUEGO = 20; // major version 9
const uint64_t CRYPTONOTE_BLOCK_FUTURE_TIME_LIMIT = 60 * 60 * 2;
const uint64_t CRYPTONOTE_BLOCK_FUTURE_TIME_LIMIT_V1 =
    DIFFICULTY_TARGET_DRGL * 6;
const uint64_t CRYPTONOTE_BLOCK_FUTURE_TIME_LIMIT_V2 = DIFFICULTY_TARGET * 2;
const uint64_t CRYPTONOTE_DEFAULT_TX_SPENDABLE_AGE = 3;
const size_t BLOCKCHAIN_TIMESTAMP_CHECK_WINDOW = 60;
const size_t BLOCKCHAIN_TIMESTAMP_CHECK_WINDOW_V1 = 11; /* LWMA3 */

const uint64_t MONEY_SUPPLY = UINT64_C(80000088000008); /* max supply: 8M8 */
const uint64_t COIN = UINT64_C(10000000);
const uint64_t MINIMUM_FEE_V1 = UINT64_C(800000);
const uint64_t MINIMUM_FEE_V2 = UINT64_C(80000); /* 0.008 XFG  (80Kilofire) */
const uint64_t MINIMUM_FEE_8KH =
    UINT64_C(8000); /* 0.0008 XFG (8Kilofire)  BMv10+ Flat Fee */
const uint64_t MINIMUM_FEE = MINIMUM_FEE_8KH;
// v11+: the minimum fee is also 0.0001 XFG per output, so a flood of notes
// into the denomination bins costs in proportion to its size.
const uint64_t MINIMUM_FEE_PER_OUTPUT = UINT64_C(1000);

// MAINNET banking fees (0.1% of AMOUNT_TIER)
const uint64_t BANK_FEE_TIER_0 =
    UINT64_C(8000); /* 0.0008 XFG / (8 Kilofire) for 0.8 XFG burns */
const uint64_t BANK_FEE_TIER_1 =
    UINT64_C(80000); /* 0.008 XFG / (80Kf) for 8 XFG burns */
const uint64_t BANK_FEE_TIER_2 =
    UINT64_C(800000); /* 0.08 XFG / (800Kf) for 80 XFG burns */
const uint64_t BANK_FEE_TIER_3 =
    UINT64_C(8000000); /* 0.8 XFG / (8 Millifire) for 800 XFG burns */

// TESTNET banking fees (0.1% of TEST_AMOUNT_TIER)
const uint64_t TEST_BANK_FEE_TIER_0 =
    UINT64_C(800); /* 0.1% of 0.08 TEST (800,000 atomic) = 800 atomic */
const uint64_t TEST_BANK_FEE_TIER_1 =
    UINT64_C(8000); /* 0.1% of 0.8 TEST (8,000,000 atomic) = 8,000 atomic */
const uint64_t TEST_BANK_FEE_TIER_2 =
    UINT64_C(80000); /* 0.1% of 8 TEST (80,000,000 atomic) = 80,000 atomic */
const uint64_t TEST_BANK_FEE_TIER_3 = UINT64_C(
    800000); /* 0.1% of 80 TEST (800,000,000 atomic) = 800,000 atomic */

// Fire Alias registration fee: 1 XFG
const uint64_t ALIAS_REGISTRATION_FEE =
    COIN; /* 1 XFG: to the dev fund before v11; from v11 paid by a re-mint burn (TX_EXTRA_REMINT_BURN) */
const uint64_t ALIAS_REGISTRATION_FEE_MAX_RANDOM =
    1000; /* max random dust added to alias fee to prevent fingerprinting */

const uint64_t DEFAULT_DUST_THRESHOLD_20KH =
    UINT64_C(20000); /* < 0.002 XFG ( under 20 Kf is dust) */
const uint64_t DEFAULT_DUST_THRESHOLD =
    UINT64_C(1000); /* < 0.0001 XFG ( under 1 Kf is dust) v10 */

const size_t CRYPTONOTE_COIN_VERSION = 1;
const size_t CRYPTONOTE_DISPLAY_DECIMAL_POINT = 7;
const size_t CRYPTONOTE_REWARD_BLOCKS_WINDOW = 100;
const size_t CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE =
    430080; // size of block (bytes) after reward for block is calculated in
            // block-size (420KB)
const size_t CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE_V2 = 430080;
const size_t CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE_V1 = 20000;
const size_t CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE_CURRENT =
    CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE;
const size_t CRYPTONOTE_COINBASE_BLOB_RESERVED_SIZE = 600;

const uint64_t EXPECTED_NUMBER_OF_BLOCKS_PER_DAY =
    24 * 60 * 60 / DIFFICULTY_TARGET;
const size_t DIFFICULTY_CUT = 60;       // v0
const size_t DIFFICULTY_LAG = 15;       // v0
const size_t DIFFICULTY_WINDOW = 1067;  // blocks  Original CryptoNote
const size_t DIFFICULTY_WINDOW_V2 = 18; // blocks  Zawy v1.0
const size_t DIFFICULTY_WINDOW_V3 = 60; // blocks  Zawy-LWMA1
const size_t DIFFICULTY_WINDOW_V4 =
    45; // blocks  Zawy-LWMA1 Fuego (~180 block per day)

// MIXIN
const uint64_t MIN_TX_MIXIN_SIZE_V2 = 2; // Legacy mixin
const uint64_t MIN_TX_MIXIN_SIZE_V10 =
    8; // dynamix starting from BlockMajorVersion 10
const uint64_t MIN_TX_MIXIN_SIZE = MIN_TX_MIXIN_SIZE_V10; // Default mixin size
const uint64_t MAX_TX_MIXIN_SIZE = 32;
static_assert(2 * DIFFICULTY_CUT <= DIFFICULTY_WINDOW - 2,
              "Bad DIFFICULTY_WINDOW or DIFFICULTY_CUT");

// DANDELION++ tx relay
// Active from BLOCK_MAJOR_VERSION_10. Per-hop the stem-stay decision is a coin
// flip (uniform in [0,100)); staying-prob is *_STAY_PCT. After MAX_HOPS or
// fluff transition, the tx is broadcast normally. EMBARGO_SECONDS guards
// against stem black-hole: if a stem tx is not seen integrated into the core
// within EMBARGO, we promote it to fluff ourselves (already implemented in
// CryptoNoteProtocolHandler::on_idle).
const uint32_t DANDELION_STEM_MAX_HOPS = 10;
const uint32_t DANDELION_STEM_STAY_PCT = 90;
const uint32_t DANDELION_SWAP_STEM_MAX_HOPS =
    5; // shorter for swap offers (latency-sensitive)
const uint32_t DANDELION_SWAP_STEM_STAY_PCT = 80;
const uint32_t DANDELION_EMBARGO_SECONDS = 30;
const uint32_t DANDELION_EPOCH_SECONDS = 90; // rotate stem successor every 90 s
static_assert(DANDELION_STEM_STAY_PCT < 100,
              "stay pct must allow eventual fluff");
static_assert(DANDELION_SWAP_STEM_STAY_PCT < 100,
              "swap stay pct must allow eventual fluff");
static_assert(DANDELION_SWAP_STEM_MAX_HOPS <= DANDELION_STEM_MAX_HOPS,
              "swap path must be no longer than tx path");

// Identifies which relay path is asking — tx pool, or swap-offer gossip.
// Single helper keeps the two from drifting on future tuning.
enum class DandelionKind { Tx, SwapOffer };
inline uint32_t dandelionMaxHops(DandelionKind kind) {
  return kind == DandelionKind::Tx ? DANDELION_STEM_MAX_HOPS
                                   : DANDELION_SWAP_STEM_MAX_HOPS;
}
inline uint32_t dandelionStayPct(DandelionKind kind) {
  return kind == DandelionKind::Tx ? DANDELION_STEM_STAY_PCT
                                   : DANDELION_SWAP_STEM_STAY_PCT;
}
inline bool dandelionShouldStayInStem(uint32_t hop_count, DandelionKind kind,
                                      uint32_t rand_0_99) {
  return hop_count < dandelionMaxHops(kind) &&
         rand_0_99 < dandelionStayPct(kind);
}

// Advance a stem hop counter without wrapping.
//
// hop_count arrives on the wire from an untrusted peer. A bare `hop_count++`
// on a wire value of UINT32_MAX wraps to 0, which is below max_hops and
// therefore hands the sender a fresh stem budget on every pass — the hop bound
// stops being a bound. Saturate at max_hops instead: dandelionShouldStayInStem
// then sees hop_count == max_hops and correctly forces the STEM -> FLUFF
// transition.
//
// SCOPE: this bounds hops only against the wrap. It does NOT authenticate
// hop_count, which is a serialized wire field outside every signed digest, so
// a hostile relay can still re-emit an offer with hop_count = 0 and obtain a
// fresh budget. Truly bounding hops requires binding the field into the
// signature (see the open finding in CHANGELOG.agent.md). This is
// defence-in-depth, not a trust boundary.
inline uint32_t dandelionAdvanceHop(uint32_t hop_count, DandelionKind kind) {
  const uint32_t max_hops = dandelionMaxHops(kind);
  return hop_count < max_hops ? hop_count + 1 : max_hops;
}

// HⲶ∆T CD denominations (atomic units, 7 decimal places)
const uint64_t AMOUNT_TIER_0 = 80000000;    // 8 HⲶ∆T
const uint64_t AMOUNT_TIER_1 = 800000000;   // 80 HⲶ∆T
const uint64_t AMOUNT_TIER_2 = 8000000000;  // 800 HⲶ∆T
const uint64_t AMOUNT_TIER_3 = 80000000000; // 8,000 HⲶ∆T
// TESTNET TIERS
const uint64_t TEST_AMOUNT_TIER_0 = 8000000;    // 0.8 FIRE
const uint64_t TEST_AMOUNT_TIER_1 = 80000000;   // 8 FIRE
const uint64_t TEST_AMOUNT_TIER_2 = 800000000;  // 80 FIRE
const uint64_t TEST_AMOUNT_TIER_3 = 8000000000; // 800 FIRE

// Epoch duration for HEAT CD terms & fees/interest distribution
const uint64_t EPOCH_DURATION_BLOCKS =
    900; // 5 days (180 blks/day)        // Mainnet: 900 blocks (5 days at
         // 480s/block)
const uint64_t TESTNET_EPOCH_DURATION_BLOCKS =
    10; // Testnet: 10 blocks (fast epochs for testing)

// CD Fee Pool — funded by atomic swap fees / distributed as interest to CD
// holders
const uint64_t SWAP_FEE_RATE_BPS =
    100; // 1% of swap claim/refund amount (100 basis points)
const uint64_t SWAP_FEE_RATE_DIVISOR = 10000; // basis point denominator
const uint64_t FEE_POOL_RATE_PRECISION =
    1000000ULL; // 1e6 fixed-point (fits uint32_t for div128_32)
const uint64_t TESTNET_SWAP_FEE_RATE_BPS =
    100; // 1% on testnet (same as mainnet)
const uint64_t WALLET_MINT_TWAP_MARGIN_BPS = 50;
const uint64_t WALLET_SWAP_SLIPPAGE_BPS = 50;
const uint64_t HEARTH_MAX_BLOCK_PRICE_MOVE_PCT = 100;

// ─── Fuego Cost Index (FCI) — on-chain miner inflation oracle ────────────
// Miners embed TX_EXTRA_MINER_BASKET_VOTE (0x38) in their coinbase.
// Votes are integers in US cents (399 = $3.99), power in milli-USD. The chain
// never fetches prices or converts currency; the daemon does both sides of a
// conversion and rounds once before sealing the vote.
//
// Quorum: 39% of epoch blocks must carry a vote for a category to update.
// Absent quorum → that commodity carries its previous epoch median forward.
//
// Trimmed median: 25% of extremes discarded per category before median.
// This filters structural urban/rural price differentials automatically.
//
// Quarterly gate: the Hearthstone reference only re-bases when power or gas AND
// one of milk, bread, eggs, rice or beef cleared quorum inside the trailing
// quarter. A category without quorum keeps its last accepted price at full
// weight.
//
// Phase 1: payouts disabled. All on-chain votes permanently recorded
//          for auditable back-pay when Phase 2 (DIGM) activates.
const uint32_t FCI_EPOCH_BLOCKS = EPOCH_DURATION_BLOCKS;
const uint32_t FCI_MIN_QUORUM = 351;   // 39% of 900 blocks
const uint32_t FCI_TRIM_PCT = 25;      // 25% each tail discarded
const uint32_t FCI_EPOCHS_PER_QUARTER = 18; // one quarter of the 72-epoch term
const uint64_t FCI_INDEX_SCALE = 100ULL;    // index par is 100 cents
const uint64_t FCI_HEARTHSTONE_INITIAL_CENTS = 158ULL; // $1.58 launch reference

// Commodity basket — Day-0 USD baselines, in the integer units the vote
// carries. Six categories are cents per natural retail unit (399 = $3.99).
// Power is milli-USD per kWh (788 = $0.788/kWh): electricity is quoted to
// three decimals everywhere, and one cent is a 5% step at US prices — far too
// coarse for a category carrying 30% of the index.
//
//   Power: 1 kWh electric     $0.194   → 194   milli-USD/kWh
//   Gas:   1 gallon petrol    $4.11    → 411   cents/gallon
//   Milk:  1 gallon whole     $4.19    → 419   cents/gallon
//   Bread: 1 kg loaf          $4.13    → 413   cents/kg
//   Eggs:  1 dozen large A    $2.30    → 230   cents/dozen
//   Beef:  1 kg sirloin       $30.72   → 3072  cents/kg
//   Rice:  1 kg uncooked      $2.46    → 246   cents/kg
const uint32_t FCI_BASELINE_POWER = 194U; // milli-USD per kWh
const uint32_t FCI_BASELINE_GAS = 411U;   // cents per gallon
const uint32_t FCI_BASELINE_MILK = 419U;  // cents per gallon
const uint32_t FCI_BASELINE_BREAD = 413U; // cents per kg loaf
const uint32_t FCI_BASELINE_EGGS = 230U;  // cents per dozen
const uint32_t FCI_BASELINE_RICE = 246U;  // cents per kg uncooked
const uint32_t FCI_BASELINE_BEEF = 3072U; // cents per kg sirloin

// Composite weights (must sum to 100)
const uint32_t FCI_WEIGHT_POWER = 30; // 30% — electricity
const uint32_t FCI_WEIGHT_GAS = 25;   // 25% — gasoline/gallon
const uint32_t FCI_WEIGHT_RICE = 15;  // 15% — rice/kg (staple)
const uint32_t FCI_WEIGHT_MILK = 10;  // 10% — milk/gallon
const uint32_t FCI_WEIGHT_BREAD = 10; // 10% — bread/kg
const uint32_t FCI_WEIGHT_EGGS = 5;   // 5% eggs/dozen
const uint32_t FCI_WEIGHT_BEEF = 5;   // 5% sirloin/kg

// A quarterly peg update can move at most 5.04% of the current reference.
const uint32_t FCI_MAX_QUARTERLY_DRIFT_BPS = 504;
// An item's accepted price moves at most this far toward the voted median per epoch.
const uint32_t FCI_MAX_EPOCH_PRICE_MOVE_BPS = 1000;

// Phase 1: payouts disabled. Phase 2 will set this true and allocate DIGM.
const bool FCI_PAYOUTS_ENABLED = false;
// ─────────────────────────────────────────────────────────────────────────

// The current AFK soft-order path locks XFG to the maker's wallet and requires
// the maker to send a separate payout. It is not a trustless atomic lock.
constexpr bool AFK_SOFT_ORDER_EXECUTION_ENABLED = false;
const uint32_t CD_TRANSFER_MIN_REMAINING_TERM =
    1; // minimum term for transferred CD

// CD term limits in epochs (1 epoch = 900 blocks ≈ 5 days on mainnet, 10 blocks
// on testnet)
const uint32_t CD_MIN_EPOCHS = 6;  // minimum 6 epochs (~1 month)
const uint32_t CD_MAX_EPOCHS = 72; // maximum 72 epochs (~1 year on mainnet)
const uint32_t TESTNET_CD_MIN_EPOCHS =
    1; // testnet minimum (keep 1 for fast testing)
const uint32_t TESTNET_CD_MAX_EPOCHS = 72; // testnet maximum

// Allowed CD Tiers (Epochs)
const std::vector<uint32_t> CD_ALLOWED_TIERS = {6, 18, 36, 72};

const uint64_t BANKING_FEE_BPS_DIVISOR = 10000; // basis point denominator
// Atomic-swap fee split, by block major version (percent, divisor 100).
//
// v11 routes the whole fee to the two places that pay for the swap product:
// CD yield and the Bonus Vault that floors it. The AuntPoL leg is retired at
// v11 — the AuntPoLHearth position is funded by the mint premium and
// the PWR instead — but the constant and its accumulator stay so pre-v11
// blocks replay with the split they actually settled.
const uint64_t AUNTPOL_FEE_CD_SHARE_PCT_PRE_V11 =
    69; // pre-v11: 69% of epoch swap fees → CD Yield Pool
const uint64_t AUNTPOL_FEE_BONUS_VAULT_PCT_PRE_V11 =
    11; // pre-v11: 11% of epoch swap fees → Bonus Vault (yield floor reserve)
const uint64_t AUNTPOL_FEE_HEARTH_LEG_SHARE_PCT_PRE_V11 =
    20; // pre-v11: 20% of epoch swap fees → AuntPoL Reserve

const uint64_t AUNTPOL_FEE_CD_SHARE_PCT_V11 =
    80; // v11+: 80% of epoch swap fees → CD Yield Pool
const uint64_t AUNTPOL_FEE_BONUS_VAULT_PCT_V11 =
    20; // v11+: 20% of epoch swap fees → Bonus Vault (yield floor reserve)
const uint64_t AUNTPOL_FEE_HEARTH_LEG_SHARE_PCT_V11 =
    0; // v11+: AuntPoL leg retired (kept so legacy counters still replay)
// Yield floor: in an epoch whose fee-derived rate falls below this, the
// Bonus Vault tops each CD up to it. Flat — independent of term, since
// base interest already compounds and so already rewards duration.
//
// Same 1e6 fixed-point scale as the epoch fee rate. The top-up is SIMPLE
// on the original principal (it does not compound), so the annual figure
// is just rate x epochs-per-year:
//     111 x 72 / 1e6 = 0.799%/yr
// 72 epochs is the protocol's own year (DEPOSIT_MAX_TERM) — 360 days at
// 900 blocks x 480s = 5 days per epoch. A calendar year is 73.05 epochs,
// which puts the real figure at 0.81%.
//
// Target is 0.8%/yr. Raise it only out of observed vault surplus: the
// floor is a liability, and the vault is fed by the Bonus Vault share of swap
// fees, so a floor the vault cannot cover degrades to a first-come haircut at
// settlement rather than paying out.
const uint64_t CD_YIELD_FLOOR_RATE = 111;
const uint64_t EPOCHS_PER_YEAR = 73; // 65700 blocks/yr / 900 blocks/epoch

// Dollar view of the FCI reference. FCI_HEARTHSTONE_INITIAL_CENTS is the single
// source of truth; consensus reads the integer cents, and this double exists
// only for display code. Never hand-edit this to a different number.
const double HEAT_PEG_USD =
    static_cast<double>(FCI_HEARTHSTONE_INITIAL_CENTS) / 100.0;

// HEAT mint burn split
const uint64_t MINT_BURN_EF_PCT =
    50; // 50% of XFG burned → Eternal Flame (permanent deflation)
const uint64_t MINT_BURN_PWR_PCT = 50; // 50% of XFG burned → PWR

// AuntPoL sub-allocation
const uint64_t AUNTPOL_LP_PCT =
    60; // 60% of AuntPoL → LP Reserve (CD yield floor + Hearth LP)
const uint64_t AUNTPOL_RESERVE_PCT =
    40; // 40% of AuntPoL → Reserve Balance (CD yield floor backstop)

// Autonomous AuntPoL Vault
const uint64_t VAULT_EPOCH_SNAPSHOT_DEPTH = 100;

// AuntPoL virtual counter intervals (in epochs)
const uint32_t AUNTPOL_COUNTER_XFG_MINT_EPOCH_INTERVAL =
    8; // every 8th epoch: convert PWR burn credits → counter HEAT
const uint64_t GENERAL_RESERVE_EPOCH_CONVERT_PCT =
    80; // 80% of GENERAL_RESERVE swap fee XFG converted at epoch boundary

// Bootstrap repayment
const uint64_t BOOTSTRAP_REPAY_PCT =
    20; // 20% of AuntPoL swap fee share → bootstrap repayment vault

// REMOVED: legacy bond constants (0xCB/0xCC retired — no bond claims exist)

// HEAT Deposits
const uint64_t DEPOSIT_MIN_AMOUNT = AMOUNT_TIER_0;      // 8 HEAT minimum CD
const uint64_t BURN_DEPOSIT_MIN_AMOUNT = AMOUNT_TIER_0; // 8 HEAT minimum burn
// CD term limits in blocks (derived from epochs)
const uint32_t DEPOSIT_MIN_TERM =
    CD_MIN_EPOCHS * EPOCH_DURATION_BLOCKS; // 6 * 900 = 5400 blocks (~1 month)
const uint32_t DEPOSIT_MAX_TERM =
    CD_MAX_EPOCHS * EPOCH_DURATION_BLOCKS; // 64,800 blocks (~1 year)
// Testnet
const uint32_t TESTNET_DEPOSIT_MIN_TERM =
    TESTNET_CD_MIN_EPOCHS * TESTNET_EPOCH_DURATION_BLOCKS; // 10 blocks
const uint32_t TESTNET_DEPOSIT_MAX_TERM =
    TESTNET_CD_MAX_EPOCHS * TESTNET_EPOCH_DURATION_BLOCKS; // 720 blocks

const uint32_t HEAT_TERM =
    ((uint32_t)(-1));            // 0xFFFFFFFF marks HEAT (permanent)
const uint32_t TERM_REGULAR = 0; // 0 marks regular XFG transfer
const uint32_t DEPOSIT_TERM_LP =
    0xFFFFFFFD; // LP share marker (term for Hearth liquidity)
const uint32_t DEPOSIT_TERM_YIELD =
    DEPOSIT_MIN_TERM; // CD minimum term for FuCIA deposits
const uint32_t DEPOSIT_TERM_POOL_XFG =
    0x504F4C58; // 'POLX' — AMM pool receives XFG (unspendable)
const uint32_t DEPOSIT_TERM_POOL_HEAT =
    0x504F4C48; // 'POLH' — AMM pool receives HEAT (unspendable)
const uint32_t DEPOSIT_TERM_SWAP_RECEIVE_XFG =
    0x53575258; // 'SWRX' — user receives XFG from HEAT→XFG swap
const uint32_t DIGM_TERM = 0x44494D47; // 'DIMG' — DIGM colored coin marker

// DIGM peg: 1 DIGM = 0.10 HEAT = 1,000,000 atomic HEAT
const uint64_t DIGM_PEG_HEAT_ATOMIC = 1000000; // 0.10 HEAT in atomic units
const uint64_t DIGM_MINT_MIN_HEAT = 1000000;   // 0.10 HEAT minimum (1 DIGM)

const uint64_t HEAT_MINT_MIN_HEAT = 1000000; // 0.1 HEAT minimum mint
// Mint premium: the share of a HEAT mint's declared XFG burn withheld from
// the minter to fund BOTH legs of the AuntPoLHearth position. It is a haircut
// inside the burn, not a surcharge: the minter's cap is
// heat(xfgBurned) - heat(premiumXfg). The withheld premiumXfg is credited to
// the AuntPoLHearth XFG leg (it is not burned), and the heat(premiumXfg) it buys is
// minted to the AuntPoLHearth HEAT leg. Total HEAT created still equals
// heat(xfgBurned): the minter's outputs plus the premium HEAT. The premium
// HEAT and the premium XFG pair at the launch ratio, so the position is
// self-funding and needs no PWR transfer.
const uint64_t HEAT_MINT_PREMIUM_BPS =
    100; // 1.0% of the burn → AuntPoLHearth XFG + HEAT legs (v11+)

// v11+ note denominations, descending, atomic units: 1 and 3 per decade
// (docs/plans/2026-12-08-pq-public-amount-binned-notes.md §5.2). From v11
// every new note output of an asset is one of its values; larger amounts
// repeat the top note.
const std::vector<uint64_t> XFG_NOTE_DENOMINATIONS = {
    10000000000, 3000000000, 1000000000, 300000000, 100000000, // 1000 .. 10 XFG
    30000000,    10000000,   3000000,    1000000,   300000,    // 3 .. 0.03 XFG
    100000,      30000,      10000,      3000,      1000,      // 0.01 .. 0.0001 XFG
};
// v11+: a quarter's re-mint payout is at most this many notes; the rest stays
// due. A miner reward under 1000 XFG splits into at most 28 notes, so a
// coinbase carries at most 40 outputs.
const size_t REMINT_PAYOUT_MAX_NOTES = 12;
const std::vector<uint64_t> HEAT_NOTE_DENOMINATIONS = {
    3000000000, 1000000000, 300000000, 100000000, 30000000, // 300 .. 3 HEAT
    10000000,   3000000,    1000000,   300000,    100000,   // 1 .. 0.01 HEAT
};

// HEAT output bill denominations (descending, in atomic units).
// Every HEAT mint decomposes into these standard sizes so outputs pool
// into shared per-amount decoy pools for ring-signature privacy.
// 1 HEAT = 10^CRYPTONOTE_DISPLAY_DECIMAL_POINT = 10,000,000 atomic.
const std::vector<uint64_t> HEAT_BILL_DENOMINATIONS = {
    5000000000, // 【500𐅪】 HⲶ∆T
    1000000000, // 【100𐅪】
    500000000,  //  【50𐅪】
    100000000,  //  【10𐅪】
    50000000,   //   【5𐅪】
    10000000,   //   【1𐅪】
    5000000,    //  〖𐅪.5〗 HⲶ∆T
    1000000,    //  〖𐅪.1〗
};

const uint64_t HEARTH_FEE_BPS = 100; // 1.0% Hearth taker fee (total)
const uint64_t HEARTH_FEE_DIVISOR = 10000;

// Hearth taker-fee split, by block major version (percent, not bps — the
// divisor is 100). V11 pays for depth: the pool and the book are new, so most
// of the fee goes back to the makers who quoted it. V12 flips the emphasis to
// savers once the depth has a track record. The two legs always sum to 100.
const uint64_t HEARTH_CD_SHARE_PCT_V11 = 30; // v11: 30% CD yield / 70% maker
const uint64_t HEARTH_CD_SHARE_PCT_V12 = 70; // v12: 70% CD yield / 30% maker
const uint64_t ORDER_PRICE_TICK = COIN / 100000; // 0.00001 HEAT/XFG: 0.008% of the 0.125 launch price
const uint64_t HEARTH_MINT_MAX_BPS_PER_BLOCK =
    800; // HEAT minted per block ≤ 8% of the pool's HEAT reserve at block open
const uint64_t HEARTH_AUNTPOL_MAX_SPOT_DEVIATION_BPS =
    200; // AuntPoLHearth pairs only while pool spot is within 2% of the oracle price
const uint64_t HEARTH_ORACLE_SHORT_WINDOW = 8; // blocks in the short median
const uint64_t CD_CREATION_FEE_MIN_BPS = 25;  // 0.25% for a CD_MIN_EPOCHS (~1 month) CD
const uint64_t CD_CREATION_FEE_MAX_BPS = 100; // 1% for a CD_MAX_EPOCHS (~1 year) CD
const uint64_t LIMIT_ORDER_MIN_XFG = COIN;          // smallest SELL_XFG deposit (1 XFG)
const uint64_t LIMIT_ORDER_MIN_HEAT = COIN / 10;    // smallest BUY_XFG deposit (0.1 HEAT)
const uint32_t LIMIT_ORDER_MAX_TTL_BLOCKS = 5400;   // ~30 days: expiry required, at most this far out
const uint32_t LIMIT_ORDER_DEFAULT_TTL_BLOCKS = 1260; // ~7 days when a wallet caller names no expiry
const uint32_t LIMIT_DEPOSITS_MAX_PER_BLOCK = 100;
const uint32_t LIMIT_ORDER_WITHDRAW_RETRY_BLOCKS = 10; // wallet waits this long before retrying a failed auto-withdraw
const uint64_t HEARTH_BACKSTOP_MAX_BPS =
    800; // backstop fills per block ≤ the lower of 8× auction volume and 8% of the pool's XFG reserve
constexpr uint64_t HEARTH_POOL_SEED_XFG =
    8000; // 8,000 XFG at genesis (COIN units)
constexpr uint64_t HEARTH_POOL_SEED_HEAT =
    1000; // 1,000 HEAT at genesis (8:1 ratio, 8 XFG = 1 HEAT @ $1.58 CPI-adj)
const uint64_t HEARTH_MIN_XFG_DEPTH =
    5000; // 5,000 XFG minimum (aspirational depth target)
const uint64_t HEARTH_MIN_HEAT_DEPTH =
    5000; // 5,000 HEAT minimum (at 8:1 ratio)

// Hearth pool governance bootstrap (one-time initialization at v11 activation)
const uint64_t HEARTH_INITIAL_XFG = 8000U * 10000000U; // 8,000 XFG pool side
const uint64_t HEARTH_INITIAL_HEAT =
    1000U * 10000000U; // 1,000 HEAT pool side (8:1 ratio)

// DIGM stablecoin — pegged to 0.10 HEAT (CPI-adjusted, not USD)
const uint64_t DIGM_V1_CAP = 10000; // 10,000 DIGM total v1 supply
const uint64_t DIGM_PEG_HEAT =
    1000000; // 0.1 HEAT in atomic units (HEAT COIN = 10^7)
const uint64_t DIGM_PRIMARY_POOL_SEED_DIGM = 5000; // HEAT/DIGM pool: 5,000 DIGM
const uint64_t DIGM_PRIMARY_POOL_SEED_HEAT =
    5000000000ULL;                // 500 HEAT = 5,000 DIGM × 0.1 HEAT/DIGM
const uint64_t DIGM_FEE_BPS = 30; // 0.3% swap fee
const uint64_t DIGM_FEE_DIVISOR = 10000;

// DIGM cross-chain lock terms (HTLC-style for STARK bridge)
const uint64_t DIGM_LOCK_TERM = 0x44494D4C;    // "DIML" — DIGM lock
const uint64_t DIGM_UNLOCK_TERM = 0x44494D55;  // "DIMU" — DIGM unlock
const uint64_t STARK_TARGET_CHAIN_BASE = 8453; // Base chain ID for DIGM bridge
const uint32_t STARK_NETWORK_ID_MAINNET = 1;   // Mainnet network ID
const uint32_t STARK_NETWORK_ID_TESTNET = 2;   // Testnet network ID
const uint32_t STARK_TARGET_CHAIN_ETH = 1;     // Ethereum mainnet chain ID
const uint32_t STARK_COMMITMENT_VERSION = 3;   // STARK commitment version (v3)
const uint64_t HEAT_LAUNCH_RATIO_NUM = 8;      // 8 XFG per 1 HEAT
const uint64_t HEAT_LAUNCH_RATIO_DENOM = 1;    // denominator (1)

// DIGM Bancor curve — DISABLED (replaced by fixed HEAT pool peg)
const uint64_t DIGM_BANCOR_MAX_SUPPLY = 0; // disabled
const uint64_t DIGM_BANCOR_CW_NUM = 10000; // 100% (unused)
const uint64_t DIGM_BANCOR_CW_DENOM = 10000;

static_assert(DEPOSIT_MIN_TERM > 0, "Bad DEPOSIT_MIN_TERM");
static_assert(DEPOSIT_MIN_TERM <= DEPOSIT_MAX_TERM, "Bad DEPOSIT_MAX_TERM");

const uint64_t MULTIPLIER_FACTOR = 100;   /* old conceal code */
const uint32_t END_MULTIPLIER_BLOCK = 50; /* cocneal deposit code */

static constexpr uint64_t POISSON_CHECK_TRIGGER =
    10; // Reorg size that triggers poisson timestamp check
static constexpr uint64_t POISSON_CHECK_DEPTH =
    60; // Main-chain depth of poisson check. The attacker will have to tamper
        // 50% of those blocks
static constexpr double POISSON_LOG_P_REJECT =
    -75.0; // Reject reorg if probability of timestamps being genuine is less
           // than e^x, -75 = 10^-33

const size_t MAX_BLOCK_SIZE_INITIAL = 800000;
const uint64_t MAX_BLOCK_SIZE_GROWTH_SPEED_NUMERATOR = 100 * 1024;
const uint64_t MAX_BLOCK_SIZE_GROWTH_SPEED_DENOMINATOR =
    365 * 24 * 60 * 60 / DIFFICULTY_TARGET;

const uint64_t CRYPTONOTE_LOCKED_TX_ALLOWED_DELTA_BLOCKS = 1;
const uint64_t CRYPTONOTE_LOCKED_TX_ALLOWED_DELTA_SECONDS =
    DIFFICULTY_TARGET_DRGL * CRYPTONOTE_LOCKED_TX_ALLOWED_DELTA_BLOCKS;
const uint64_t CRYPTONOTE_LOCKED_TX_ALLOWED_DELTA_SECONDS_V2 =
    DIFFICULTY_TARGET * CRYPTONOTE_LOCKED_TX_ALLOWED_DELTA_BLOCKS;

const size_t CRYPTONOTE_MAX_TX_SIZE_LIMIT =
    CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE_CURRENT -
    CRYPTONOTE_COINBASE_BLOB_RESERVED_SIZE; /* maximum transaction size */
const size_t CRYPTONOTE_OPTIMIZE_SIZE =
    100; /* proportional to CRYPTONOTE_MAX_TX_SIZE_LIMIT */

const uint64_t CRYPTONOTE_MEMPOOL_TX_LIVETIME =
    (60 * 60 * 12); /* 12 hours in seconds */
const uint64_t CRYPTONOTE_MEMPOOL_TX_FROM_ALT_BLOCK_LIVETIME =
    (60 * 60 * 12); /* 12 hours in seconds */
const uint64_t CRYPTONOTE_NUMBER_OF_PERIODS_TO_FORGET_TX_DELETED_FROM_POOL =
    7; /* CRYPTONOTE_NUMBER_OF_PERIODS_TO_FORGET_TX_DELETED_FROM_POOL *
          CRYPTONOTE_MEMPOOL_TX_LIVETIME  = time to forget tx */

// The v11 ring minimum counts the outputs that were usable this many blocks earlier, twice the
// blocks a transaction waits in the pool at the target interval, so a ring of every usable
// output stays valid while it waits.
const uint32_t RING_COUNT_LAG_BLOCKS = 180;

const size_t FUSION_TX_MAX_SIZE =
    CRYPTONOTE_BLOCK_GRANTED_FULL_REWARD_ZONE * 30 / 100;
const size_t FUSION_TX_MIN_INPUT_COUNT = 12;
const size_t FUSION_TX_MIN_IN_OUT_COUNT_RATIO = 4;

const uint32_t UPGRADE_HEIGHT_V2 = 147958; //{Hardhome}
const uint32_t UPGRADE_HEIGHT_V3 = 154321; //{Longclaw}
const uint32_t UPGRADE_HEIGHT_V4 = 300000; //{Dracarys}
const uint32_t UPGRADE_HEIGHT_V5 = 324819; //{Ironborn}  CN7  (variant1)
const uint32_t UPGRADE_HEIGHT_V6 = 345678; //{Ice&fire}  CN8  (variant2)
const uint32_t UPGRADE_HEIGHT_V7 = 657000; // Apotheosis  Fango
const uint32_t UPGRADE_HEIGHT_V8 = 800000; // Dragonborne (emission|deposits)
const uint32_t UPGRADE_HEIGHT_V9 = 826420; //{Godflame}  (emission|UPX2|Fuego)
const uint32_t UPGRADE_HEIGHT_V10 =
    1003000; //{Wildfire}  (@fire aliases|dynamaxin|dandelion+|SwapXFG)
const uint32_t V10_HEATWAVE_REFUSAL_HEIGHT = 1040000;
const uint32_t UPGRADE_HEIGHT_V11 =
    1111111; //{HEATWAVE}  HEAT + HEARTH exchange
const uint32_t UPGRADE_HEIGHT_V12 =
    2000000; //{SILENTFIRE}  HEAT CDs + unified outputs + hidden amounts + MLSAG
             //+ BP+
const uint32_t CD_ACTIVATION_HEIGHT = UPGRADE_HEIGHT_V12;
// Testnet schedule. v12 starts after 1000 so v11 rules (Hearth auction after the
// 72-block bootstrap, re-mint quarters, FCI vote tallies) run long enough to test.
const uint32_t TESTNET_UPGRADE_HEIGHT_V2 = 2;
const uint32_t TESTNET_UPGRADE_HEIGHT_V3 = 3;
const uint32_t TESTNET_UPGRADE_HEIGHT_V4 = 4;
const uint32_t TESTNET_UPGRADE_HEIGHT_V5 = 5;
const uint32_t TESTNET_UPGRADE_HEIGHT_V6 = 6;
const uint32_t TESTNET_UPGRADE_HEIGHT_V7 = 17;
const uint32_t TESTNET_UPGRADE_HEIGHT_V8 = 18;
const uint32_t TESTNET_UPGRADE_HEIGHT_V9 = 19;
const uint32_t TESTNET_UPGRADE_HEIGHT_V10 = 25;
const uint32_t TESTNET_V10_HEATWAVE_REFUSAL_HEIGHT = 28;
const uint32_t TESTNET_UPGRADE_HEIGHT_V11 = 30;
const uint32_t TESTNET_UPGRADE_HEIGHT_V12 = 1000;
const uint64_t TESTNET_DIFFICULTY_TARGET = DIFFICULTY_TARGET_TESTNET;
const uint32_t HEATWAVE_TAG_CUTOFF_HEIGHT = UPGRADE_HEIGHT_V11;
const uint32_t JANUS_BASE_GRACE_BLOCKS = 720; // F8: 0x09 optional for this many blocks after v11
             // upgradekit
             //
const unsigned UPGRADE_VOTING_THRESHOLD = 90; // percent
const size_t UPGRADE_VOTING_WINDOW = EXPECTED_NUMBER_OF_BLOCKS_PER_DAY;
const size_t UPGRADE_WINDOW = EXPECTED_NUMBER_OF_BLOCKS_PER_DAY;

static_assert(0 < UPGRADE_VOTING_THRESHOLD && UPGRADE_VOTING_THRESHOLD <= 100,
              "Bad UPGRADE_VOTING_THRESHOLD");
static_assert(UPGRADE_VOTING_WINDOW > 1, "Bad UPGRADE_VOTING_WINDOW");

const char CRYPTONOTE_BLOCKS_FILENAME[] = "blocks.dat";
const char CRYPTONOTE_BLOCKINDEXES_FILENAME[] = "blockindexes.dat";
const char CRYPTONOTE_BLOCKSCACHE_FILENAME[] = "blockscache.dat";
const char CRYPTONOTE_POOLDATA_FILENAME[] = "poolstate.bin";
const char P2P_NET_DATA_FILENAME[] = "p2pstate.bin";
const char CRYPTONOTE_BLOCKCHAIN_INDICES_FILENAME[] = "blockchainindices.dat";
const char MINER_CONFIG_FILE_NAME[] = "miner_conf.json";

} // namespace parameters

// Fuego Developer Fund ( @fuegodev ) receives network registration fees for
// fire aliases. const char FUEGO_DEV_FUND_ADDRESS[] =
// "fireVHx639SLMhzmBoJ8drTXbVyv2eRG6A8aMLc1taTiRNwk8pnwXpBDUSjH1dT5fg7yVVZrKkvm31CmigAMdVDg7sgxJmAUNp";

// Fuego Development Fund ( @fuegoxfg ) receives network banking fees on HEAT
// CDs and general donations
//
// ============================================================================
// !! LAUNCH BLOCKER — MUST BE FIXED BEFORE v11 SHIPS !!
// ============================================================================
// TEMPORARY DEVELOPMENT PLACEHOLDER (2026-09): this address+view-key pair is a
// throwaway dev wallet, not the real production dev fund. It exists so the
// alias-registration fee's destination check (below) has a real, matching
// key pair to derive-and-compare against during development.
//
// SECURITY (audit R2-4, 2026-10-08): a CryptoNote view secret key decrypts
// EVERY incoming payment to the address it belongs to. The value below is in
// the repository and in every release binary built from it. Unlike the vault
// key finding (R2-1), this one is NOT gated behind an activation height: the
// alias-fee destination check at Blockchain.cpp reads these constants on every
// v10+ block that registers an alias, so the secret is live today.
//
// Required before v11 launches:
//   1. Generate a real production dev-fund wallet.
//   2. Replace BOTH constants below from that same wallet — mismatched pairs
//      fail the fee check on every alias registration.
//   3. Get the view secret out of source. The fee check needs it only to derive
//      the expected stealth address; either inject it at build time or commit
//      a precomputed expected-key constant and derive nothing from a secret.
//   4. Never commit the production view secret, on any branch.
// ============================================================================
const char FUEGO_DEV_FUND_ADDRESS[] =
    "fire4c3EeknNCLob735kM2VbzF7caWU7WLcyZGD2U9Q3Pjg74tu7CdGK36zXNKrA5kbm1cbQV6"
    "EMD2cQ64c1xnAy9ot19mSowk";
// !! LAUNCH BLOCKER — see the warning above. This is a live view secret key: !!
// !! anyone holding it can decrypt payments sent to FUEGO_DEV_FUND_ADDRESS.   !!
const char FUEGO_DEV_FUND_VIEW_SECRET_KEY_HEX[] =
    "1844735ad5affe443d78d694fe1be33129af4c880b91a0793b20f4680595b90a";

// Standard individual aliases are @fire aliases (V10 feature).
// Group/multi-sig "tandalias" are in design phase (see
// docs/design/group-aliases-plan.md).

const char CRYPTONOTE_NAME[] = "fuego";
const char GENESIS_COINBASE_TX_HEX[] =
    "013c01ff0001b4bcc29101029b2e4c0281c0b02e7c53291a94d1d0cbff8883f8024f5142ee"
    "494ffbbd0880712101bd4e0bf284c04d004fd016a21405046e8267ef81328cabf3017c4c24"
    "b273b25a";

const uint8_t TRANSACTION_VERSION_1 = 1;
const uint8_t TRANSACTION_VERSION_2 = 2;

const uint8_t BLOCK_MAJOR_VERSION_1 = 1;
const uint8_t BLOCK_MAJOR_VERSION_2 = 2;
const uint8_t BLOCK_MAJOR_VERSION_3 = 3;
const uint8_t BLOCK_MAJOR_VERSION_4 = 4;
const uint8_t BLOCK_MAJOR_VERSION_5 = 5;
const uint8_t BLOCK_MAJOR_VERSION_6 = 6;
const uint8_t BLOCK_MAJOR_VERSION_7 = 7;
const uint8_t BLOCK_MAJOR_VERSION_8 = 8;
const uint8_t BLOCK_MAJOR_VERSION_9 = 9;
const uint8_t BLOCK_MAJOR_VERSION_10 = 10;
const uint8_t BLOCK_MAJOR_VERSION_11 = 11;
const uint8_t BLOCK_MAJOR_VERSION_12 =
    12; // HEAT CDs + unified output/input types + hidden amounts + MLSAG
const uint8_t LEGACY_SPEND_CAP_MAJOR_VERSION = BLOCK_MAJOR_VERSION_11;
const uint8_t BLOCK_MAJOR_VERSION_13 = 13; // Deprecated: orderbook moved to v11

inline bool funsaSubaddressActivated(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11;
}

// Owner decision 2026-11-27: v11 blocks and the pool carry no alias tag (0xEA,
// 0xEC, 0xED). Aliases open at v12 under the F9 rules; blocks before v11 keep
// the rules they were mined under.
inline bool aliasTagsRefused(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11 && blockMajorVersion < BLOCK_MAJOR_VERSION_12;
}
inline bool aliasOwnerRulesApply(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_12;
}

// Owner decision 2026-12-11: from v11 no block or pool transaction may create a
// MultisignatureOutput. Spending existing ones (MultisignatureInput) is never gated.
inline bool multisigOutputsAllowed(uint8_t blockMajorVersion) {
  return blockMajorVersion < BLOCK_MAJOR_VERSION_11;
}

// From v11 every HEAT note, CD, LP share and pool marker is a TransactionOutputNote (tag
// 0x8). Release 1.10.13 cannot parse that tag, so it is refused below v11; the legacy
// commitment output (tag 0x4) is refused from v11.
inline bool noteOutputsAllowed(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11;
}
inline bool legacyCommitmentOutputsAllowed(uint8_t blockMajorVersion) {
  return blockMajorVersion < BLOCK_MAJOR_VERSION_11;
}
inline bool retiredTransactionTypesAllowed(uint8_t blockMajorVersion) {
  return blockMajorVersion < BLOCK_MAJOR_VERSION_11;
}

// Hearth taker-fee split for a block major version. Consensus paths must pass
// the version of the block they are settling, never a default: a reorg replays
// the block's own version and must recompute the same split.
inline uint64_t hearthCdSharePct(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_12
             ? parameters::HEARTH_CD_SHARE_PCT_V12
             : parameters::HEARTH_CD_SHARE_PCT_V11;
}
inline uint64_t hearthMakerRebatePct(uint8_t blockMajorVersion) {
  return 100 - hearthCdSharePct(blockMajorVersion);
}

// Limit-order deposit bounds. Every resting order is scanned in every block,
// so the set must stay bounded: a minimum size, a required expiry, a cap on
// new deposits per block.
inline uint64_t limitOrderMinAmount(uint8_t side) {
  return side == 1 ? parameters::LIMIT_ORDER_MIN_XFG : parameters::LIMIT_ORDER_MIN_HEAT;
}
inline bool limitOrderExpiryValid(uint32_t expiration, uint32_t height) {
  return expiration > height && expiration - height <= parameters::LIMIT_ORDER_MAX_TTL_BLOCKS;
}
// Wallet side: the absolute expiry height for an order a caller asked to expire
// at `requested` (0 = default TTL) when the next block is `nextHeight`.
inline uint32_t limitOrderExpiryFor(uint32_t requested, uint32_t nextHeight) {
  return requested == 0 ? nextHeight + parameters::LIMIT_ORDER_DEFAULT_TTL_BLOCKS : requested;
}

// From v12 each AuntPoLHearth leg has one source: the CD creation fee funds the XFG
// leg, so the mint premium's XFG is burned and only its HEAT funds the HEAT leg.
inline bool mintPremiumFundsXfgLeg(uint8_t blockMajorVersion) {
  return blockMajorVersion < BLOCK_MAJOR_VERSION_12;
}

// HEAT one block may mint, from the pool's HEAT reserve at block open.
inline uint64_t hearthMintCapHeat(uint64_t reserveHeat) {
  return (reserveHeat / 10000) * parameters::HEARTH_MINT_MAX_BPS_PER_BLOCK;
}

// Mint premium for a block major version. Consensus paths pass the version of
// the block they are settling, never a default: a reorg replays the block's
// own version and must recompute the same premium.
inline uint64_t heatMintPremiumBps(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11
             ? parameters::HEAT_MINT_PREMIUM_BPS
             : 0;
}

// premiumXfg = xfgBurned × bps / 10000. Split so the multiply cannot overflow
// for any burn the supply cap allows.
inline uint64_t heatMintPremiumXfg(uint64_t xfgBurned,
                                   uint8_t blockMajorVersion) {
  const uint64_t bps = heatMintPremiumBps(blockMajorVersion);
  if (bps == 0) return 0;
  return (xfgBurned / 10000) * bps + ((xfgBurned % 10000) * bps) / 10000;
}

// Atomic-swap fee split for a block major version. Same rule as the Hearth
// helpers: the caller passes the version of the block being settled, never a
// default, so a reorg replays the split that block actually settled.
inline uint64_t auntPolFeeCdSharePct(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11
             ? parameters::AUNTPOL_FEE_CD_SHARE_PCT_V11
             : parameters::AUNTPOL_FEE_CD_SHARE_PCT_PRE_V11;
}
inline uint64_t auntPolFeeBonusVaultPct(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11
             ? parameters::AUNTPOL_FEE_BONUS_VAULT_PCT_V11
             : parameters::AUNTPOL_FEE_BONUS_VAULT_PCT_PRE_V11;
}
inline uint64_t auntPolFeeHearthLegSharePct(uint8_t blockMajorVersion) {
  return blockMajorVersion >= BLOCK_MAJOR_VERSION_11
             ? parameters::AUNTPOL_FEE_HEARTH_LEG_SHARE_PCT_V11
             : parameters::AUNTPOL_FEE_HEARTH_LEG_SHARE_PCT_PRE_V11;
}

// Orderbook (v11+)
const uint32_t BOOTSTRAP_BLOCKS = 144; // ~24 hours HEARTH-only
const uint32_t TESTNET_BOOTSTRAP_BLOCKS = 72;
const uint32_t MAX_ORDERS_PER_BLOCK = 1000;
const uint32_t MAX_MARKET_PRICE_DEVIATION_PCT = 150;
const uint32_t MAX_MARKET_ORDER_LEVELS = 5;
const uint32_t MIN_DISTINCT_PARTIES = 2;
const uint32_t DEFAULT_ORDER_EXPIRATION_BLOCKS = 12600; // ~1 week
const uint32_t HEARTH_DEPTH_BAND_PCT = 10;
// Mint premium funds AuntPoLHearth reserves.

const uint8_t BLOCK_MINOR_VERSION_0 = 0;
const uint8_t BLOCK_MINOR_VERSION_1 = 1;

const size_t BLOCKS_IDS_SYNCHRONIZING_DEFAULT_COUNT =
    10000; // by default, blocks ids count in synchronizing
const size_t BLOCKS_SYNCHRONIZING_DEFAULT_COUNT =
    128; // by default, blocks count in blocks downloading
const size_t COMMAND_RPC_GET_BLOCKS_FAST_MAX_COUNT = 1000;

// Mainnet ports
const int P2P_DEFAULT_PORT = 10808;
const int RPC_DEFAULT_PORT = 18180;

/* P2P Network Configuration Section - Defines current P2P network version
and minimum version for communication between nodes */
const uint8_t P2P_VERSION_1 = 1;
const uint8_t P2P_VERSION_2 = 2;
const uint8_t P2P_CURRENT_VERSION = 1;
const uint8_t P2P_MINIMUM_VERSION = 1;
const uint8_t P2P_UPGRADE_WINDOW = 2;

// This defines minimum P2P version required for lite blocks propagation
const uint8_t P2P_LITE_BLOCKS_PROPAGATION_VERSION = 3;

const size_t P2P_LOCAL_WHITE_PEERLIST_LIMIT = 1000;
const size_t P2P_LOCAL_GRAY_PEERLIST_LIMIT = 5000;

const size_t P2P_CONNECTION_MAX_WRITE_BUFFER_SIZE = 64 * 1024 * 1024; // 64MB
const uint32_t P2P_DEFAULT_CONNECTIONS_COUNT = 8;
const size_t P2P_DEFAULT_ANCHOR_CONNECTIONS_COUNT = 2;
const size_t P2P_DEFAULT_WHITELIST_CONNECTIONS_PERCENT = 70; // percent
const uint32_t P2P_DEFAULT_HANDSHAKE_INTERVAL = 60;          // seconds
const uint32_t P2P_DEFAULT_PACKET_MAX_SIZE = 20971520; // 20 MB max packet size
const uint32_t P2P_DEFAULT_PEERS_IN_HANDSHAKE = 250;
const uint32_t P2P_MAX_INCOMING_CONNECTIONS = 250; // max incoming connections
const uint32_t P2P_MAX_INBOUND_PER_IP =
    8; // max inbound connections per remote IP
const uint32_t P2P_DEFAULT_CONNECTION_TIMEOUT = 5000;      // 5 seconds
const uint32_t P2P_DEFAULT_PING_CONNECTION_TIMEOUT = 2000; // 2 seconds
const uint64_t P2P_DEFAULT_INVOKE_TIMEOUT = 60 * 2 * 1000; // 2 minutes
const size_t P2P_DEFAULT_HANDSHAKE_INVOKE_TIMEOUT = 5000;  // 5 seconds
const uint32_t P2P_IP_BLOCKTIME = (60 * 60 * 24);          // 24 hr
const uint32_t P2P_IP_FAILS_BEFORE_BLOCK = 45;
const char P2P_STAT_TRUSTED_PUB_KEY[] = "";

// Mainnet Seed Nodes
const std::initializer_list<const char *> SEED_NODES = {
    "207.244.247.64:10808", "195.88.57.158:10808", "80.89.228.157:10808",
    "216.145.84.248:10808"};
//________________________________________________________________________________________________________________________
//  TESTNET PARAMETERS below
//--------------------------------------------------------------------------------------------------------------------------
const std::initializer_list<const char *> SEED_NODES_TESTNET = {
    "195.88.57.158:20808", "216.145.84.248:20808", "80.89.228.157:20808",
    "207.244.247.64:20808"};

const char GENESIS_COINBASE_TX_HEX_TESTNET[] =
    "010001ff0001b4bcc29101029b2e4c0281c0b02e7c53291a94d1d0cbff8883f8024f5142ee"
    "494ffbbd088071270141fe48f7498f42b4b4d0434a49be8294e4fdfd4cd4410f8b3d239c96"
    "ff3909520204f84d0f00";
const int P2P_DEFAULT_PORT_TESTNET = 20808;
const int RPC_DEFAULT_PORT_TESTNET = 28280;
const uint64_t CRYPTONOTE_PUBLIC_ADDRESS_BASE58_PREFIX_TESTNET =
    1075740; /* "TEST" address prefix */
const uint64_t CRYPTONOTE_SUBADDRESS_BASE58_PREFIX_TESTNET =
    222156832; /* "Tsub" V2 subaddress prefix */
const uint32_t TESTNET_HEAT_TERM =
    ((uint32_t)(-1)); // Forever term for burn transactions
const uint64_t TESTNET_HEAT_MINT_MIN_HEAT =
    100000; // 0.01 HEAT minimum mint (testnet scale)

//__________________________________________________________________________________________________________________________
//                       END  OF  TESTNET  P A  R   A    M    E     T      E R S
//--------------------------------------------------------------------------------------------------------------------------
struct CheckpointData {
  uint32_t height;
  const char *blockId;
};

#ifdef __GNUC__
__attribute__((unused))
#endif
// Blockchain Checkpoints:
// {<block height>, "<block hash>"},
const std::initializer_list<CheckpointData>
    CHECKPOINTS = {
        {800,
         "c1c64f752f6f5f6f69671b3794f741af0707c71b35302ea4fc96b0befdce8ce9"},
        {6484,
         "6378b6899aebdf73da9d56ac9db5257af024490d68e6dd8dfb284ee8bd0fb004"},
        {8008,
         "299702f163995cd790b5c45362c78ad596f8717d749ff9016ce27eaa625b8a5e"},
        {18008,
         "46baf8aea2b9472a9f127ad7cdcb01a871ecf20d710e9e0d3a2b13176a452112"},
        {63312,
         "57c815dd1480b6a1de7037f85aa510ff7c784b91808f3777451c030d40614ddb"},
        {80008,
         "19e65aec81a283e756c9b55a884927bcbffa4639c9fe21fd4894ef211e0e8472"},
        {108801,
         "0cb48287678f9df42a63c6c344f448ddce5316f9c5c03548e77d9a1193ebf5fd"},
        {147959,
         "cecc0692782cd1956fb12bf170c4ebd6c7b6bb5c12e7071ef2d98e7c940f1961"},
        {148000,
         "bd318f33b5f1804bc648ce847d4214cff8cfd7498483461db660a87e342eb0e9"},
        {154322,
         "73232b04d18cdc9cc6430194298166c6e775a55ff0f48e2f819f8ed5fd873df7"},
        {155433,
         "89be8af3d0a62454e95cf71cf7c17df9480ac337b4b5a294e0d75400b8989700"},
        {158000,
         "153b22f4912d1a6db9f235de40ae2be3a178eb44cbde8e2a4fe0c7727037ab34"},
        {180018,
         "3c0c6fd2f6c2805280f2079f50f772433957fae495ad81e305835bdb935fd21e"},
        {200000,
         "4c4555f73e54b43f62fe26950d3c7f877e35c448a1e865b5ea07aa09d971e0e5"},
        {222222,
         "801d187ca11851d0379c0fa4a790d26aa24e76835d26bf7e54f4b858bfd7ad53"},
        {250000,
         "1a2cfc1c53a62038468feff7f22a150a95ba65090842d09fadd97f789e1e00fc"},
        {260000,
         "968fc54cd727b5d70c4ccc1f9fe144c58bd909acc97cd27c491c4f6fc1b97087"},
        {280000,
         "fa6016236d07c8a5ab660f5ddd788f2f002bd518146e2bc379dd66d1bc7f94a8"},
        {300001,
         "ba7e401c03a9f5b2111ef402d8715761990ff53e31069c413f5c78c7cd819de9"},
        {320000,
         "2c42f527960ce443ffa645b0af85d85bdf10cf9df8625d900b4edd0b29b68735"},
        {324820,
         "99fb6b6c81c9ceff7bcdef0667cf270a5300dec6393de21bd599d414eef38569"},
        {333333,
         "d58919713e37e4317a3e50c12639fe591958d2e43637cf8f99f596c6c8275241"},
        {342600,
         "cae28d470dddbc42fbc0f0a9d3345add566f23dea8130c9ae900697d0e1580c9"},
        {345679,
         "8ce385e3816ce48adfe13952e010d1207eaf006e366e67c65f0e19cd1a550ce1"},
        {369369,
         "e32cf1e1b365690fb95544ce35c0e2c0ea846fab12cbd5c70a1d336689325973"},
        {400004,
         "07b68b28622969c3df1987d0d5c6259cedf661f277039662e817051384c9b5af"},
        {444444,
         "b3dd057a72e415861db116f9f7e49c3e9417e29614bf4962fe4f90e4632d0cef"},
        {500000,
         "30138ff16e9925fe7a8d2db702cf52da2822c614066c3d41d6bcbb704a47eeeb"},
        {555555,
         "b8bca0bc95a995f60e6e70d3d6d5efde291c4eb7a7ce4a76b126b47354ce74ef"},
        {600000,
         "bea84c3cde5c6c47ea739e33e09e39b672c33acae434d34ccc5bf1d8177fe29c"},
        {620000,
         "aff4cbc82e142ef03e4e4a9953034071c21752f9a7c00e5b385aa0cac0eeb9bb"},
        {640000,
         "63f664a39a9bc958fa61e5088862ab117f1f513fda16584f4ec7031087661fce"},
        {656000,
         "35b04e2217494c7b818eccad9b7f7fadc3d8d23a8e216dfcff444691fd57fc0f"},
        {656114,
         "6c5ff7712c1bd5716679969b3903a6711b258202e78a729907c2af0eb299214c"},
        {657001,
         "68cc01388e1e4a1b4a8fc885e911f0c09dbea594183111047d926fad41669a09"},
        {657002,
         "29952d93e156602008c03070089d6ba6375e770dda5d31603d7493eec23e8618"},
        {657025,
         "b654644cc363120a88f15e044cbe04935f7a0e347a72901a46d1db88348a7392"},
        {690000,
         "294f9c92ec345d23543ce7dfb7d2487cb6d3b3c64e6d0158b165bf9f530aef30"},
        {696969,
         "da78f75378ca0d84108f636119cb228ba7185f953f36511c4c80812d77664050"},
        {700000,
         "1ffc42a47c84a82a2a050d1607bbd5a4524c3b47099f6cf61f8dab5b24abbf2a"},
        {710000,
         "c7493d9721e3d5ebd196f035d8bb74bd5485443181840b05f62dd0b7709a14c4"},
        {720000,
         "673574f7b28a84ef81fb00f072d378fca271ba48e77250f225748c35ce873619"},
        {730000,
         "25020873d7851cd0b0787d8dd6a5eb758eb5c531bc793837e9399d9f05e0a4a4"},
        {740000,
         "5c1b20e346df61f719a6d39cef03ca53d6978f4b00915b61ce139a67a5ea5d8d"},
        {750000,
         "4fe3b7759428705b39f725ef1f5a9ce1b501c983de5e3079d30bc497f587242f"},
        {752411,
         "8675187b8a7bdf73ac93ac9d86f37315c0780a41ff4c0aa671f5d809b6c5b631"},
        {752593,
         "e270b1419d5ae8589ea8fdb148a6de6b02637432e76a1b23258324754a16f46f"},
        {777777,
         "82cbbe5436b1f273b4b7b3ebe6517cfe4ddff33dd365e438cc44f456f43fa71b"},
        {800001,
         "ee744efcc80fe4a483b21bf6918f72bfa19ca2b4324b51786c522428acffce98"},
        {810000,
         "ca66bed2600a0750f4dafe8ec7a8e4581b2ab9df326cc8f321ffd96bc2947b2c"},
        {820000,
         "6bb848f23668412e35c7bdcd60cd0aea70761d11f1f41204a1b8ca2d808e79d7"},
        {826421,
         "9a0158c87c062c63a675c65eda91c10bb6d7b68b854be783aa85b2cbbf3b8a55"},
        {830000,
         "cee38b0701df9f26a938f6c65a1f233d1f810e5f19eb1b4cb87b15d514342064"},
        {840000,
         "ec767b0e56d7002966e3184e197b3da06c5f94484bf6218781a38f59a75bfaab"},
        {888888,
         "b818f74d11ab6b16f86455986b3078217dd2eb0cac3de9b9a0c3111ebb07b9dc"},
        {895000,
         "2bc71e117bf0544ec1c4a193a0c012c106f0bedc0c27b62feeef944bb16b83e3"},
        {900000,
         "1cacd4c442ddc836020f5d21c9540cac8890a0d7bf7e9a6ed5b6615f0a564afa"},
        {910000,
         "99de18bcc18f47c2d4676f29b1ca01ae604c237bddfa8970da42b683705289b2"},
        {920000,
         "fb58c246ead757e74dc6b8eb54f52b86ec5f475aa2978abc9729adbfd939bbb5"},
        {930000,
         "bf4bdf3888e2593db332708e25c7de2bb8eabfb11d5df9324df666c338804629"},
        {940000,
         "f5c0bfd2f0f4c166dc3de05af75b7616f73a9e24ed8ab7c504c1aac4203eb817"},
        {950000,
         "c23a6da74e4d1ec8b2bc1debac5578d7c12ea70f3b03a692a62cab8d3c4431e1"},
        {960000,
         "1ac7447e9819be997209b0bd3fa56edeca31f4cd33068a1808db3ab2c6705f18"},
        {970000,
         "96f8735193c5435254d32c03d25b3747e059931cd3382c436d91b61cb6c6b871"},
        {980000,
         "1ae34b8d56a796bf5d82bd80ba9cb81e029deda46a293ebb225b26f33c8e240a"},
        {988000,
         "dd509fba899ecb1b7b58ea3023624fbd2b34df247056869c0ac4b59d65cfa6bf"},
        {988001,
         "c38e275d08f3a984484d920d9c65157384c6ea75cc95dbc0015b90b9fa3d3250"},
        {990000,
         "a4a9d7c492e4b4d939f8db069eee00fd85ee51b5b4f34a5edc9d335e59d41e51"},
        {999999,
         "5360676adc5525d5092680e1a31a0ab40b28deb3699eb5dabe0d3230e7bfcdd2"},
};

} // namespace CryptoNote

#define ALLOW_DEBUG_COMMANDS
// Knowledge has made you powerful but there is still so much you don't know.
