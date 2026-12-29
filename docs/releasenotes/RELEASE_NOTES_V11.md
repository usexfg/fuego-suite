# Fuego Suite v1.11.00 — HEATWAVE Release

| | |
|---|---|
| **Codename** | HEATWAVE |
| **Block Version** | `BLOCK_MAJOR_VERSION_11` |
| **Activation Height** | 1,111,111 |
| **Release Version** | v1.11.00 |
| **Testnet Activation** | Block 30 (v12 at block 1000; CDs from block 1001). Testnet relaunched 2026-11-19: every node must wipe its testnet data |
| **Previous** | v1.10.02 Wildfire (height 1,003,000) |
| **Next** | v1.12.00 SILENTFIRE (height 2,000,000) — HEAT CDs + unified outputs |

HEAT flatcoin, the Hearth on-chain AMM, the Fuego Cost Index, AuntPoL LP
management, a fee-routing rework, and a security pass closing the
vault drain primitive.

---

## HEAT Flatcoin (colored coin)

- HEAT targets purchasing power rather than a fiat peg, and it adjusts for inflation and CPI.
- Minting burns XFG at the Hearth pool TWAP price. The launch ratio is 1 HEAT = 8 XFG.
- From v11, every mint carries a 1% premium (`HEAT_MINT_PREMIUM_BPS = 100`). The premium is a haircut inside the declared burn, not a surcharge: the withheld premium XFG is credited to the AuntPoLHearth XFG leg (`m_auntPolHearthPendingXfg`) and is not burned, while the HEAT it buys is minted to the AuntPoLHearth HEAT leg (`m_auntPolHearthHeatReserve`). Total HEAT created still equals the HEAT value of the full burn.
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
- Per block after bootstrap: regenerate pool depth-band orders, run the call
  auction (user deposits + pool makers), then fill leftover user deposits on
  the AMM curve (`HEARTH_BACKSTOP_MAX_BPS` cap).
- Pool depth band is executed: `generatePoolOrders()` 0xF0-prefixed makers
  (adaptive spread 30–300 bps, `HEARTH_DEPTH_BAND_PCT` of reserves). Auction
  fills of those ids move pool reserves. They are not user escrow.
- Height-based expiry; expired orders keep deposit + proceeds claimable.
- Balanced LP deposits only (single-sided mints no shares — no dilution).
- The taker pays a 1% fee (`HEARTH_FEE_BPS = 100`). The split is versioned so that reorg replay recomputes the split the block settled. At v11, 30% accrues in the HEAT-denominated `cdHearthFeeAccumulator` and is minted into `CD_APY_POOL` at the epoch boundary, while 70% is the maker rebate paid to auction makers (or to LPs when the pool is the counterparty). At v12 the split flips to 70% CD and 30% maker.
- Consumed XFG is burned 50/50 between the Eternal Flame and the PWR.
- The bootstrap window runs `bootstrapBlocks()` blocks of AMM-only operation after the upgrade (mainnet 144, testnet 72), from the first v11 block; the call auction starts at the next block. It is a function of height, so nodes agree however they reached a block.
- The **AuntPoLHearth** maintains the protocol's own ratio-paired LP position. **Both legs are funded by the 1% mint premium**: the withheld premium XFG is the XFG leg, and the HEAT it buys is the HEAT leg (plus HEAT donations; the 0xFF fund tag carries HEAT only from v11, an XFG fund is refused in blocks and by the pool, and XFG is paid through the 0x1D AuntPoL fee tag: walletd `pay_auntpol_fee`, SimpleWallet `auntpol_fee`). The two legs are never cross-converted, and no PWR transfer is involved. The position compounds and drives bootstrap repayment through the two-leg owned-reserves check.

---

## Fuego Cost Index (FCI)

Miner-voted consumer basket, priced in integer cents (power in milli-USD/kWh).

- Seven items: power, gas, rice, milk, bread, eggs, beef.
- Weights: power 30, gas 25, rice 15, milk 10, bread 10, eggs 5, beef 5 (sum 100).
- Beef is 1 kg of boneless sirloin steak.
- Baselines (US averages, November 2026): power 194 milli-USD/kWh; in cents, gas 411 per gallon, rice 246 per kg, milk 419 per gallon, bread 413 per kg, eggs 230 per dozen, beef 3072 per kg.
- Miners vote via `TX_EXTRA_MINER_BASKET_VOTE`; trimmed median per category.
- An item's accepted price moves toward that median by at most 5% per epoch. A majority of voters that keeps voting false prices can still move prices 5% per epoch; the limit slows that, it does not stop it.
- Votes count from the first v11 block.
- The index (whole points, 100 = par) and the re-base target are rounded to nearest; ties round up.
- Quarterly re-base gate (applied from v12): power or gas, and at least one of milk, bread, eggs,
  rice or beef, must clear quorum within the trailing quarter. An item without quorum keeps its last
  accepted price at full weight. 5.04% max quarterly move.
