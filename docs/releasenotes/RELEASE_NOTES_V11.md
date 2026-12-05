# Fuego Suite v1.11.00 — HEATWAVE Release

| | |
|---|---|
| **Codename** | HEATWAVE |
| **Block Version** | `BLOCK_MAJOR_VERSION_11` |
| **Activation Height** | 1,111,111 |
| **Release Version** | v1.11.00 |
| **Testnet Activation** | Block 30 (v12 at block 1000; CDs from block 1001). Testnet relaunched 2026-11-19; 1.11.00 needs another wipe (BUY maker rebate paid on withdraw from v11): every node must delete its testnet data |
| **Previous** | v1.10.11 (Wildfire fork, activation height 1,003,000) |
| **Next** | v1.12.00 SILENTFIRE (height 2,666,666) — HEAT CDs + unified outputs |

HEAT flatcoin, the Hearth on-chain AMM, the Fuego Cost Index, treasury LP
management, a fee-routing rework, and a security pass closing the
treasury-vault drain primitive.

---

## HEAT Flatcoin (colored coin)

- HEAT targets purchasing power rather than a fiat peg, and it adjusts for inflation and CPI.
- Minting burns XFG at the Hearth pool TWAP price. The launch ratio is 1 HEAT = 8 XFG.
- From v11, every mint carries a 1% premium (`HEAT_MINT_PREMIUM_BPS = 100`). The premium is a haircut inside the declared burn, not a surcharge: the withheld premium XFG is credited to the AuntPoL XFG leg (`m_treasuryLpPendingXfg`) and is not burned, while the HEAT it buys is minted to the AuntPoL HEAT leg (`m_treasuryHeatReserve`). Total HEAT created still equals the HEAT value of the full burn.
- The launch premium is otherwise 0%, and the PI controller has been removed.
- The Hearthstone reference is $1.58 USD at launch (`FCI_HEARTHSTONE_INITIAL_CENTS = 158`). It stays there through v11; quarterly re-basing from the on-chain Fuego Cost Index starts at v12.

---

## Hearth Exchange (call auction + AMM)

- One inventory, two uses: constant-product AMM (`reserveXfg × reserveHeat`) for
  direct swaps and the post-auction backstop; the same reserves quoted as
  depth-band makers in the per-block call auction. Not one or the other.
- User limits are tx-extra-backed `TransactionExtraLimitDeposit` commitments (no
  gossip, no unbacked orders). Partial fills credit `proceedsXfg`/`proceedsHeat`,
  claimable via `TransactionExtraLimitWithdraw`.
- A BUY withdraw pays the HEAT escrow left, the XFG proceeds and the HEAT maker
  rebate (`proceedsHeat`). Earlier builds paid only the first two and left the
  rebate stranded on the order. The rebate was already counted in the HEAT
  supply when the fill credited it, so the withdraw mints nothing. A SELL has no
  XFG rebate.
- Per block after bootstrap: regenerate pool depth-band orders, run the call
  auction (user deposits + pool makers), then fill leftover user deposits on
  the AMM curve (`HEARTH_BACKSTOP_MAX_BPS` cap).
- Pool depth band is executed: `generatePoolOrders()` 0xF0-prefixed makers
  (adaptive spread 30–300 bps, `HEARTH_DEPTH_BAND_PCT` of reserves). Auction
  fills of those ids move pool reserves. They are not user escrow.
- Height-based expiry; expired orders keep deposit + proceeds claimable.
- Balanced LP deposits only (single-sided mints no shares — no dilution).
- The taker pays a 1% fee (`HEARTH_FEE_BPS = 100`). The split is versioned so that reorg replay recomputes the split the block settled. At v11, 30% accrues in the HEAT-denominated `cdHearthFeeAccumulator` and is minted into `CD_APY_POOL` at the epoch boundary, while 70% is the maker rebate paid to auction makers (or to LPs when the pool is the counterparty). At v12 the split flips to 70% CD and 30% maker.
- When the fee is paid in XFG (BUY_XFG fills and HEAT-to-XFG swaps), the CD share leaves the pool's XFG reserve and waits as pending XFG; nothing is valued at the oracle during the epoch. The atomic swap fee CD share (80% of swap fees) joins it at the epoch close. The close first buys HEAT from the Hearth pool with the pending XFG on the constant-product curve, with no fee, for as long as the pool prices HEAT within 3.33% (in XFG) of the dearest of the 8-block and epoch median spots, and for at most 8% of the pool's HEAT reserve. The XFG that does not fit is burned 50/50 to the Eternal Flame and the SWF and HEAT is minted for it at the lower of the oracle price and the pool spot before the buy. HEAT supply grows only by that minted HEAT. With no oracle price or no pool, the pending XFG carries to the next epoch. The bought and minted HEAT, plus the HEAT-side fee shares, set the CD yield rate. `/get_public_audit` and `/heat_metrics` report `cd_fee_xfg_pending`, `cd_fee_xfg_bought_heat_total`, `cd_fee_heat_bought_total`, `cd_fee_xfg_burned_minted_total` (inside the burn totals and `xfg_removed_from_circulation_total`) and `cd_fee_heat_minted_total`. Pending and bought XFG stay in circulation.
- The bootstrap window runs `bootstrapBlocks()` blocks of AMM-only operation after the upgrade (mainnet 144, testnet 72), from the first v11 block; the call auction starts at the next block. It is a function of height, so nodes agree however they reached a block.
- The **Treasury LP Manager (AuntPoL)** maintains the protocol's own ratio-paired LP position. **Both legs are funded by the 1% mint premium**: the withheld premium XFG is the XFG leg, and the HEAT it buys is the HEAT leg (plus HEAT donations). The two legs are never cross-converted, and no SWF transfer is involved. From v11 the epoch pairing waits (the legs carry over) unless the pool spot is within 2% of both the 8-block median and the epoch median of block spots, so holding the pool off-market for a few blocks cannot make the protocol pair at a displaced price. The position compounds and drives bootstrap repayment through the two-leg owned-reserves check.

