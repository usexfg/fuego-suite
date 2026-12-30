# AGENTS.md — Fuego Suite

## Project Identity

- **Name**: Fuego (XFG) / Fuego Suite
- **Repository**: `github.com/usexfg/fuego-suite`
- **Language**: C++17 (daemon), Go (TUI), Rust (adaptor sigs, swap daemon)
- **Build**: CMake 3.16+, Make, Go 1.24+
- **Protocol**: CryptoNote (RingCT, ring signatures, subaddresses)

## Architecture

```
fuego-suite/
├── src/CryptoNoteCore/     # Consensus, blockchain, HEAT mint, Hearth orderbook
├── src/crypto/             # MLSAG, Pedersen, MuSig2, DLEQ, adaptor sigs
├── src/P2p/                # P2P networking, Levin protocol
├── src/Rpc/                # JSON-RPC server
├── src/Wallet*/            # CLI wallet (fire_wallet)
├── src/SwapDaemon/         # Cross-chain atomic swap daemon
├── src/SimpleWallet/       # Wallet launcher + swapxfg TUI launcher
├── tui/                    # Go TUI (fuego_suite terminal UI)
├── fuego-swapd-adaptor/    # Rust — adaptor signature lib (Schnorr+MuSig2+DLEQ)
├── contracts/              # Solidity/Rust HTLC contracts
├── mcp/                    # MCP server for AI-agent integration
├── docs/                   # Documentation (Mintlify MDX)
└── graphify-out/           # Knowledge graph (auto-generated)
```

## Key Subsystems

### Hearth Exchange (call auction + AMM, v11+)
- **Both mechanisms share one inventory.** `m_ammPool` is the constant-product balance sheet (`reserveXfg × reserveHeat`). Direct AMM swaps and the post-auction backstop price on that curve. The depth band is not a second book: it is the pool quoting that same inventory as makers in the call auction.
- **User limits** are tx-extra-backed `TransactionExtraLimitDeposit` commitments (no gossip, no unbacked orders). Partial fills credit `proceedsXfg/proceedsHeat`, claimable via `TransactionExtraLimitWithdraw`. Expiry is height-based; expired orders keep deposit + proceeds claimable. Each block walks only resting orders (`m_restingLimitOrders`) and, for pruning, withdrawn ones (`m_withdrawnLimitOrders`); both are derived from `m_limitDeposits` by `indexLimitOrder` and rebuilt on cache load. Wallets (walletd and SimpleWallet) withdraw their own expired or stopped orders after each sync (`limitOrdersDueForWithdraw`).
- **Per block (after 144-block AMM-only bootstrap):** (1) regenerate pool depth-band orders from reserves, (2) call auction of user deposits **plus** those pool orders, (3) AMM backstop fills leftover user deposits on the constant-product curve, volume-capped.
- **Pool depth band is real.** `generatePoolOrders()` builds 0xF0-prefixed makers (adaptive spread 30–300 bps, `HEARTH_DEPTH_BAND_PCT` of reserves). Auction fills with `orderId.data[0] == 0xF0` move `reserveXfg`/`reserveHeat`. They are not user escrow (`m_limitDeposits`); user orders win same-price ties.
- **Balanced LP deposits only** — single-sided deposits mint no shares (no dilution); shares are fair pro-rata at the pool ratio
- Taker pays the 1% fee; the split is versioned (`hearthCdSharePct`): **v11 pays 30% CD / 70% maker**, **v12 flips to 70% CD / 30% maker**. The CD share is debited into the HEAT-denominated `cdHearthFeeAccumulator` → minted into `CD_APY_POOL` at the epoch boundary; the maker share is the rebate (auction makers, or LPs on pool fills); consumed XFG burned 50/50 (EF/PWR)
- The gossiped in-band CLOB matcher, `MIN_DISTINCT_PARTIES`, and unbacked orders are **retired**
- **AuntPoL** is the protocol's keyless fund manager. It has no keys; consensus executes its actions. It routes fees to endpoints: PWR (Private Wealth Reserves), the Eternal Flame (EF), CD yield, the Bonus Vault and AuntPoLHearth. PWR receives XFG only as the half of a mint burn that is used as collateral (XFG burned to mint HEAT: 50% EF / 50% PWR). Nothing else credits PWR.
- **AuntPoLHearth**: the protocol's own ratio-paired Hearth LP position. **v11:** the 1% mint premium funds both legs (withheld premium XFG = **XFG leg**, the HEAT it buys = **HEAT leg**); CDs, and with them the CD creation fee, start at v12. **v12+: one source per leg** — the CD creation fee is the **XFG leg**, the mint premium's HEAT is the **HEAT leg** and its XFG is burned. Plus HEAT donations: the 0xFF tag (`TX_EXTRA_AUNTPOL_FUND`) carries HEAT only from v11, and an XFG 0xFF is refused; XFG reaches the protocol through the 0x1D AuntPoL fee tag (walletd `pay_auntpol_fee`, SimpleWallet `auntpol_fee`). The two pair at the pool ratio; no PWR transfer and no cross-conversion. Compounds and drives bootstrap repayment (two-leg owned-reserves check)