- The quarterly target uses the average index over the quarter's epochs, not the last epoch's, so it reflects prices from about six weeks before the re-base.
- Under v11 the FCI records miner votes and runs every step (epoch close, trimmed medians, quorum, freshness, the index) but does not change the hearthstone and pays no DIGM rewards to FCI-voting blocks; both are reserved for v12.
- Per-category last-quorum epochs carried in the reorg snapshot.
- Every v11 block template carries the daemon's vote, including templates from `getblocktemplate`.
- Miners enter prices by hand with the daemon console commands `set_fci` and `show_fci`; no price fetcher is offered and the chain never fetches prices. Each price expires after 30 days (`--fci-stale-days`).
- Prices outside the US can be voted as the change since November 2026, measured in USD (`<item>_start`, `usd_rate`, `usd_rate_start`).
- Miner how-to: `docs/developer/fuego-cost-index.mdx`.

---

## Certificates of Deposit (CD) — v12 activation

- V12 activation (`CD_ACTIVATION_HEIGHT = 2,000,000`) introduces epoch-term-locked HEAT that earns protocol revenue yield.
- From v11, atomic swap fees split 80% to the CD Yield Pool, 20% to the Bonus Vault, and 0% to the AuntPoL. Blocks before v11 settled 69% CD, 11% Bonus Vault, and 20% AuntPoL, and reorg replay keeps that split. The AuntPoL leg was retired because the AuntPoLHearth is now funded by the mint premium itself — the withheld premium XFG is the XFG leg and the HEAT it buys is the HEAT leg — rather than by a swap-fee cut.
- The Bonus Vault pays tier-based loyalty bonuses of 2.5× for 72 epochs, 2× for 36 epochs, 1.5× for 18 epochs, and 1.25× for 6 epochs.
- There are exactly two protocol earnings streams: the Hearth swap fee (1% taker, versioned 30/70 at v11 and 70/30 at v12) and the atomic swap fee (1% + 1% = 2%, split 80/20 at v11+).
- The 1% mint premium is not revenue. It is a haircut inside the mint burn that funds both AuntPoL legs: the withheld XFG is the XFG leg and the HEAT it buys is the HEAT leg.
- The CD creation fee is not revenue either. From v12, when CDs open, it is 0.25% (6-epoch CD) to 1% (72-epoch CD) of the HEAT deposited, paid in XFG and credited to the AuntPoLHearth XFG leg; from then the mint premium's XFG is burned and the premium funds only the HEAT leg.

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

### Critical fix — R2-1 (AuntPoL vault drain)
- AuntPoL vault spend key was derivable from public data (`hash_to_scalar(keccak(genesisHash ‖ VAULT_KEY_SEED))`).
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

## Note denominations, fee floor and legacy spend cap (PQ plan Phase 0)

Plan: `docs/plans/2026-12-08-pq-public-amount-binned-notes.md` §9. Owner decision 2026-12-09: Phase 0 activates at v11, not v12. Blocks before 1,111,111 replay unchanged.

- Every new XFG key output, HEAT output and swap-receive output is a canonical note (1 and 3 per decade: 0.0001 to 1000 XFG, 0.01 to 300 HEAT). A transaction with an off-table output is refused by the pool and by blocks. CD terms, LP shares, DIGM, pool markers, escrows and legacy multisig keep exact amounts. Legacy outputs stay spendable.
- Coinbase pays the miner the note split of the reward rounded down to 0.0001 XFG; what it cannot pay is not generated. The quarterly re-mint payout is at most 12 notes, the rest stays due.
- Minimum fee is max(0.0008 XFG, 0.0001 XFG per output), enforced by blocks as well as the pool. A fusion pays none and returns its input total as the note split.
- HEAT below 0.01 that consensus fixes exactly (limit-order withdrawal, legacy HEAT input) leaves the transaction through the dust tag 0x10 into the AuntPoLHearth HEAT reserve.
- A ring index (per input type, asset and amount) refuses a spend that would hold more spent key images than it has ring-spendable outputs.
- Wallets build v11-shaped transactions from two pool lifetimes before the fork. Wallets older than this release build non-canonical outputs and below-floor fees; their transactions are refused from the first v11 block, so wallets, pools and exchanges must upgrade before height 1,111,111.
- New SwapXFG escrow funding is refused from the same point: the funding transaction (one exact input, no fee) cannot meet the rules. Claims and refunds of escrows funded earlier pay note outputs above the floor. Peers that sign the key exchange without the note-settlement marker are refused before funding.
- Block cache archive version 28: a cache from an earlier build is rebuilt.