---

## Fuego Cost Index (FCI)

Miner-voted consumer basket, priced in integer cents (power in milli-USD/kWh).

- Six categories: power, gas, rice, milk, bread, eggs.
- Weights: power 30, gas 25, rice 15, milk 10, bread 10, eggs 10 (sum 100).
- Baselines (cents): power 120 milli-USD/kWh, gas 350, rice 50, milk 100, bread 250, eggs 300.
- Miners vote via `TX_EXTRA_MINER_BASKET_VOTE`; trimmed median per category.
- Quarterly re-base gate (applied from v12): 3 of 6 categories must clear quorum within the trailing
  quarter (`FCI_MIN_FRESH_QUORUM = 3`); 5.04% max quarterly move.
- Under v11 the FCI records miner votes and runs every step (epoch close, trimmed medians, quorum, freshness, the index) but does not change the hearthstone and pays no DIGM rewards to FCI-voting blocks; both are reserved for v12.
- Per-category last-quorum epochs carried in the reorg snapshot.
- Rice appended as mask bit 5 (bits 0–4 unchanged; five-category votes serialize
  byte-identically to pre-rice format).
- Oracle tool: `tools/fci-oracle/` (BLS public API only).
- Miner how-to: `docs/developer/fuego-cost-index.mdx`.

---

## Certificates of Deposit (CD) — v12 activation

- V12 activation (`CD_ACTIVATION_HEIGHT = 2,666,666`) introduces epoch-term-locked HEAT that earns protocol revenue yield.
- From v11, atomic swap fees split 80% to the CD Yield Pool, 20% to the Bonus Vault, and 0% to the Treasury. Blocks before v11 settled 69% CD, 11% Bonus Vault, and 20% Treasury, and reorg replay keeps that split. The treasury leg was retired because the Treasury LP Manager is now funded by the mint premium itself — the withheld premium XFG is the XFG leg and the HEAT it buys is the HEAT leg — rather than by a swap-fee cut.
- The Bonus Vault pays tier-based loyalty bonuses of 2.5× for 72 epochs, 2× for 36 epochs, 1.5× for 18 epochs, and 1.25× for 6 epochs.
- The atomic swap fee is derived from the blocks and each side pays 1% of the escrow amount x (`sideFee(x) = floor(x / 100)`). The transaction that creates the escrow output leaves `sideFee(x)` as surplus on top of its network fee. The claim pays the claimer `x - sideFee(x)`, so its surplus is exactly `sideFee(x)`: the miner gets the 0.0008 XFG minimum fee out of it and the rest accrues. A refund withholds nothing. An escrow below 900,100 atoms is refused at v11 because its side fee could not pay a claim. For a 100 XFG swap the funder pays 100 + 1 + the funding network fee. On a claim the claimer receives 99; the protocol keeps 0.9992 at the claim (1.9992 in total) and the miner gets 0.0008. On a refund the funder gets 100 minus the network fee and the protocol keeps 1 in total. Consensus accrues the fees for the epoch close, and a pop restores them. The claim and refund transactions have one output and no treasury output. `/addswapfee` is retired and changes nothing. The `swap_fee_xfg_pending` field of `/get_public_audit` and `/heat_metrics` shows the withheld fee before the close. Escrows funded by 1.10.x (cooperative 2-of-2 ring spends) cannot be fee-checked by consensus and pay no protocol fee at v11. From v11 a transaction output to the vault spend or view key is refused. The 1.10.x treasury outputs on mainnet stay where they are: the first can be spent by anyone and the rest cannot be spent. `fuego-chainscan` reports them as `vault-key-output`. Swap offers use amount protocol 4; version 3 and version 2 offers are refused. The block cache version is 31, so a node rebuilds its cache on first start.
- There are exactly two protocol earnings streams: the Hearth swap fee (1% taker, versioned 30/70 at v11 and 70/30 at v12) and the atomic swap fee (1% paid by each side, 2% in total on a claimed swap and 1% on a refunded one, split 80/20 at v11+).
- The 1% mint premium is not revenue. It is a haircut inside the mint burn that funds both AuntPoL legs: the withheld XFG is the XFG leg and the HEAT it buys is the HEAT leg.
- The CD creation fee is not revenue either. From v12, when CDs open, it is 0.25% (6-epoch CD) to 1% (72-epoch CD) of the HEAT deposited, paid in XFG and credited to the AuntPoL XFG leg; from then the mint premium's XFG is burned and the premium funds only the HEAT leg.

