# v11 release charter

Every agent reads this file before any other plan, spec or code. If a spec, prompt or comment disagrees with it, this file wins until the owner changes it. Only the owner changes the sections marked **Owner**.

## 1. Mission (Owner)

Mainnet runs 1.10.11 at block version 10. At height **1,111,111** it switches to v11, Heatwave. Two deliverables, in this order:

1. **1.10.13:** keep mainnet safe until the fork.
2. **1.11.00:** ship early enough that every node and pool upgrades before 1,111,111.
   - Below the fork it judges every block exactly as 1.10.13 does.
   - From the fork it enforces the v11 rules in section 3.

v12 (height 2,000,000) is out of scope here, except that nothing in 1.11.00 may make v12 harder to ship.

## 2. Deadline (Owner)

- Block target: 480 s.
- Days to the fork: `(1,111,111 - current height) * 480 / 86400`.
- Release deadline: the fork minus the **upgrade window**. Proposed: 30 days, for exchanges, pools and mining software.
- Height 1,034,320 on 2026-12-16 (owner). 76,791 blocks to go, about 427 days at target: the fork lands near **2028-02-15**.
- Release deadline with a 30-day window: **2028-01-16**. Real block times drift, so recompute monthly.
- The deadline leaves room to do this properly. It is no reason to widen scope.

## 3. Frozen scope

Anything not listed here needs an owner decision recorded in section 9 before any work starts.

### 1.10.13 (`release/1.10.x`, PR #90)
- `-fno-strict-aliasing`: GCC -O3 miscompiled jh.c and rejected valid blocks.
- Removal of the unauthenticated `/addswapfee` route, which could fork nodes.
- `blockhashing_blob` in `getblocktemplate`, and the network summary RPC.
- Windows build: the portable 128-bit integer, plus the SwapDaemon socket ports.
- Bounded allocation in deserialization (thread D).
- Nesting limit in the portable-storage parser (thread D follow-up): a pre-handshake stack overflow crashed nodes.
- Refusal of half-built Heatwave transactions below v11, and the first-transaction balance check (thread H). This is a soft fork.
- Nothing else. A finding in older code goes to 1.10.14 or 1.11.00 under section 6.

### 1.11.00 (integration branch `claude/v11-pq-package`)
- HEAT mint and burn, Hearth call auction plus AMM, pool depth band, limit orders.
- AuntPoL, the keyless LP manager, held as one record:
  - `hearthPendingXfg`: the XFG leg waiting to be paired. At v11 it is credited by the withheld mint premium.
  - `hearthHeatReserve`: the HEAT leg waiting to be paired. At v11 it is credited by the premium HEAT and by 0xFF donations.
  - `lpShares` (now `m_protocolLpShares`): AuntPoL's share of the Hearth pool. This is its actual liquidity position.
  - `lpXfgContributed` (now `m_auntPolHearthReserve`): the lifetime XFG paired into the pool. It is reporting only.
  - `feeCarryXfg`: 0x1D fee XFG not yet spent on HEAT at an epoch close.
  - Delete the counters nothing ever credits: `m_auntPolBalance`, `m_auntPolSwapFeeXfg`, `m_auntPolHearthYield`, `m_auntPolHearthXfgReserve` and `m_totalAuntPolAccrued`. Also delete the uncalled `withdrawAuntPolHearth`.
  - Bump the cache archive version.
  - `/heat_metrics` reports the record and the pool share in place of `auntpol_balance`, which always read 0.
  - "Treasury" is removed everywhere. Tag 0x1D carries the AuntPoL fee, and 0xFF carries HEAT only.
- Swap fee routing at 80% CD yield and 20% bonus vault. There are no CDs at v11, so the pools only accrue.
- FCI records miner votes and runs every step, but does not move the hearthstone.
- Re-mint burn (0x1D-style withholding, paid to the dev fund each quarter).
- Phase 0 post-quantum prep at v11:
  - public-amount binned notes;
  - canonical coinbase;
  - HEAT dust sink into AuntPoL;
  - per-output fee floor;
  - legacy spend cap.
- No new multisig outputs from v11. Hidden amounts, BP+ and the unified types are removed.
- Atomic swaps through the **option A escrow**: wallet-funded, split into notes, each note on its own jointly derived key, with the fee paid through 0x1D. The pre-v11 escrow design is retired at v11.
- The T8 26-word seed, opt-in.
- A v10 parity gate. Section 4, invariant 1.

## 4. Invariants (guardrails)

A change that breaks one of these does not merge, whatever else it fixes.

1. **v10 parity.** A block below v11 is valid on this branch exactly when it is valid on 1.10.13 (tag b8e8400a). This covers parsing, validation, fees and state. Enforced by a differential test in CI.
2. **Supply conservation.** Every unit minted, burned or withheld is accounted for. Burn-derived value never funds yield.
3. **Push/pop symmetry.** Popping a block restores every counter and index exactly. Any change to persisted state bumps the block cache archive version.
4. **No protocol keys.** No output is spendable by a key derived from public data. Protocol funds are counters that consensus withholds, never wallet outputs.
5. **Unique key images.** Every note a transaction creates has its own one-time key.
6. **Bounded input.** Nothing reachable from P2P or RPC allocates memory in proportion to a size the input declares. Allocation must follow the bytes actually received.
7. **Named gates.** Every version gate uses a named constant, never a literal version number. Pool, template and block validation call the same rule function with the version of the block being judged.
8. **Fail closed.** On any doubt a node refuses, a wallet locks and a swap takes the refund path.

