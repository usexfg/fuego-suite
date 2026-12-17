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
- Taker pays the 1% fee; the split is versioned (`hearthCdSharePct`): **v11 pays 30% CD / 70% maker**, **v12 flips to 70% CD / 30% maker**. The CD share is debited into the HEAT-denominated `cdHearthFeeAccumulator` → minted into `CD_APY_POOL` at the epoch boundary; the maker share is the rebate (auction makers, or LPs on pool fills); consumed XFG burned 50/50 (EF/SWF)
- The gossiped in-band CLOB matcher, `MIN_DISTINCT_PARTIES`, and unbacked orders are **retired**
- **Treasury LP Manager (AuntPoL)**: the protocol's own ratio-paired LP position. **v11:** the 1% mint premium funds both legs (withheld premium XFG = **XFG leg**, the HEAT it buys = **HEAT leg**); CDs, and with them the CD creation fee, start at v12. **v12+: one source per leg** — the CD creation fee is the **XFG leg**, the mint premium's HEAT is the **HEAT leg** and its XFG is burned. Plus HEAT donations. The two pair at the pool ratio; no SWF transfer and no cross-conversion. Compounds and drives bootstrap repayment (two-leg owned-reserves check)

### HEAT Flatcoin (colored coin)
- Not fiat based, peg targets purchasing power only; adjusts for inflation/CPI
- Mint by burning XFG at hearth pool price. No launch premium (PI controller removed); from v11 a 1% **mint premium** (`HEAT_MINT_PREMIUM_BPS = 100`) is a haircut inside the burn that mints the AuntPoL HEAT leg
- Launch ratio: 1 HEAT = 8 XFG (8:1 XFG per HEAT); genesis Hearth seed 8,000 XFG / 1,000 HEAT
- Hearthstone reference: $1.58 USD at launch (`FCI_HEARTHSTONE_INITIAL_CENTS = 158`), re-based quarterly from the on-chain Fuego Cost Index from v12 (see below)
- Fuego Cost Index (FCI): miners vote a 6-item consumer basket in integer cents (power, gas, rice, milk, bread, eggs) via `TX_EXTRA_MINER_BASKET_VOTE`; trimmed median per category, 3-of-6 fresh-quorum gate per quarter, 5.04% max quarterly move. Under v11 the FCI records miner votes and runs every step (epoch close, trimmed medians, quorum, freshness, the index) but does not change the hearthstone and pays no DIGM rewards to FCI-voting blocks; both are reserved for v12.
- Certificates of Deposit (CD): V12 activation, epoch-term-locked HEAT earning protocol revenue yield
- **SWAP FEE ROUTING (v11+)**: 80% CD Yield Pool / 20% Bonus Vault / 0% Treasury. Pre-v11 blocks settled 69/11/20 and reorg replay keeps that split (`SWAP_FEE_*_PRE_V11`).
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
2. **Atomic swap fee — 1% + 1% = 2% per cross-chain swap** (`SWAP_FEE_RATE_BPS = 100` initiation + claim), via SwapXFG TUI or DeXFG tab in Fuego-Wallet GUI. Split **80% CD Yield / 20% Bonus Vault** at v11+ (pre-v11 replay: 69/11/20, treasury leg now 0).

**Hard rule — what may NEVER fund CD yield or any interest payment:**
- **Burn-derived value.** A mint burn is already fully claimed by the HEAT issued
  against it, so paying yield out of it issues a second claim on spent collateral.
  This covers `bankedBurn`, the Eternal Flame share, and the SWF burn tally.
- **The CD creation fee.** It funds the AuntPoL XFG leg (protocol LP inventory), not revenue.
- **Inflation.** Yield comes from fees earned, never from minting HEAT that nothing
  backs. A new stream must be value someone actually paid the protocol.

Any genuinely new stream is fine — and should be considered — provided it clears
that bar: real value received, with no HEAT claim already issued against it.