---

## Public Audit API

- Typed `Blockchain::getPublicAuditSnapshot()` reading all counters/partitions/pool/tip
  under one state lock.
- RPC: `COMMAND_RPC_GET_PUBLIC_AUDIT` / `/get_public_audit` (public read, no API key).
- Gateway: `GET /v1/node/audit/balances` proxy; OpenAPI specs updated.
- SDK method added to all 10 client packages (JS, Python, Rust hand-written + 7
  generated). All monetary amounts are decimal strings (no 2^53 precision loss).
- `public_audit_tests`: 5/5 passed.

---

## Security

### Critical fix — R2-1 (treasury vault drain)
- Treasury vault spend key was derivable from public data (`hash_to_scalar(keccak(genesisHash ‖ VAULT_KEY_SEED))`).
- Fixed: `pushTransaction` now rejects any transaction naming a vault key image
  unconditionally; vault operations continue via internal `spendUtxos`/`mintVaultChangeUtxo`.
- Vault non-drainable via transactions.

### Audit round 1 + 2 (all CRITICAL/HIGH/MEDIUM fixed)
- H-1: uncaught `boost::bad_get` in `pushTransaction` rollback → remote daemon crash (FIXED + 12 tests)
- M-1: ignored `pushTransaction` return, partial connect state (FIXED)
- M-2: `SwapEscrow` key image missing Ed25519 domain check (FIXED)
- M-3: path traversal in `exportWallet`/`exportWalletKeys` (FIXED)
- L-2: ChaCha8 → ChaCha20-Poly1305 for swap secret-at-rest (FIXED, v1 read path retained)
- L-3: Rust `AdaptorSecret` `Debug` removed (FIXED)
- L-5: wallet key buffers wiped with store the optimizer must keep (FIXED)
- I-1: dead OAES exports deleted (FIXED)
- R2-1 CRITICAL: vault spend via tx rejected (FIXED)

### Deferred (LOW/INFO, documented)
- L-2b: wallet-file cipher upgrade (container format change, deferred by owner)
- R2-3: epoch fee-split integer dust (floor division; still present in the 80/20 v11 split)
- R2-5: early return from mutating epoch work
- I-2: `popen("which tor")` PATH-hijack caveat (optional)
- I-5: full epoch-mint dual paths (deferred to round 3)

### False positives (do not "fix")
- `sc_check`/`signum`/`sc_mulsub` timing claims rejected against source.
- Dev-fund view secret in source is view-only (cannot spend); classified as a
  transparency feature, not a vulnerability.

---

## Cross-Chain Atomic Swaps (SwapXFG) — continued

- SwapXFG TUI adopts the swap daemon's dynamic pair catalog (46 ids: 25 ACTIVE,
  17 ADAPTER, 4 STAGED) with per-pair readiness guards; legacy 7-pair table is
  fallback when swapd is unreachable.
- Gate A: local escrow funding sufficiency check (fails closed).
- Headless daemon mode (`--service`) + loopback JSON status endpoint.
- Adaptor-secret at-rest encryption upgraded to ChaCha20-Poly1305.
- Rust `AdaptorSecret` no longer derives `Debug`.

---

## Privacy

- Dandelion++ stem-fluff transaction relay (continued from v10).
- Alias registration privacy (per-tx sub-address rotation, ring mixin).
- HEAT sent to one funsa subaddress takes the single-key form XFG payments use
  (tx key r·D, one janus base, no per-output keys), so it reads like any other
  transaction. Both wallets (console and walletd). HEAT amounts stay public
  in v11, so the payment output is identifiable by its amount.

## Aliases