## 5. Branch model

- `release/1.10.x`: mainnet fixes only. Merged forward into the integration branch, never back.
- `claude/v11-pq-package`: the **only** integration branch for 1.11.00. Thread branches start from it and merge back into it.
- `claude/epic-knuth-uki43q`: merges into the integration branch once, after its open threads (P2, D) land. Then it freezes.
- `master`: receives 1.11.00 when it is released, on the owner's word.
- No feature work on any other branch.

## 6. Finding triage

| Finding | Action |
|---|---|
| Breaks an invariant in section 4 | Blocks the release it is found in |
| In code changed for this release | Blocks the release |
| In older code, HIGH or CRITICAL | Gets its own line in section 8 with a target release; does not block unless the owner says so |
| In older code, MEDIUM or lower | Goes in the backlog in section 8 |

A finding is real only with a falsifier: the observation that would show it is wrong, and where possible a probe that was run.

## 7. Definition of done

A task is done when all of these hold:
- Required CI jobs are green: Ubuntu 22, Ubuntu 24, Windows and sanitizers. macOS is waived while its billing is unresolved.
- Every fix has a test that fails without it. A mutation check proves this: revert the fix, see the test fail, restore it.
- A CHANGELOG.agent.md row is signed. The commit message ends "OKOC gates applied." with no co-author or session lines.
- Consensus, currency, crypto and swap changes have an adversarial fuego-guardian pass on Opus, with its findings fixed, before any push.

A release is done when its scope is complete and:
- the release test passes on a mainnet data dir (1.10.x) or on a v11 testnet (1.11.00);
- every node type syncs from scratch;
- a reorg across the fork height replays cleanly.

## 8. Open findings and backlog

| Item | Severity | Introduced | Target |
|---|---|---|---|
| Deserialization allocates by declared size, from P2P (thread D) | HIGH | before 1.10.11 | 1.10.13 |
| v10 legacy bond (0xCB/0xCC/0xCE) validity differs from 1.10.13 (thread P2) | CRITICAL for 1.11.00 | master | 1.11.00 |
| Escrow variants and the v10 AMM/LP checks: parity not yet proven (thread P2) | open | master | 1.11.00 |
| F7: a peer-announced block version is trusted before PoW (pool only) | MEDIUM | PR #88 fix | 1.11.00 |
| Pre-v11 escrow treasury fee notes are publicly spendable (swap set 3c0720aa held) | HIGH | design | fixed by option A and 0x1D |
| `/addswapfee` still on the master line | HIGH | old | 1.11.00 (0x1D replaces it) |
| Pool does not index escrow key images; XMR flow loses protocolFee; Alice watches the prefix hash as txid | MEDIUM | old | option A rewrite |
| Template fee walk | fixed (F8) | old | done |
| `FixedPoint64::ONE` is undefined behaviour (consensus never uses it) | LOW | old | backlog |

## 9. Owner decisions

Recorded decisions:
- v11 at 1,111,111; Phase 0 moves to v11; one v11 package.
- Option A swap escrow in 1.11.00; swaps are live at v11.
- AuntPoL is keyless; "treasury" is removed everywhere; PWR is credited only by the collateral half of the mint burn.
- 0xFF carries HEAT only from v11.
- v10 mainnet has had, and should have, no HEAT, Hearth, LP, CD, alias or swap transactions.
- The out-of-memory fix (thread D) ships in 1.10.13 (2026-12-16).
- 1.10.13 and 1.11.00 both refuse half-built Heatwave transactions below v11 (2026-12-16). Invariant 1 means the same refusal set on both sides. The owner runs fuego-chainscan on mainnet to confirm that none exist.
- Mainnet never used 0x08 or any burns (2026-12-16). Burn tags 0x08/0x18, HEAT_TERM multisig outputs and CommitmentTransfer inputs are refused below v11. The full list is in `docs/plans/v10-refusal-set.md`.

Open:
- The upgrade window (section 2; 30 days proposed).
- Commit author identity.
- macOS CI billing.
- The three remaining v10 differences from the earlier review.

## 10. Rules for agents

- Load okoc first. Read this charter, then the thread spec, then your checkpoint file.
- Work only in your own worktree and branch. Commit after every task, and update your checkpoint file after every step.
- Never push consensus, currency, crypto or swap code. The orchestrator pushes after the guardian pass.
- Stop and report, without deciding, when:
  - a change touches fees, emission or fork heights, or moves a gate;
  - a change would break a section 4 invariant;
  - a change falls outside the files your spec names;
  - you find something outside section 3. Add it to section 8 in your report.
- Answer in under 300 words: commits, tests before and after, mutation results, open items.