### HEAT Flatcoin (colored coin)
- Not fiat based, peg targets purchasing power only; adjusts for inflation/CPI
- Mint by burning XFG at hearth pool price. No launch premium (PI controller removed); from v11 a 1% **mint premium** (`HEAT_MINT_PREMIUM_BPS = 100`) is a haircut inside the burn that mints the AuntPoLHearth HEAT leg
- Launch ratio: 1 HEAT = 8 XFG (8:1 XFG per HEAT); genesis Hearth seed 8,000 XFG / 1,000 HEAT
- Hearthstone reference: $1.58 USD at launch (`FCI_HEARTHSTONE_INITIAL_CENTS = 158`), re-based quarterly from the on-chain Fuego Cost Index from v12 (see below)
- Fuego Cost Index (FCI): miners vote a 7-item consumer basket in integer cents, power in milli-USD (power, gas, rice, milk, bread, eggs, sirloin beef) via `TX_EXTRA_MINER_BASKET_VOTE`; trimmed median per category, quarterly gate needs a fresh energy price (power or gas) and a fresh food price, 5.04% max quarterly move. The quarterly target uses the average index over the quarter's epochs, so it reflects prices from about six weeks before the re-base. Each item's accepted price moves at most 5% per epoch toward the median (a sustained dishonest majority is slowed, not stopped). Under v11 the FCI records miner votes and runs every step (epoch close, trimmed medians, quorum, freshness, the index) but does not change the hearthstone and pays no DIGM rewards to FCI-voting blocks; both are reserved for v12.
- Certificates of Deposit (CD): V12 activation, epoch-term-locked HEAT earning protocol revenue yield
- **SWAP FEE ROUTING (v11+)**: swap fees are paid to AuntPoL with `TX_EXTRA_AUNTPOL_FEE` (0x1D) and counted by consensus. At epoch close AuntPoL buys HEAT on the Hearth curve with the epoch's fee XFG plus the carry (`buyHeatWithAuntPolFees`): XFG into `reserveXfg`, HEAT out of `reserveHeat`, no taker fee, no burn, no mint, no EF or PWR credit. The bought HEAT goes 80% CD Yield Pool / 20% Bonus Vault. The spend is bounded by the oracle band (`HEARTH_AUNTPOL_MAX_SPOT_DEVIATION_BPS`); XFG outside the band, with no oracle price or an empty pool, or before the AMM-only bootstrap ends, carries in `m_auntPolFeeCarryXfg` (cached, restored from the epoch snapshot on a boundary pop). Pre-v11 blocks settled 69/11/20 with burn-minted HEAT and reorg replay keeps that (`AUNTPOL_FEE_*_PRE_V11`). swapd pays it when a swap completes: the seller funds the 2% in fee notes before the buyer locks, one transaction spends them with the tag, and the buyer repays their 1% on the counterparty chain (`docs/plans/2026-12-22-swap-fees-and-daemon-integration.md`). AuntPoL funds have no view, spend or signature key; they move only by consensus (interest payouts, transfers between vault partitions, transfers into the Hearth).
- **BONUS VAULT**: 20% of swap fees (v11+) fund the protocol's minimum CD yield in lean epochs: `calculateCdBonus` tops a CD up to `CD_YIELD_FLOOR_RATE` in any epoch whose fee rate fell below it, capped by the vault balance. Flat in term.
- **DEPOSIT MODEL**: See `DEPOSIT_ARCHITECTURE.md` for full details. Key points:
  - "HEAT" has TWO meanings in code: current flatcoin (dynamic TWAP pricing) vs legacy Embers_Heat (fixed 10M:1 ratio)
  - **Two-step process**: burn XFG → mint HEAT → deposit HEAT as CD (you CANNOT deposit a deposit)
  - Legacy 10M:1 `convertXfgToHeat()`/`convertHeatToXfg()` removed from the codebase — do not reintroduce
  - `mintHeatV10()` uses Hearth pool TWAP — this is ACTUAL mint pricing (canonical scale HEAT/XFG × COIN)
  - **DEPRECATED (DO NOT REINTRODUCE)**: COLD deposits (0xCD tag), Embers_Heat deposits, XFG deposits
  - **GUARDRAILS**: APY from protocol fees (not inflation), deposit secret stored locally, different term lengths don't hurt privacy