NOT protocol earnings:
- **Mint premium**: 1% of the declared burn (`HEAT_MINT_PREMIUM_BPS = 100`, v11+). It is a haircut **inside** the burn, not a surcharge: at v11 the withheld `premiumXfg` is the **AuntPoL XFG leg** (`m_treasuryLpPendingXfg`, not burned); from v12 it is burned (`mintPremiumFundsXfgLeg`). The `heat(premiumXfg)` it buys is the **AuntPoL HEAT leg** (`m_treasuryHeatReserve`). Not revenue — it is the protocol's own LP inventory.
- **CD creation fee**: consensus-enforced, 0.25% (6-epoch CD) rising linearly to 1% (72-epoch CD) of the HEAT deposited, valued at the mint oracle price and paid in **XFG** (`cdCreationFeeXfg`). Declared in `TransactionExtraCdCreationFee` (must cover the computed fee); the whole declared amount is credited to the **AuntPoL XFG leg** (`m_treasuryLpPendingXfg`). The network fee is separate: only the XFG surplus beyond the declared CD fee goes to the miner. No dev tax: nothing goes to `FUEGO_DEV_FUND_ADDRESS`. NOT protocol revenue, NOT CD yield — protocol LP inventory.

- **Re-mint burn / dev donation** (`TX_EXTRA_REMINT_BURN`, v11+; wallet command and walletd method `dev_donate`; alias registrations use the same burn): its own burn type and counter (`m_remintBurnedXfg`), apart from HEAT, the SWF and the Eternal Flame. Any transaction may carry one; consensus withholds it from the miner. At each FCI quarter boundary (every 18 epochs) the coinbase must end with one output paying the not-yet-re-minted total to the dev fund (`remintDue`, checked with the dev view key; outside the block reward and emission; reversed on pop). `/heat_metrics`: `remint_burned_xfg`, `reminted_xfg`.
- **Aliases open at v12** (owner decision 2026-11-27): v11 blocks and the pool refuse every alias tag (0xEA, 0xEC, 0xED) in `validateAliasOwners`, `aliasTagsApply` and `aliasTagsCannotApply`; wallets refuse to register before v12; blocks before v11 replay unchanged. Alias owners are `(0, ALIAS_MINOR_BASE + k)`, `ALIAS_MINOR_BASE = 0x80000000`, k from 0; payment subaddresses stay below the base (`choosePaymentSubaddressIndex`, walletd `create_subaddress`), so an owner is never handed to a payer.
- **Alias registration fee**: 1 XFG (`ALIAS_REGISTRATION_FEE`). Before v11 it is an output to `FUEGO_DEV_FUND_ADDRESS`. From v12 a registration must carry a re-mint burn covering it, so no alias transaction pays the dev wallet and the counter does not count aliases. The burn is kept only when the alias registers: a v12 transaction whose registration would fail (taken, reserved, owner already holding an alias, another network, a second claim in the block) is invalid (`aliasTagsApply`).