- Aliases open at v12, not v11: v11 blocks and the pool refuse every alias tag.
  The re-mint burn (`TX_EXTRA_REMINT_BURN`) is inactive until v12 has a payout
  rule that needs no view secret: every node refuses a transaction that carries
  one, `dev_donate` refuses in both wallets and in walletd, and the quarterly
  re-mint coinbase output does not exist. A mainnet alias registration owes
  its fee as a re-mint burn, so mainnet registrations wait for that rule;
  testnet registrations owe no fee. Before v11 the alias fee check is the
  1.10.11 rule again: any key output of at least 1 XFG.
- From v12 an alias registration that would not register (alias taken or
  reserved, owner already holding an alias, built for another network, or a
  second claim on the same alias or owner in one block) makes its transaction
  invalid. Alias releases and transfers that would not apply are invalid too,
  the coinbase may carry no alias tag, and a registration's owner hash must
  match its owner address.
- `/get_alias_by_address` finds aliases owned by funsa subaddresses.

---

## Infrastructure & tooling

- `IndexManager` delegates blockchain indices; async `rebuildCache`.
- FCI oracle tool (`tools/fci-oracle/`, BLS public API only).
- MCP server (`mcp/fuego-mcp-server/`) for AI-agent integration.
- Solidity `PointTimelock` contract (15/15 tests pass).
- Docs: FCI reference + miner how-to (`docs/developer/fuego-cost-index.mdx`).

---

## Feature to scenario map (V11_LAUNCH_TODO 9.4)

End-to-end scenarios are in `tests/E2E/HeatWalletScenarios.cpp` (`HeatWalletScenario`, `WalletdScenario`).
A feature with no scenario is listed as a gap.

| Feature | Scenario or test |
|---|---|
| HEAT mint, send, reopen, rescan | `MintedHeatReachesTheWalletAndTheSupply`, `SentHeatArrivesInTheOtherWallet`, `ReopenedWalletKeepsItsHeat`, `ResetWalletRescansToTheSameBalances` |
| Hearth buy, sell, quote | `BoughtHeatArrivesFromThePool`, `SoldHeatPaysXfgFromThePool`, `BuysAndSellsHeatAtTheQuote` |
| LP add and remove | `LiquidityAddedThenRemovedReturnsToTheProvider` |
| Limit orders: fill, stop, expiry, withdraw | `SellXfgOrderFillsAndWithdrawPaysTheProceeds`, `BuyXfgOrderFillsAndWithdrawPaysTheProceeds`, `BuyMakerRebateIsPaidAsHeatOnWithdraw` (both wallets), `StoppedOrderIsAutoWithdrawn`, `ExpiredOrderIsAutoWithdrawn`, `LimitOrdersFillStopAndWithdraw` |
| funsa subaddress | `FunsaSubaddressReceivesAndSpendsXfgAndHeat` (both wallets), `WalletdHeatToFunsaReadsLikeAnyPayment`, `FunsaHeldXfgPaysForMintSwapAndOrders` |
| Dev donation and quarterly re-mint | `DevDonationIsBurned`, `DevDonationIsBurnedAndRemintedAtTheQuarter` |
| Aliases | `RegisteredAliasResolvesToItsSubaddress`, `RacingAliasRegistrationsBurnOnlyForTheWinner`, `WalletdAliasIsOwnedByAFreshSubaddress` |
| FCI, AuntPoL, Hearth fee split, backstop, bootstrap, R2-1 | unit and core tests only (`FuegoCostIndexTest`, `TreasuryCoreTests`, `OrderbookAuctionTest`, `Phase5_AdversarialTests`); no E2E scenario |
| Public audit API | unit test only (`PublicAuditSnapshotTest`); no E2E scenario |
| Dandelion++ relay | unit test only (`DandelionStemTest`) |
| 80/20 atomic swap fee split | gap: no test found by name search |
| `PointTimelock` contract | `contracts/point-timelock/test/PointTimelock.t.sol` |
| FCI oracle tool, MCP server | `FciOracleJsonTest`; MCP has no tests (build only) |

---

## Build & test summary

- C++ daemon: builds clean; ctest 53/55 (2 pre-existing live-e2e harnesses).
- Go: tui, swapxfg, dashboard — build + vet + test clean.
- Rust adaptor: 6/6 tests pass.
- Solidity: 15/15 tests pass.
- MCP: builds (tsc exit 0).

---

## Commit scope

Major areas since v1.10.11: HEAT + Hearth AMM, FCI (six categories, quarterly gate),
treasury LP manager, fee-routing rework (1% mint premium funds both AuntPoL legs,
80/20 atomic swap split, versioned Hearth 30/70 split,
CD creation fee in XFG to the AuntPoL XFG leg from v12), public audit API, R2-1 vault fix, swap TUI
dynamic catalog, FCI oracle, MCP server, security audit remediation.

*Previous: v1.10.11 (Wildfire fork, activation height 1,003,000)*
*Next: v1.12.00 SILENTFIRE (height 2,666,666) — HEAT CDs + unified outputs + hidden amounts*