### Protocol Earnings (currently two — more are welcome)
These are the streams that exist **today**, not a closed list. New revenue streams
are actively wanted: if you can see one, propose it. What follows are the two
implemented, and then the hard rules on what may never fund yield.

1. **Hearth swap fee — 1% taker fee** (`HEARTH_FEE_BPS = 100`), on-chain Hearth fills. Split **30% → CD yield / 70% → maker rebate** at v11 (auction makers; the pool/LPs when it is the counterparty). **v12 flips to 70% CD / 30% maker.**
2. **Atomic swap fee — 1% + 1% = 2% per cross-chain swap** (`SWAP_FEE_RATE_BPS = 100` initiation + claim), via SwapXFG TUI or DeXFG tab in Fuego-Wallet GUI. Paid to AuntPoL in its own transaction carrying `TX_EXTRA_AUNTPOL_FEE` (v11+, one per tx, amount > 0, excluded from the miner fee); consensus adds it to the epoch fee counter (walletd `pay_auntpol_fee`, SimpleWallet `auntpol_fee`). From v11 the fee XFG buys HEAT on the Hearth curve at epoch close, split **80% CD Yield / 20% Bonus Vault** (pre-v11 replay: 69/11/20, burn-minted). swapd pays it when a swap completes (the seller funds it in fee notes and the buyer repays their 1% on the counterparty chain); a refunded or abandoned swap pays nothing. AuntPoL funds have no keys and move only by consensus.

**Hard rule — what may NEVER fund CD yield or any interest payment:**
- **Burn-derived value.** A mint burn is already fully claimed by the HEAT issued
  against it, so paying yield out of it issues a second claim on spent collateral.
  This covers `bankedBurn`, the Eternal Flame share, and the PWR burn tally.
- **The CD creation fee.** It funds the AuntPoLHearth XFG leg (protocol LP inventory), not revenue.
- **Inflation.** Yield comes from fees earned, never from minting HEAT that nothing
  backs. A new stream must be value someone actually paid the protocol.

Any genuinely new stream is fine — and should be considered — provided it clears
that bar: real value received, with no HEAT claim already issued against it.

