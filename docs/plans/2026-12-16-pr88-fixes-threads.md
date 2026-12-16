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

## Thread P2: v10 validity parity beyond the parse table (CRITICAL)
Worktree `/home/user/fuego-pr88-parity` (detached at dc1461f5; create branch `claude/pr88-parity-fixes`). Checkpoint: `/tmp/claude-0/s/837618810137/scratchpad/pr88/parity2-progress.md`. Evidence: `.../pr88/parity-audit.md`, `.../pr88/parity-fix-progress.md`. Reference: tag 1.10.13 (b8e8400a).

A block below v11 must be valid on this branch exactly when it is valid on 1.10.13. If this branch accepts more, a miner on it can produce a block that 1.10.13 rejects. If it accepts less, the reverse. Either one splits the chain while mainnet is still at v10.

1. **Legacy bonds (0xCB, 0xCC, 0xCE).** Before v11, 1.10.13 refuses a transaction carrying 0xCC unless it has a matching legacy bond input. A valid claim changes the fee and is capped by the legacy bond yield pool. 0xCB registers bonds and 0xCE registers cold migrations in `pushTransaction`. Port that validation and state exactly, gated to blocks before v11, with symmetric pop. If the port needs new persisted state, bump the block cache archive version.
   - Check: a differential test against 1.10.13 behaviour covering a claim with no bond, a valid claim (fee and cap), a claim over the cap, registration followed by claim, and pop.
2. **Swap escrow input/output variants.** These deserialize at every version. Find out whether anything refuses them before v11. 1.10.13 cannot deserialize them, so a v10 transaction carrying one must be invalid here as well.
   - Check: a test that a v10 block carrying one is refused.
3. **v10 AMM/LP checks in `pushBlock`.** Compare their validity outcomes against 1.10.13, not just their parsing. Fix any accept or refuse difference.
4. **FCI 0x38 votes from v10 coinbases.** Confirm they cannot change validity or state that consensus reads before v12. Report; change nothing unless validity differs.
5. Full `core_tests`, ctest and `extra_parse_parity_tests`. Run a mutation on every fix.

Stop and report if exact parity is impossible without changing a fee split, emission, or a v11+ rule.

## Thread D: bounded allocation in deserialization (HIGH, mainnet 1.10.x)
Worktree `/home/user/fuego-alloc`, branch `claude/release-1.10.13-alloc-bound`, base 21073147 (PR #90 head). Checkpoint: `/tmp/claude-0/s/837618810137/scratchpad/alloc-progress.md`. Evidence: guardian probe in `/tmp/claude-0/s/837618810137/scratchpad/guardian/pr88c/` (a 6-byte extra declaring 3 GiB pushed RSS to 3075 MB).

Each deserializer allocates whatever size or count the input declares before it reads the bytes. Any peer can make a node allocate up to 10 GB with a few bytes. Sites:
- `BinaryInputStreamSerializer::operator()(std::string&)` (string and blob)
- `KVBinaryInputStreamSerializer.cpp` `readString` (portable storage, reachable from any P2P connection before a handshake)
- `SerializationOverloads.h` container `value.resize(size)` after `beginArray`, and map `reserve(size)`
- `CryptoNoteSerialization.cpp` resizes from declared counts: vector ~195, `tx.signatures` ~271, `baseTransactionBranch` ~475, `blockchainBranch` ~500
- any other resize or reserve from an untrusted count that a grep of `src/Serialization`, `src/CryptoNoteCore/*Serialization*` and the levin and portable-storage readers finds

**Rule: consensus-neutral.** For every input, the result must be identical before and after the fix: success or failure, the bytes produced, and the exception path. Only peak memory may change. Do not add new size limits that refuse an input which used to parse.
- Strings and blobs: read in bounded chunks (64 KiB), growing the buffer only as bytes arrive.
- Containers: grow element by element, or reserve at most min(declared, a bound), instead of resizing to the declared count.

Tasks:
1. Fix every site. Check: a test per site with a tiny input declaring a huge size. It must fail the same way as before, with peak RSS (`getrusage` maxrss delta) under 64 MiB. Mutation: restore the old resize and the test fails.
2. Differential: run the old and new deserializers over the hash-vector blocks, the core_tests generated chain, and 1,000,000 seeded random and mutated tx/block/portable-storage blobs. Outcome and bytes must be identical.
3. Full ctest with `hash_vectors` and `int128_differential`.

Commit locally only. Nothing is pushed until the orchestrator's guardian pass. Stop and report if any site cannot be made consensus-neutral.

## Thread H: refuse half-built Heatwave transactions at v10 (owner decision 2026-12-16)
Owner decision: 1.10.13 and 1.11.00 both refuse, below v11, every transaction type 1.10.x shipped for Heatwave before its rules were finished. Parity then means both sides refuse the same set, not that 1.11.00 copies 1.10.13's half-built rules. This replaces the P2 claim-gate port (d720cda5, held).

Part 1, release line. Worktree `/home/user/fuego-v10refuse`, branch `claude/release-1.10.13-v10-refusal`, base 21073147. Checkpoint `/tmp/claude-0/s/837618810137/scratchpad/v10refuse-progress.md`.
1. **Inventory.** From the 1.10.13 code, list every tx extra tag, input type and output type whose handling at v10 creates or moves Heatwave state:
   - HEAT and DIGM mint;
   - Hearth LP and AMM;
   - limit orders (deposit, cancel 0x0F, withdraw 0xFE);
   - legacy bonds 0xCB/0xCC;
   - cold 0xCE;
   - aliases 0xEA/0xEC/0xED;
   - swap escrow;
   - treasury and AuntPoL tags;
   - anything else.

   Write the list to `docs/plans/v10-refusal-set.md`, one line per item with the 1.10.13 file:line that handles it.
   - Classify each item as **Heatwave** (refuse) or **legacy CryptoNote** (keep). Legacy deposits and multisig withdrawals that mainnet has used are legacy.
   - **Stop and report any item you cannot classify with certainty.** Do not decide it.
2. **One predicate.** `heatwaveTransactionRefusedBeforeV11(const Transaction&)` in a single new file with no dependencies beyond tx extra parsing, so the master line and fuego-chainscan can carry an identical copy. Apply it in block validation and in the pool for blocks below v11. A refused transaction makes its block invalid.
3. **Close the first-transaction balance hole:** 1.10.13 skips the per-asset balance check for the first transaction of a v10 block (`i>0`). Find it, check every transaction, and test that an inflating first transaction is refused.
4. Tests:
   - each refused item, built as a real v10 transaction, is refused in a block and in the pool;
   - a legacy transfer, deposit and withdrawal still pass;
   - hash_vectors and the full ctest pass.
   - Mutation: drop one item from the predicate and its test fails.

Part 2, master line, after Part 1 is reviewed. Base `claude/epic-knuth-uki43q`, branch `claude/v10-refusal-master`.
5. Copy the predicate file byte-identical. Apply it below v11 in place of the P2 legacy-bond port.
6. Add a `refused-before-v11` finding to fuego-chainscan using the same predicate, with per-item counts in the totals.
7. A differential test feeds the same transaction vectors to both copies of the predicate. CI fails if the two files differ.

Known risk: fuego-chainscan reads `/getblocks.bin`, which AGENTS.md records as hanging on every binary tested. Part 2 must run the scanner against a real local node, report whether it completes, and fix it or move it to a working endpoint if not.

Rules: local commits only, nothing pushed before the orchestrator's guardian pass. Checkpoint after every step. Answer under 300 words.
