# Fuego Cost Index (FCI)

> **On-chain miner inflation oracle.**
>
> The Fuego Cost Index is a cost-of-living basket whose inputs are submitted by miners rather
> than by any company. Every block a participating miner finds carries that miner's reported
> prices for five everyday commodities. Aggregated over time, those votes approximate a real
> inflation index — computed by the people who actually pay the prices, recorded permanently
> on-chain, and attributable to a specific miner at a specific height.
>
> **Current status: the spec is complete, the writer ships, the reader does not.** The consensus
> parameters are fully specified and committed. Miners can emit `0x38` basket votes today. No code
> reads them back. See [Status](#status-what-ships-today-vs-what-does-not) before relying on
> anything in this document.

---

## Contents

- [What it is and why it exists](#what-it-is-and-why-it-exists)
- [The basket](#the-basket)
- [How a vote works](#how-a-vote-works)
- [Units: microUSD](#units-microusd)
- [Consensus specification](#consensus-specification)
- [CLI reference](#cli-reference)
- [FX conversion](#fx-conversion)
- [Oracle JSON](#oracle-json)
- [What a miner actually does](#what-a-miner-actually-does)
- [Operator log reference](#operator-log-reference)
- [Status: what ships today vs. what does not](#status-what-ships-today-vs-what-does-not)
- [Known documentation inconsistencies](#known-documentation-inconsistencies)
- [Recovering the consensus spec](#recovering-the-consensus-spec)
- [Source file map](#source-file-map)

---

## What it is and why it exists

HEAT is Fuego's flatcoin. It does not target a fiat currency — it targets **purchasing power**.
Its peg reference is fixed at `$1.58`, expressed as a Q1 2009 base
(`src/CryptoNoteConfig.h:251`, `docs/brand/brand-guidelines.md:158`).

A fixed nominal target does not stay a fixed real target. If the price of electricity, milk,
bread, eggs and petrol rises, `$1.58` buys less than it did, and HEAT's purchasing-power promise
quietly decays. The FCI is the proposed mechanism for correcting that drift against measured
goods prices rather than against a government's published statistic.

The design argument for sourcing those prices from miners:

- **Miners are already distributed.** They are a large set of independent operators spread across
  geography and electricity markets. No onboarding, no vendor relationship, no data licence.
- **Miners already observe the prices.** Electricity and groceries are direct operating costs of
  the business they are in. They are not reporting a number they looked up; they are reporting a
  number they paid.
- **That kills the Sybil problem.** An oracle that anyone can register for is an oracle that can be
  flooded. An oracle whose voters are already paying the measured cost in their own currency has
  an acquisition cost equal to actually running a miner.
- **Attribution is free.** Each vote lands inside a specific coinbase transaction, so the report
  is bound to a miner's spend-key-hash at a specific block height. A bad report is not anonymous
  and is not repudiable.

Fuego's stated model of sound money applies here as much as to the ledger: assurance should come
from verifiable accounting, not from faith in an authority. A central CPI number is faith in an
authority. A basket of signed miner reports, medians over the whole network, published on a fixed
cadence, is accounting.

> **Note on scope.** This document describes what the FCI *is for* and what has been *built*.
> The consensus-side aggregation described in the design rationale is
> [specified but not implemented](#planned--specified-but-not-implemented).

---

## The basket

Five commodities, chosen to straddle producer and consumer prices — energy inputs and household
staples (`src/CryptoNoteCore/MinerConfig.h:51-56`):

| Mask bit | Commodity | Unit as coded | `uint32_t` field | Example |
|----------|-----------|----------------|-------------------|---------|
| bit 0 | `power` | per kWh | `fciPower` | `$0.12/kWh` → `120000` |
| bit 1 | `milk` | per **gallon** (whole milk) | `fciMilk` | `$3.90/gal` → `3900000` |
| bit 2 | `bread` | per kg loaf | `fciBread` | `$2.50/kg` → `2500000` |
| bit 3 | `eggs` | per dozen (large) | `fciEggs` | `$3.00/dozen` → `3000000` |
| bit 4 | `gas` | per **gallon** (petrol/gasoline) | `fciGas` | `$3.50/gal` → `3500000` |

Energy (`power`, `gas`) and consumables (`milk`, `bread`, `eggs`) are deliberately represented on
both sides: a basket that only tracked groceries would ignore the cost that actually constrains
miner economics, and one that only tracked energy would ignore household purchasing power.

### `present_mask`

A bitmask records which commodities a miner is actually reporting
(`src/CryptoNoteCore/MinerConfig.h:44-50`):

```
bit 0 = power    bit 1 = milk    bit 2 = bread    bit 3 = eggs    bit 4 = gas
```

- A mask of `0` means **no FCI vote is written at all**. No extra bytes are appended to the
  coinbase, so a miner who does not participate mines byte-identical blocks to one who never
  heard of FCI. This is the backward-compatibility guarantee, and it is why the feature required
  no consensus-rule change to ship.
- A miner may report a partial basket. The mask is what makes that unambiguous — a consumer
  reading the chain can tell "this miner did not report eggs" from "this miner reported eggs at
  zero".

---

## How a vote works

The write path lives in `src/CryptoNoteCore/Miner.cpp:117-124`, at block-template time:

```cpp
// ── Inject FCI basket vote into coinbase TxExtra ──────────────────────
// present_mask == 0 → skip entirely; no extra bytes written, full backward compat.
// Phase 1: all votes land on-chain permanently for auditable DIGM back-pay.
if (m_fci_basket.present_mask != 0) {
  if (!addMinerBasketVoteToExtra(bl.baseTransaction.extra, m_fci_basket)) {
    logger(WARNING) << "[FCI] Failed to inject basket vote into coinbase extra";
  }
}
```

Flow:

1. `MinerConfig::init()` reads the CLI args and optional oracle JSON, converts local-currency
   prices to integer microUSD, and builds `present_mask`.
2. At startup the basket is logged so the miner can confirm it took effect
   (`Miner.cpp:227-246`).
3. Each time a block template is fetched, if `present_mask != 0`, the basket vote is appended to
   the base transaction's `extra` (TxExtra) field.
4. The vote therefore rides every block that miner finds, in the coinbase.

Because it lives in TxExtra rather than in a consensus field, FCI votes are **data, not state**.
Adding or removing a vote cannot change a block's hash for any other participant, cannot affect
validation, and cannot fork the chain. That property is what allowed the writer to ship ahead of
the reader.

### Coexistence with the Paradio vote

The FCI vote is independent of the unrelated Paradio song-title vote (tag `0x39`), and both may
appear in the same coinbase (`src/CryptoNoteCore/MinerConfig.h:74-78`):

```cpp
// ── Future DIGM Paradio vote ─────────────────────────────────────────────
// Miner-supplied UTF-8 song title (max 128 bytes on wire).
// Tag 0x39 — independent of FCI; both can coexist in one coinbase.
```

> **The FCI vote is `TX_EXTRA_MINER_BASKET_VOTE`, tag `0x38`** (`src/CryptoNoteConfig.h:197`).
> Paradio's song vote is `0x39`. The two are adjacent by design and independent in effect.

---

## Units: microUSD

All basket prices are stored as **integer microUSD** (µUSD = 0.000001 USD) in `uint32_t` fields.
No floats cross into the daemon's stored state.

The contract, from `src/CryptoNoteCore/MinerConfig.h:40-42`:

```cpp
// All stored as integer microUSD (µUSD = 0.000001 USD).
// FX conversion happens at init() via getCurrencyUsdRate(); consensus only
// ever sees µUSD integers — no floats cross into the daemon.
```

This matters for determinism: whatever the aggregation layer eventually does with these numbers,
it operates on integers with an exact, fixed scale. The µUSD granularity also makes sub-cent
commodity prices representable — electricity at `$0.12/kWh` is `120000` µUSD, precisely.

> ⚠️ **Do not "fix" the FCI constants in `CryptoNoteConfig.h` to cents.** The committed spec is
> microUSD and is authoritative. A working-tree edit at one point replaced the whole constant
> block with a comment claiming USD cents — that edit was corrupt and has been reverted. The
> committed constants match `MinerConfig.h:40` and `toMicroUsd()`: **microUSD**.

---

## CLI reference

All flags are optional. Defined in `src/CryptoNoteCore/MinerConfig.cpp:47-76`.

| Flag | Type | Default | Meaning |
|------|------|---------|---------|
| `--fci-power` | double | `0.0` | Electricity price per kWh, in local currency |
| `--fci-milk` | double | `0.0` | Whole milk price per **gallon**, in local currency |
| `--fci-gas` | double | `0.0` | Petrol/gasoline price per **gallon**, in local currency |
| `--fci-bread` | double | `0.0` | Bread price per kg loaf, in local currency |
| `--fci-eggs` | double | `0.0` | Eggs price per dozen (large), in local currency |
| `--fci-currency` | string | `"USD"` | ISO-4217 code the prices above are quoted in |
| `--fci-usd-rate` | double | `1.0` | 1 unit of `--fci-currency` = N USD |
| `--fci-oracle` | string | `""` | Path to `fci_oracle.json` from the auto-fetch script |
| `--fci-stale-warn-days` | uint32 | `30` | Age after which the daemon warns oracle data may be stale |

A price left at its `0.0` default is treated as *not reported* and does not set its mask bit.

### Worked examples

From the source's own comments (`MinerConfig.cpp:49-58`):

```bash
# USD (default currency) — displayed units, no scientific notation needed
--fci-power 0.12          # USD per kWh
--fci-gas   3.50          # USD per gallon
--fci-milk  3.90          # USD per gallon
--fci-bread 2.50          # USD per kg loaf
--fci-eggs  3.00          # USD per dozen

# Non-USD: state the currency, the rate, then the prices
--fci-currency EUR --fci-usd-rate 1.08 --fci-power 0.29
```

```bash
# Partial basket — only power and gas are reported
fuego-daemon --start-mining <address> --fci-power 0.29 --fci-currency EUR --fci-usd-rate 1.08
# → present_mask = 0x11 (bit 0 power, bit 4 gas)
```

---

## FX conversion

A miner may quote prices in any supported fiat. `getCurrencyUsdRate()` provides a compile-time
reference table of 20 ISO-4217 codes:

`USD` · `EUR` · `GBP` · `CAD` · `AUD` · `JPY` · `CHF` · `CNY` · `INR` · `BRL` · `MXN` · `KRW` ·
`SGD` · `NOK` · `SEK` · `DKK` · `NZD` · `ZAR` · `HKD` · `TRY`

Its own caveat (`MinerConfig.cpp`, above the table):

```cpp
// Returns approximate USD per 1 unit of the given ISO-4217 code.
// Values are compile-time reference rates. Miners should always prefer
// --fci-usd-rate for precision; these exist only as a convenience default.
// Never used by consensus — client-side conversion only.
```

Two consequences worth internalising:

- **The table is a convenience, not an authority.** It is a hardcoded snapshot that will drift
  from reality. `--fci-usd-rate` is the precise path.
- **An unknown currency returns `0.0`** rather than throwing, so the daemon can warn the miner
  instead of silently voting with garbage rates.

### `toMicroUsd()`

The single conversion point, in `MinerConfig.cpp`:

```cpp
uint32_t toMicroUsd(double localPrice, double usdRate) {
  if (localPrice <= 0.0 || usdRate <= 0.0) return 0;
  double usd = localPrice * usdRate;
  double raw = std::round(usd * 1000000.0);
  if (raw > static_cast<double>(UINT32_MAX)) return UINT32_MAX; // clamp
  return static_cast<uint32_t>(raw);
}
```

Non-positive input yields `0` (i.e. "not reported"), which leaves the mask bit clear. Overflow
clamps to `UINT32_MAX` — the maximum µUSD value is `$4294.97`, far above any real commodity price,
so the clamp is a guard against nonsense input rather than an operational path.

---

## Oracle JSON

`--fci-oracle` points at a JSON file of prices, so a miner can automate collection instead of
hardcoding rates (`MinerConfig.cpp`, `tryLoadOracleJson()`):

- **Only fields present in the file are overwritten.** Absent keys leave existing values alone,
  so a partial oracle file does not clear the rest of the basket.
- **CLI-explicit prices always win.** If a price was given on the command line, the JSON file
  does *not* override it. This is deliberate: the most explicit source of intent is the one the
  miner typed.
- **The daemon hot-reloads the file at each epoch boundary.** No restart needed to pick up new
  prices.
- **If `--fci-oracle` is empty, only CLI args are used.** The two mechanisms are additive, never
  required.
- **Staleness is warned, not enforced.** If the file's mtime is older than
  `--fci-stale-warn-days` (default 30), the daemon emits a yellow warning and still votes.

```cpp
// Try to read FCI prices from a JSON file written by the auto-fetch script.
// Returns true if any fields were loaded. Overwrites only present fields;
// CLI-explicit prices take priority and are NOT overwritten here.
```

The format is a flat, stdlib-only JSON object of numbers — no nesting, no arrays, unknown keys
silently skipped, malformed input safe:

```json
{ "power": 0.12, "milk": 3.90, "bread": 2.50, "eggs": 3.00, "gas": 3.50 }
```

> ⚠️ **`fci-autofetch` does not exist.** The daemon's staleness warning tells the miner to
> "Consider running fci-autofetch or updating manually" (`MinerConfig.cpp:143-144`), and
> `--fci-oracle`'s help text refers to the file it produces — but there is no such script
> anywhere in this repository, not even a stub. The daemon can consume `fci_oracle.json`; nothing
> here produces it. Supply your own collector, or use CLI flags.

---

## What a miner actually does

**Full participation:**

1. Set the currency and rate — `--fci-currency EUR --fci-usd-rate 1.08`
2. Set basket prices, or point at a JSON file — `--fci-power 0.29 --fci-gas 1.55`, or
   `--fci-oracle /var/lib/fuego/fci_oracle.json`
3. **Confirm the log line** — `[FCI] Basket vote active: mask=0x…` with your five prices. If you
   see `No basket prices configured`, the flags did not take and you are voting nothing.
4. The vote rides every block you find. Nothing further to do.

**Partial participation:** report only what you can price accurately. The mask makes the omission
explicit and legible.

**No participation:** omit every `--fci-*` flag. The daemon logs
`[FCI] No basket prices configured`, writes no extra bytes, and mines exactly as before.

---

## Operator log reference

Recognising state from the daemon log (`Miner.cpp:237-246`):

```
[FCI] Basket vote active: mask=0x11 power=120000 milk=0 bread=0 eggs=0 gas=3500000 (all in µUSD)
```

```
[FCI] No basket prices configured. Use --fci-power/milk/gas/bread/eggs or --fci-oracle to participate.
```

```
[FCI WARNING] <path> was last modified N days ago. Consider running fci-autofetch or updating manually.
```

(Yellow text. Note that the suggested remedy, `fci-autofetch`, does not exist — see
[Oracle JSON](#oracle-json).)

```
[FCI] Unknown currency 'XXX' — please supply --fci-usd-rate manually.
```

```
[FCI] Failed to inject basket vote into coinbase extra
```

The last line is a `WARNING`, not fatal — the block is still mined, just without the vote. Treat it
as a signal that something is wrong with the TxExtra write path.

---

## Consensus specification

The committed spec lives in `src/CryptoNoteConfig.h:196-237`. This is normative — implement
against these constants, not against the prose in this README.

```cpp
// ─── Fuego Cost Index (FCI) — on-chain miner inflation oracle ────────────
// Miners embed TX_EXTRA_MINER_BASKET_VOTE (0x38) in their coinbase.
// All prices are integer microUSD (1 µUSD = 0.000001 USD).
// FX conversion is client-side only; consensus never touches floats.
//
// Quorum: 39% of epoch blocks must carry a vote for a category to update.
// Absent quorum → that commodity carries its previous epoch median forward.
//
// Trimmed median: 25% of extremes discarded per category before median.
// This filters structural urban/rural price differentials automatically.
//
// Phase 1: payouts disabled. All on-chain votes permanently recorded
//          for auditable back-pay when Phase 2 (DIGM) activates.
const uint32_t FCI_EPOCH_BLOCKS = 900; // same window as CD epoch
const uint32_t FCI_MIN_QUORUM = 351;   // 39% of 900 blocks
const uint32_t FCI_TRIM_PCT = 25;      // 25% each tail discarded
```

### Day-0 baselines (microUSD)

| Commodity | Constant | Baseline |
|-----------|----------|----------|
| Power | `FCI_BASELINE_POWER` | `120000U` — $0.12 / kWh |
| Gas | `FCI_BASELINE_GAS` | `3500000U` — $3.50 / gallon |
| Milk | `FCI_BASELINE_MILK` | `3900000U` — $3.90 / gallon |
| Bread | `FCI_BASELINE_BREAD` | `2500000U` — $2.50 / kg loaf |
| Eggs | `FCI_BASELINE_EGGS` | `3000000U` — $3.00 / dozen |

These are seeds for the index, not the current price. The first published FCI value derives from
miner votes against these baselines.

### Composite weights (must sum to 100)

| Commodity | Constant | Weight | Rationale |
|-----------|----------|--------|-----------|
| Power | `FCI_WEIGHT_POWER` | **40** | Electricity — the binding constraint on miner economics |
| Gas | `FCI_WEIGHT_GAS` | **30** | Petrol/gallon — second energy input |
| Milk | `FCI_WEIGHT_MILK` | 10 | Household consumable |
| Bread | `FCI_WEIGHT_BREAD` | 10 | Household consumable |
| Eggs | `FCI_WEIGHT_EGGS` | 10 | Household consumable |

70% energy, 30% consumables. This is a deliberate choice: it makes the index track *cost of
production* primarily, which is what constrains the supply of sound money, with household
purchasing power as a minority signal.

### Drift cap

```cpp
// Drift cap: FCI movement limited per epoch to ±0.25% of current value.
// Prevents a sudden coordinated data-push from spiking the peg violently.
const uint32_t FCI_MAX_DRIFT_BPS = 25; // 0.25% in basis points
```

A hard defence against vote manipulation. Even a quorum-passing epoch cannot move the index more
than 25 bps.

### Quorum fallback

Per the spec comment: *"39% of epoch blocks must carry a vote for a category to update. Absent
quorum → that commodity carries its previous epoch median forward."*

Absent votes are therefore **not** zero and **not** an error. Each commodity advances
independently on its own quorum. A category only the large mining regions report will stall while
the rest continue to move — which is the intended failure mode: silence preserves the last known
good value instead of collapsing it.

### Phase 1 payouts

```cpp
// Phase 1: payouts disabled. Phase 2 will set this true and allocate DIGM.
const bool FCI_PAYOUTS_ENABLED = false;
```

---

## Status: what ships today vs. what does not

This is the section to read before acting on anything above.

### ✅ Ships

**Consensus specification** — the full parameter set in `src/CryptoNoteConfig.h:196-237`: tag ID,
quorum, trim, epoch window, baselines, weights, drift cap, payout flag.

**Miner-side writer** (complete):

| Capability | Location |
|------------|----------|
| CLI parsing for all 9 flags | `MinerConfig.cpp:47-76` |
| Local-currency → microUSD conversion | `toMicroUsd()` in `MinerConfig.cpp` |
| FX reference table (20 ISO codes) | `getCurrencyUsdRate()` in `MinerConfig.cpp` |
| Oracle JSON load with CLI precedence | `tryLoadOracleJson()` in `MinerConfig.cpp` |
| Epoch-boundary hot-reload + staleness warning | `MinerConfig.cpp` |
| `present_mask` construction | `MinerConfig.h:44-56` |
| Coinbase TxExtra injection (`0x38`) | `Miner.cpp:117-124` |
| Startup logging | `Miner.cpp:227-246` |

### ❌ Does not ship

**No code reads the `0x38` tag back out.** The spec is fully parameterised, but nothing consumes
it. There is no aggregator, no epoch processing, no trimmed-median computation, no quorum check, no
drift-cap enforcement, no persistence, and no state snapshot or rollback handling.

**HEARTHSTONE is not FCI-adjusted.** It is a hardcoded constant
(`src/CryptoNoteConfig.h:336-340`):

```cpp
const double HEARTHSTONE_USD = 1.58; // HEARTHSTONE reference in USD (launch constant)
// TODO(Phase 2): Fuego Cost Index adjustment — when enabled, HEARTHSTONE_USD
// updates periodically via FCI oracle to preserve purchasing power. Until then,
// HEAT is fixed at $1.58.
```

`src/Rpc/RpcServer.cpp:2898` reads that same static constant. Today, FCI votes are written,
retained on-chain, and consulted by nothing.

So the accurate framing is: **the parameters are complete and normative; the engine that applies
them is unwritten.** Phase 1 is a well-specified write path awaiting its reader.

### ⚠️ The CHANGELOG describes an engine that does not exist

`CHANGELOG.agent.md:94-128` records **"Fuego Cost Index (FCI) Consensus Engine & Multi-Staple
Inflation Adjustment"** with tasks marked `DONE` by *Antigravity* on *2026-10-15*, claiming:

- `processFciEpochWork()` with 25% trimmed median per commodity
- 39% quorum threshold and a quarterly publication rule
- ±0.25% drift cap
- dynamic HEARTHSTONE adjustment via `m_heatPegMicroUsd`
- `/get_fci_metrics` returning FCI index, HEARTHSTONE, quarterly inflation rate,
  per-commodity medians, and epoch vote counts
- FCI state in `EpochStateSnapshot`, rollback in `popBlock()`, persistence in `BlockCacheSerializer`
- constants `TESTNET_FCI_EPOCH_BLOCKS = 10`, `TESTNET_FCI_MIN_QUORUM = 4`,
  `FCI_QUARTER_EPOCHS = 18`, `FCI_BASELINE_HEAT_PEG_MICRO_USD = 1,580,000`

Of these, **only the numbers exist** — and they exist in `CryptoNoteConfig.h`, not as the symbols
the CHANGELOG names. Specifically absent from `src/`: `processFciEpochWork`, `m_heatPegMicroUsd`,
`get_fci_metrics`, `TESTNET_FCI_*`, and `FCI_QUARTER_EPOCHS`.

A reader consulting the CHANGELOG alone would conclude a working engine ships and the peg is
FCI-adjusted. Neither is true. Read the CHANGELOG section as a *design record for Phase 2*.

### CHANGELOG-only parameters

These appear **nowhere in code**, only in `CHANGELOG.agent.md`. Listed so the intended Phase 2
shape is legible — not because they can be relied on.

| Parameter | Specified value | Source |
|-----------|-----------------|--------|
| Quarterly publication rule | Publish when energy **and** ≥1 consumer good both updated | `CHANGELOG.agent.md:104` |
| Quarter length | 18 epochs | `CHANGELOG.agent.md:105` |
| Testnet epoch window | 10 blocks | `CHANGELOG.agent.md:105` |
| Testnet quorum | 4 | `CHANGELOG.agent.md:105` |
| Baseline HEARTHSTONE (µUSD) | 1,580,000 | `CHANGELOG.agent.md:105` |

Note the tension: `CryptoNoteConfig.h` specifies **per-epoch** advancement
(`FCI_EPOCH_BLOCKS = 900`, ≈5 days), while the CHANGELOG specifies **quarterly** publication
(18 epochs, ≈90 days). These are two different update cadences. Whoever implements the engine must
reconcile them — the constants in the header are the committed, normative ones.

For mainnet epoch sizing: 900 blocks ≈ 5 days, `EPOCHS_PER_YEAR = 73`
(`src/CryptoNoteConfig.h:246-249`).

---

## Known documentation inconsistencies

Three, all worth knowing before you trust a doc over the code.

**1. Rice is in the CHANGELOG but not the basket.** `CHANGELOG.agent.md:104` describes the
publication rule as requiring "at least one consumer good (milk, bread, eggs, **or rice**)". The
coded basket — `MinerConfig.h` and the `FCI_BASELINE_*` / `FCI_WEIGHT_*` constants — is power, gas,
milk, bread, eggs. There is no rice.

**2. Update cadence is specified two ways.** `CryptoNoteConfig.h` implies per-epoch advancement
(`FCI_EPOCH_BLOCKS = 900`). `CHANGELOG.agent.md:104-105` specifies quarterly publication over 18
epochs. Unreconciled. The header constants are committed and normative; the CHANGELOG describes
an intended later phase.

**3. The brand guide publishes FCI adjustment as live.** `docs/brand/brand-guidelines.md:158`
states:

> Peg reference: $1.58 USD (Q1 2009 base, Fuego Cost Index (FCI) adjusted)

`AGENTS.md` similarly says "adjusted for inflation starting Q1|2009". Neither is true today —
`HEARTHSTONE_USD` is a `const double` carrying a `TODO (Phase 2)`, and no engine consumes the votes.
These are the highest-consequence discrepancies here, because they are customer-facing.

**Also absent:** `fci-autofetch`. `--fci-oracle`'s help text, `tryLoadOracleJson()`'s comment, and
the daemon's own staleness warning all refer to a tool named `fci-autofetch` that produces
`fci_oracle.json`. No such script exists in this repository — a repo-wide search for `*fci*`
returns only the four source files and this document. The daemon consumes the file; nothing
supplies it.

---

## Recovering the consensus spec

The constants in `CryptoNoteConfig.h:196-237` were once deleted in an uncommitted working-tree
edit that replaced the whole block with a comment claiming USD cents and an "updated FCI section
above" which did not exist. The deletion was reverted from `HEAD`; this section exists so the
next person does not repeat it.

If the FCI constants ever appear to be missing:

```bash
git restore src/CryptoNoteConfig.h     # or: git checkout -- src/CryptoNoteConfig.h
grep -c "FCI_" src/CryptoNoteConfig.h  # expect 15
```

The unit is **microUSD**. `CryptoNoteConfig.h`, `MinerConfig.h:40`, and `toMicroUsd()` all agree.
If you find a comment claiming cents, it is not the committed state.

---

## Source file map

| File | Role |
|------|------|
| `src/CryptoNoteConfig.h:196-237` | **Normative spec**: tag `0x38`, quorum, trim, epoch, baselines, weights, drift cap, payout flag |
| `src/CryptoNoteConfig.h:336-340` | `HEARTHSTONE_USD` dollar view derived from `FCI_HEARTHSTONE_INITIAL_CENTS` |
| `src/CryptoNoteCore/MinerConfig.h:39-72` | Basket fields, `present_mask` layout, unit contract, oracle + staleness config |
| `src/CryptoNoteCore/MinerConfig.h:74-78` | Paradio vote (`0x39`); FCI/Paradio coexistence note |
| `src/CryptoNoteCore/MinerConfig.cpp:47-76` | All 9 `--fci-*` CLI arg descriptors |
| `src/CryptoNoteCore/MinerConfig.cpp` | FX table, `getCurrencyUsdRate()`, `toMicroUsd()`, `tryLoadOracleJson()` |
| `src/CryptoNoteCore/Miner.cpp:117-124` | Coinbase TxExtra vote injection (`0x38`) |
| `src/CryptoNoteCore/Miner.cpp:227-246` | Basket copy from config + startup logging |
| `src/CryptoNoteCore/Miner.h:95` | FCI basket member, populated at `init()` |
| `CHANGELOG.agent.md:94-128` | Phase 2 design record; names symbols that do not exist |
| `docs/brand/brand-guidelines.md:158` | Aspirational FCI-adjusted peg claim |

---

## Related

- `docs/developer/v11-p0-commitment-keys-and-asset-accounting-guide.md` — commitment-based
  key-image pools for asset-class transactions
- `docs/heat/` — HEAT flatcoin and CD yield design
- `AGENTS.md` — Fuego Suite architecture, subsystems, and protocol invariants