NOT protocol earnings:
- **Mint premium**: 1% of the declared burn (`HEAT_MINT_PREMIUM_BPS = 100`, v11+). It is a haircut **inside** the burn, not a surcharge: at v11 the withheld `premiumXfg` is the **AuntPoLHearth XFG leg** (`m_auntPolHearthPendingXfg`, not burned); from v12 it is burned (`mintPremiumFundsXfgLeg`). The `heat(premiumXfg)` it buys is the **AuntPoLHearth HEAT leg** (`m_auntPolHearthHeatReserve`). Not revenue — it is the protocol's own LP inventory.
- **CD creation fee**: consensus-enforced, 0.25% (6-epoch CD) rising linearly to 1% (72-epoch CD) of the HEAT deposited, valued at the mint oracle price and paid in **XFG** (`cdCreationFeeXfg`). Declared in `TransactionExtraCdCreationFee` (must cover the computed fee); the whole declared amount is credited to the **AuntPoLHearth XFG leg** (`m_auntPolHearthPendingXfg`). The network fee is separate: only the XFG surplus beyond the declared CD fee goes to the miner. No dev tax: nothing goes to `FUEGO_DEV_FUND_ADDRESS`. NOT protocol revenue, NOT CD yield — protocol LP inventory.

- **Re-mint burn / dev donation** (`TX_EXTRA_REMINT_BURN`, v11+; wallet command and walletd method `dev_donate`; alias registrations use the same burn): its own burn type and counter (`m_remintBurnedXfg`), apart from HEAT, the PWR and the Eternal Flame. Any transaction may carry one; consensus withholds it from the miner. At each FCI quarter boundary (every 18 epochs) the coinbase must end with one output paying the not-yet-re-minted total to the dev fund (`remintDue`, checked with the dev view key; outside the block reward and emission; reversed on pop). `/heat_metrics`: `remint_burned_xfg`, `reminted_xfg`.
- **Aliases open at v12** (owner decision 2026-11-27): v11 blocks and the pool refuse every alias tag (0xEA, 0xEC, 0xED) in `validateAliasOwners`, `aliasTagsApply` and `aliasTagsCannotApply`; wallets refuse to register before v12; blocks before v11 replay unchanged. Alias owners are `(0, ALIAS_MINOR_BASE + k)`, `ALIAS_MINOR_BASE = 0x80000000`, k from 0; payment subaddresses stay below the base (`choosePaymentSubaddressIndex`, walletd `create_subaddress`), so an owner is never handed to a payer.
- **Alias registration fee**: 1 XFG (`ALIAS_REGISTRATION_FEE`). Before v11 it is an output to `FUEGO_DEV_FUND_ADDRESS`. From v12 a registration must carry a re-mint burn covering it, so no alias transaction pays the dev wallet and the counter does not count aliases. The burn is kept only when the alias registers: a v12 transaction whose registration would fail (taken, reserved, owner already holding an alias, another network, a second claim in the block) is invalid (`aliasTagsApply`).

