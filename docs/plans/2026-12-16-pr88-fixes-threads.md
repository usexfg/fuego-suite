# PR #88 review fixes: thread specs

Base: `claude/epic-knuth-uki43q` at 5d970017. Orchestrator merges thread branches onto the base after its own adversarial fuego-guardian pass.

## Rules for every thread
- Load okoc first. Read this file and your checkpoint file before touching code.
- Work only in your assigned worktree. Build dir `./build` (Ninja, Release, `BUILD_TESTS=ON`, `USE_VENDORED_SECP256K1=OFF`).
- Commit locally after each task, with the message ending `OKOC gates applied.` and no co-author lines. **Do not push.** These tasks touch consensus or currency: nothing goes to GitHub before the orchestrator's guardian pass.
- After each step, update your checkpoint file: done, in progress, exact next command. A cut-off thread resumes from it.
- Every task needs a test that fails on the bug. Mutation check: revert the fix, show the test fails, restore it, show it passes. Record both outputs in the checkpoint.
- Run a self-check against the fuego-guardian checklist for the touched domain, without spawning agents. This does not replace the orchestrator's pass.
- Add a CHANGELOG.agent.md row per task.
- Stop and report instead of deciding if a task needs an owner decision listed below, or a change outside the named files.
- Final answer under 300 words: commits, test counts before and after, mutation results, open items.

## Thread C: consensus (F3, F7, F8)
Worktree `/home/user/fuego-pr88-consensus` (detached at 5d970017; create branch `claude/pr88-consensus-fixes`). Checkpoint: `/tmp/claude-0/s/837618810137/scratchpad/pr88/consensus-fix-progress.md`. Evidence: `.../pr88/consensus-verify.md`, probe `.../pr88/consensus/probe.cpp`.

1. **F3: spend cap counts outputs a ring can no longer spend.** `outputsCountAsRingSpendable` (Blockchain.cpp ~3094) counts pre-v11 HEAT_TERM burns, pre-v11 DIGM and pre-v11 coinbase commitments that `isUnspendableAfterHeatwave` refuses. A pre-v11 key image may already have consumed a burn, so a plain exclusion would subtract twice.
   - Fix: per commitment index, eligible = live + min(retired, spentBeforeActivation). `LegacySpendCap` gains retired counts and a count of spends before activation, symmetric in push and pop. Add `LEGACY_SPEND_CAP_MAJOR_VERSION` in CryptoNoteConfig.h, replacing the literal v12 in `checkLegacySpendCap`. Bump the block cache archive version by one.
   - Check: a test with 2 pre-v11 burns and 1 v12 burn gives eligible 1 when nothing was spent before activation, and 2 when one pre-v11 spend exists. Pop restores the counters exactly. Update `testLegacySpendCapCountsOnlyRingSpendableCommitments` to the new semantics, and say so in the commit.
2. **F7: the pool judges a received block's transactions by the local next-block version.** `TransactionPool.cpp` ~246 (`judgedByItsBlock`) uses `nextBlockMajorVersion()`. A valid block carrying v12-only dust is refused, and the peer is dropped.
   - Fix: pass the containing block's major version through `ICore::handle_incoming_tx`, `handleIncomingTransaction`, `check_tx_semantic`/`add_new_tx` and the pool `add_tx`. For a `keptByBlock` transaction, judge with that version.
   - Check: the probe case (dust tx, block at the v12 height, local next v11) gives added=1. Update `TransactionsOfAReceivedBlockFaceTheNextBlockRulesBeforeV12` to the corrected behavior. Cover the alias-tag case too: Core.cpp ~427, same class of bug.
3. **F8: the template uses the cached fee and walks the lowest fee first.** The block size limit uses the cached fee (0 for a deferred settlement). The template walks `m_fee_index.rbegin()`, which is lowest fee per byte first because the comparator sorts highest first.
   - Fix: collect candidates with their recomputed fee and sort by highest fee per byte, sharing the tie-break with `TransactionPriorityComparator`. Use the recomputed fee for the size limit.
   - Check: two settled transactions, rich then poor: rich is picked first. A deferred rich transaction of 4081 B against a median of 4080 is admitted when its real fee covers it. A mutation restoring `rbegin` fails the test.
4. Full `core_tests` plus `ctest`; counts compared with baseline (core_tests 5453/5453, pool_next_block_rules 5/5).

## Thread W: wallet (F9-gap, F10)
Worktree `/home/user/fuego-pr88-wallet` (detached at 5d970017, with uncommitted edits from a cut-off thread; create branch `claude/pr88-wallet-fixes`). Checkpoint: `.../pr88/wallet-fix-progress.md`. Evidence: `.../pr88/wallet-verify.md`, probe `.../pr88/wallet/probe.cpp`.

1. **F10: note splits are unbounded.** `WalletOutputs.cpp` can produce up to 100,021 outputs, beyond the cap.
   - Fix (already edited, unverified): `greedyNoteCount`/`splitIsBounded` refuse any split whose output count exceeds the cap, before building.
   - Check: the probe amounts (heat v12 100000·3e9 + 2999900000; xfg v12 K·1e10 + 9999999999; heat v11 bill K·5e9 + 4999999999) are refused cleanly with no throw. Amounts at the cap succeed.
2. **F9-gap: the pending balance leaves out the fee.** HeatMint (WalletTransactionSender.cpp ~1629/1653), AmmSwap with XFG in (~2423/2447) and limit cancel (~2634, literal 0) pass `updateTransaction` an amount without the wallet-funded fee.
   - Fix: include the fee for those three only. **Do not change HeatSell or LpRemove**: they have no wallet XFG inputs, and adding the fee would underflow `calculatePendingBalance` (WalletLegacy.cpp ~1791).
   - Check: `tests/UnitTests/WalletPendingBalanceTest.cpp` (started) asserts the pending decrease equals inputs spent for each of the three, and that HeatSell and LpRemove stay unchanged. Register it in tests/CMakeLists.txt.
3. Baseline counts: wallet_outputs_tests 15, wallet_operations_tests 9, wallet_input_reservation_tests 15, core_tests 5453/5453. Report after counts.

## Running on Opus (started before this spec)
- Thread P, parity: v10 extra-parse parity with 1.10.13 (CRITICAL). Worktree `/home/user/fuego-pr88-parity`.
- Thread S, swap: F1, F2, F4, F5, F6. Worktree `/home/user/fuego-pr88-swap`.

## Owner decisions threads must not make
- Any change to fee splits, emission, or fork heights.
- Moving a gate between v11 and v12. The v11 branch re-maps the gates when it merges this work.
- Deleting tests other than replacing an assertion that pins the old buggy behavior.