---

## Cross-Chain Atomic Swaps (SwapXFG) — continued

- New swaps can start on BTC and LTC. Ethereum is closed for new swaps until a live test on Sepolia passes.
- SwapXFG TUI adopts the swap daemon's dynamic pair catalog (46 ids: 2 ACTIVE,
  40 GATED, 4 STAGED) with per-pair readiness guards; legacy 7-pair table is
  fallback when swapd is unreachable.
- Gate A: local escrow funding sufficiency check (fails closed).
- Before a sale starts, the daemon asks the wallet whether its outputs can fund
  the fee and the escrow in two separate transactions. A wallet that holds the
  XFG in one piece is asked whether to split it; nothing splits by itself.
  New: wallet RPC `swap_funding_check` and `split_for_swap`, the `reserve`
  field of `fund_swap_notes`, daemon RPC `split_swap_outputs`, and
  `xfg-swapd --approve-split`. A swap daemon of this release needs a wallet
  of this release.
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

- From v11 an alias registration that would not register (alias taken or
  reserved, owner already holding an alias, built for another network, or a
  second claim on the same alias or owner in one block) makes its transaction
  invalid. The 1 XFG re-mint burn is therefore kept only for an alias the
  registrant gets; losing a race for an alias costs nothing. Alias releases
  and transfers that would not apply are invalid too, the coinbase may carry
  no alias tag, and a registration's owner hash must match its owner address.
- `/get_alias_by_address` finds aliases owned by funsa subaddresses.

---

## Wallets: opt-in 26-word seed

New wallets can be created from a 26-word seed (24 entropy words, a version word and a checksum word) with `fire_wallet --generate-new-wallet <file> --seed26` or `walletd --generate-container --seed26`. The spend and view keys derive independently from one 256-bit seed. This is wallet-only and changes no consensus rule. Existing wallets, wallet files and 25-word seeds are unchanged, and a legacy wallet file is never rewritten into the new format.

GUI and mobile wallets cannot restore 26 words yet, so this seed type is a CLI and walletd feature for now. Format and key derivation: `docs/wallets/seed-26.md`.

A build without seed support does not open a seed wallet file. walletd reports an unsupported wallet version. An older fire_wallet reports "The password is wrong" and leaves the file untouched.

## Infrastructure & tooling

- `IndexManager` delegates blockchain indices; async `rebuildCache`.
- FCI prices entered by hand (`set_fci`, `show_fci`).
- MCP server (`mcp/fuego-mcp-server/`) for AI-agent integration.
- Solidity `PointTimelock` contract (15/15 tests pass).
- Docs: FCI reference + miner how-to (`docs/developer/fuego-cost-index.mdx`).

---

## Build & test summary

- C++ daemon: builds clean; ctest 53/55 (2 pre-existing live-e2e harnesses).
- Go: tui, swapxfg, dashboard — build + vet + test clean.
- Rust adaptor: 6/6 tests pass.
- Solidity: 15/15 tests pass.
- MCP: builds (tsc exit 0).

---

## Commit scope

Major areas since v1.10.02: HEAT + Hearth AMM, FCI (seven items, quarterly gate),
AuntPoLHearth, fee-routing rework (1% mint premium funds both AuntPoL legs,
80/20 atomic swap split, versioned Hearth 30/70 split,
CD creation fee in XFG to the AuntPoLHearth XFG leg from v12), public audit API, R2-1 vault fix, swap TUI
dynamic catalog, FCI price entry, MCP server, security audit remediation.

*Previous: v1.10.02 Wildfire (height 1,003,000)*
*Next: v1.12.00 SILENTFIRE (height 2,000,000) — HEAT CDs + unified outputs + hidden amounts*