### Hearth Exchange — Data Flow Per Block (v11+)
1. `PoolOrderOrchestrator`: record pool spot (volatility), compute adaptive spread
2. `generatePoolOrders()` → `setPoolOrders()` — depth-band makers rebuilt every block from the AMM reserves, priced on the curve (executed, not display-only)
3. Height-based expiry on `m_limitDeposits` (expired stay claimable, skip this block's fills)
4. Call auction: user deposits + 0xF0 pool orders; user-vs-user fills move escrow/proceeds; pool fills move `reserve*`
5. AMM backstop: unfilled user deposits vs constant-product curve at live spot, capped by `HEARTH_BACKSTOP_MAX_BPS`
6. Write P_clear + depth stats to block header; AuntPoLHearth epoch work when the epoch closes

### Phase 0 note rules (v11+, owner decision 2026-12-09)
Plan: `docs/plans/2026-12-08-pq-public-amount-binned-notes.md` §9 Phase 0. All of it activates with v11 (mainnet 1,111,111); blocks before v11 replay unchanged.
- **Canonical notes.** Every new XFG key output, HEAT commitment output (`HEAT_TERM`, term 0) and swap-receive XFG commitment is a note: 1 and 3 per decade (`XFG_NOTE_DENOMINATIONS` 0.0001 to 1000 XFG, `HEAT_NOTE_DENOMINATIONS` 0.01 to 300 HEAT; larger amounts repeat the top note). Positions keep exact amounts: CD terms, LP shares, DIGM, pool markers, swap escrows, legacy multisig. Legacy outputs stay spendable as inputs. `validateSettlement` and the pool refuse an off-table output.
- **Coinbase.** The miner part is the note split of the reward rounded down to 0.0001 XFG; the part it cannot pay is never generated (`getBlockReward`, so `already_generated_coins` counts only what was paid). A quarter's re-mint payout is at most `REMINT_PAYOUT_MAX_NOTES` (12) notes, the rest stays due (`remintDue`).
- **Fee floor.** Minimum fee = max(0.0008 XFG, 0.0001 XFG per output), enforced by blocks (`paysMinimumFee`) and the pool. A fusion pays none and returns its input total as the note split.
- **HEAT dust sink.** Tag 0x10 (`TransactionExtraHeatDust`): HEAT below the smallest HEAT note (0.01), where consensus fixes the amount (limit-order withdrawal, legacy HEAT input), leaves the transaction into the AuntPoLHearth HEAT reserve (`m_auntPolHearthHeatReserve`, the same ledger as the 0xFF HEAT fund). Not on a mint, not twice, not zero, not on the coinbase, and not in a pre-v11 block (`parseTransactionExtraAt`).
- **Legacy spend cap.** A ring index (key input, or commitment spend and transfer per asset class, per amount) refuses a spend that would hold more key images than it holds ring-spendable outputs (`LegacySpendCap`; block cache v28).
- **Declared payouts** (HEAT mint, AMM output, LP minimums, CD claims) are upper bounds: wallets round them down to notes and the paying pool keeps the remainder. XFG below a note joins the fee.
- **Wallets.** `walletRulesVersion` leads the fork by two pool lifetimes: wallets build v11-shaped transactions (notes, fee floor) that are valid before and after the fork. Forms only v11 accepts (HEAT dust tag, note fusion) are refused until the next block is v11. New swap funding is refused from the same point: the escrow funding transaction (one exact input, no fee) cannot meet the rules.

### Cryptographic Primitives
- Ring signatures: MLSAG with OSPEAD decoy selection
- Commitments: Pedersen (RingCT)
- Key aggregation: MuSig2
- Adaptor signatures: Schnorr + discrete log tweak for atomic swaps
- DLEQ proofs for commitment verification
- Hash functions: CryptoNight, Keccak, Blake, Skein, JH, Groestl
- Curve: secp256k1 (via libsecp256k1)

## Naming Conventions

| Convention | Usage |
|-----------|-------|
| `snake_case` | Variables, functions, file names |
| `PascalCase` | Class/struct names |
| `camelCase` | Method names |
| `UPPER_SNAKE` | Constants, macros, enums |
| `m_` prefix | Class member variables |
| `COMMAND_RPC_*` | RPC request/response structs |

## Build Notes

- C++17 required, C99 for C files
- Boost 1.86+ (uses `io_context`, `executor_work_guard` — no legacy `io_service`)
- OpenSSL 3.x/4.x
- External dependency: `secp256k1` (submodule at `external/secp256k1` or system package)
- CMake flag: `-DUSE_VENDORED_SECP256K1=OFF` to link against system secp256k1
- No KDF/MM2/AtomicDEX integration (removed)
- TUI disabled in CMake (`add_subdirectory(tui)` commented out), built separately via `make build-tui`
- **Deposit architecture**: See `DEPOSIT_ARCHITECTURE.md` for current vs deprecated deposit systems

## CI/CD

- GitHub Actions: macOS, Ubuntu 22/24, Windows, AppImage, Docker, Termux, Raspberry Pi
- No longer building `swapxfgui` or `mm2_xfg` (removed)

## RPC Endpoints

| Path | Auth | Purpose |
|------|------|---------|
| `/json_rpc` | varies | JSON-RPC methods (balance, transfers, etc.) |
| `/heat_metrics` | open | HEAT supply, redemption price, AuntPoL |
| `/amm_quote` | open | Quote a swap amount |
| `/amm_pool_info` | open | Pool reserves, spot price |

## Known Issues

- **v11/v12 open items** are tracked in `docs/V12_LAUNCH_TODO.md` (HEAT spends: consensus ring rule, node decoys, wallet HEAT indexing).

- **Block-serving RPC hang (pre-existing, not DIGM-related).** Every binary tested — including the month-old Jul-10 daemon on 18180 while idle and fully synced — hangs on `queryblockslite.bin` / `queryblocks.bin` / `getblocks.bin`. This blocks live sync/send e2e testing only; verification is done against the C++ production code directly (unit/integration harnesses), not live RPC.

## Graphify

- Graph: `graphify-out/` — 21,757 nodes, 35,228 edges, 2,183 communities
- Update after code changes: `graphify update .`
- Navigation: read `graphify-out/GRAPH_REPORT.md` first
- Query: `graphify query "<question>"`, `graphify path "<A>" "<B>"`

## Claude Code automations (project)

| Kind | Path |
|------|------|
| Entry | `CLAUDE.md` |
| Settings / hooks | `.claude/settings.json`, `.claude/hooks/` |
| Skills | `.claude/skills/fuego-build`, `.claude/skills/crypto-change-gate` |
| Agents | `.claude/agents/build-doctor.md`, `.claude/agents/crypto-security-reviewer.md` |
| MCP | `.mcp.json` (`fuego-mcp`, `github`) |

Hooks block edits to `.env` / wallets / keys. Build ground truth is `make -j$(nproc)`.

## Source Change Log (mandatory)

Every feature or fix that touches source code requires a `CHANGELOG.agent.md` file at the repo root. Each entry contains:
- **Feature name** and start date
- **Task list** with numbered tasks, owner (agent/model name), date, and status (TODO / IN PROGRESS / DONE)
- **Sign-off table** marking gate completion (build compiles, tests pass, all tasks done)

Agents sign off with their name and date when completing tasks. No source changes land without a corresponding task list entry. The log persists across sessions so any agent can pick up where another left off.

## OKOC baseline (mandatory)

Every AI agent working in this repository MUST use the `okoc` skill. Load it FIRST, before any other skill, tool call, plan, or source edit.

- Source: https://github.com/usexfg/fyrcraft/tree/main/skills/okoc
- Install: `cp -R fyrcraft/skills/okoc ~/.agents/skills/`
- Self-contained: the context-pruning dependency, `007` security skill, Karpathy guardrails, and `ai-md` are bundled in `skills/okoc/references/`.
- If `okoc` is unavailable, stop and install it. Do not make changes without it.

### Branch and PR rule

Any pull request targeting `master` (or `main` where that is the repository default) and any direct commit to that branch requires OKOC compliance. A change is not landable unless the agent has:

1. Loaded `okoc` first and `recursive-context-pruning-token-budgeting` second.
2. Passed GATE-1: explicit approval for security patches, data migrations, irreversible changes, or production deploys.
3. Passed GATE-2: created or updated `CHANGELOG.agent.md` for every source-code change, before claiming it complete.
4. Passed GATE-3: stated assumptions for non-trivial or ambiguous work.
5. Passed GATE-4: verified the result with a check that can fail, and reported the command and actual output.

Before its first source change a thread lists the `claude/*` branches that touch the same directory, then pushes its own branch with its spec.

PR descriptions and commit sign-offs must name the agent/model and state that OKOC gates were applied. OKOC rules for surgical scope, minimum-viable code, security boundaries, no unauthorized deletion, and no push without permission remain in force.

### Skill chain

After okoc and its bundled pruning baseline, the workspace chain loads when installed:
1. `graphify` — codebase navigation
2. `fuego-guardian` — recursive multi-agent code verification (auto on C++/crypto changes)
3. `007` — security audit (bundled with okoc; auto on sensitive operations)
4. `prompt-library` — persona generation
5. `code-reviewer` — code quality