### Hearth Exchange — Data Flow Per Block (v11+)
1. `PoolOrderOrchestrator`: record pool spot (volatility), compute adaptive spread
2. `generatePoolOrders()` → `setPoolOrders()` — depth-band makers rebuilt every block from the AMM reserves, priced on the curve (executed, not display-only)
3. Height-based expiry on `m_limitDeposits` (expired stay claimable, skip this block's fills)
4. Call auction: user deposits + 0xF0 pool orders; user-vs-user fills move escrow/proceeds; pool fills move `reserve*`
5. AMM backstop: unfilled user deposits vs constant-product curve at live spot, capped by `HEARTH_BACKSTOP_MAX_BPS`
6. Write P_clear + depth stats to block header; Treasury LP Manager epoch work when the epoch closes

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
| `/heat_metrics` | open | HEAT supply, redemption price, treasury |
| `/amm_quote` | open | Quote a swap amount |
| `/amm_pool_info` | open | Pool reserves, spot price |
| `/addswapfee` | restricted | Fee configuration |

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

- Source: [`usexfg/fyrcraft`](https://github.com/usexfg/fyrcraft), path `skills/okoc` — published 2026-12-06 (commit `2095959`)
- Install: see the commands under "Skill chain" below.
- Self-contained: the context-pruning dependency, `007` security skill, Karpathy guardrails, and `ai-md` are bundled in `skills/okoc/references/`.
- If `okoc` is unavailable, stop and install it. Do not make changes without it.

Other [`usexfg/fyrcraft`](https://github.com/usexfg/fyrcraft) skills become mandatory when their trigger applies — `fuego-build` (build ground truth), `fuego-guardian` (C++/crypto verification), `fuego-crypto`, `fuego-heat-and-hearth`, `fuego-tx`, `fuego-swaps`, `fuego-wallet`.

### Branch and PR rule

Any pull request targeting `master` (or `main` where that is the repository default) and any direct commit to that branch requires OKOC compliance. A change is not landable unless the agent has:

1. Loaded `okoc` first and `recursive-context-pruning-token-budgeting` second.
2. Passed GATE-1: explicit approval for security patches, data migrations, irreversible changes, or production deploys.
3. Passed GATE-2: created or updated `CHANGELOG.agent.md` for every source-code change, before claiming it complete.
4. Passed GATE-3: stated assumptions for non-trivial or ambiguous work.
5. Passed GATE-4: verified the result with a check that can fail, and reported the command and actual output.

PR descriptions and commit sign-offs must name the agent/model and state that OKOC gates were applied. OKOC rules for surgical scope, minimum-viable code, security boundaries, no unauthorized deletion, and no push without permission remain in force.

### Skill chain

Check what is installed before you start. This only reports; it never fails:

```sh
SKILLS="${AGENT_SKILLS_DIR:-$HOME/.agents/skills}"
for s in okoc fuego-guardian graphify prompt-library code-reviewer; do
  [ -f "$SKILLS/$s/SKILL.md" ] && echo "OK       $s" || echo "MISSING  $s"
done
```

Install the mandatory baseline. `okoc` is the only skill that gates work; `fuego-guardian` is required once the change touches C++ or crypto:

```sh
git clone --depth 1 https://github.com/usexfg/fyrcraft.git
cp -R fyrcraft/skills/okoc "$SKILLS/"             # required; includes 007, context pruning, ai-md
cp -R fyrcraft/skills/fuego-guardian "$SKILLS/"   # required on C++/crypto changes
```

**Chain availability** — verified against `usexfg/fyrcraft` @ `52ebd87` on 2026-12-06:

| Chain skill | Status | Source |
|---|---|---|
| `okoc` | **published — required** | `skills/okoc` (bundles `007`, context pruning, Karpathy, `ai-md`) |
| `fuego-guardian` | **published — required on C++/crypto** | `skills/fuego-guardian` |
| `007` | **satisfied by `okoc`** | bundled at `skills/okoc/references/007/`; not a separate install |
| `graphify` | **not published** | not in fyrcraft. External CLI; `graphify-out/` is gitignored (`.gitignore:39`) and absent in a fresh clone |
| `prompt-library` | **not published** | no known source |
| `code-reviewer` | **not published** | no known source |

The three not-published skills are **advisory only**. A preflight `MISSING` for one of them is expected: do not stall, do not invent a path, do not substitute another skill for `okoc`, and do not claim to have used a skill you do not have. Record any gate you had to skip in `CHANGELOG.agent.md`.

After `okoc` and its bundled pruning baseline, load the installed chain in this order:
1. `okoc` — behavioral baseline (**required**; bundles `007`) — `skills/okoc`
2. `graphify` — codebase navigation (not published; use `graphify-out/GRAPH_REPORT.md` only if you generated it locally)
3. `fuego-guardian` — recursive multi-agent code verification (auto on C++/crypto changes) — `skills/fuego-guardian`
4. `007` — security audit (auto on sensitive operations) — ships inside `okoc`, nothing to install
5. `prompt-library` — persona generation (not published)
6. `code-reviewer` — code quality (not published)
