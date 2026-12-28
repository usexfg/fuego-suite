# Swap hardening: node faults, live swap test, branch rule

Status: spec, 2026-12-28. Base: `claude/v11-pq-package` at 1f1419e3. Branch: `claude/v11-swap-hardening`.

Owner decision, 2026-12-28: keep the more complete and secure of the two swap daemons and take over whatever the
other does better. The daemon in the base stays. `claude/v11-swap-fee` and `claude/v11-note-escrow-daemon` are not
merged.

One commit per task. Each task has a test and a mutation: break the fix, see the test fail, restore it. No change to
fees, fork heights, activation gates or the swap protocol.

## 1. A transaction without one signature set per input is refused

- Where: `Blockchain::checkTransactionInputs(tx, hash, ...)` and `core::check_tx_mixin`. Both `assert` that a
  signature set exists. A release build drops the assert and reads past the end of `tx.signatures`.
- Reach: the parser sizes `signatures` to `inputs` (CryptoNoteSerialization.cpp, `serialize(Transaction&)`), so no
  transaction from the network or a block file gets here. Only code that builds a transaction in memory does.
- Change: return false with a log line when `tx.signatures.size() != tx.inputs.size()`, before the loop, and remove
  the assert. A test that builds a transaction without signatures and expects it to pass is corrected to size them.
- Test: a transaction with one set too few and one with one too many are refused by both functions; the same
  transaction with matching sets is judged as before.
- Check: `core_tests` and `test_orderbook` end cleanly in a Debug build with
  `-fsanitize=address,undefined`, as in the Sanitizers job. The job stopped at the first abort, so faults behind it
  are part of this task. Report any that is not a test fault before changing consensus code.

## 2. `get_epoch_history` returns the newest closed epoch

- Where: `RpcServer::on_get_epoch_history`. Reports are numbered from 1 (`height / epochDuration`), and
  `getEpochCount()` equals the newest number. The loop starts one below it.
- Change: walk from `totalEpochs` down to 1 until `count` reports are collected. `epoch_summary` starts from zero:
  `active_efier_count` is never set and carries whatever was on the stack to the caller.
- Test: after two closed epochs `count=1` returns epoch 2 and `count=10` returns 2 and 1; no closed epoch returns an
  empty list; `active_efier_count` is 0.
- Docs: `docs/api-reference/fee-pool.mdx` says which epochs are returned, if it says anything else today.

## 3. Live swap test with the real programs

- Port `scripts/testnet-note-escrow.sh` of `claude/v11-swap-fee` as `scripts/testnet-note-swap.sh`: two `fuegod`
  nodes joined over loopback, two `fire_wallet` RPC servers, real mining, and one `swap_note_swapd` process per party.
- `swap_note_swapd` gets a `create` form that writes the two records of a new swap. It shares the code with
  `SwapNoteScenario::createSwap`; no second copy.
- Swaps: `claim` (both stay), `refund` (the buyer is killed once the seller has funded, the seller refunds after the
  refund height), `crash` (the seller is killed inside its funding call and started again).
- Must hold: one escrow funding and one fee funding per swap in the seller's wallet; every note claimed by its own
  transaction; both nodes hold every funding, claim, refund and fee transaction; the buyer owns the swap amount less
  the network fees of its claims; both nodes count exactly 2% for each completed swap and nothing for the refund.
- Mutations: the fee sent twice in the count, the fee paid on the refunded swap, a claim left out. Each must fail.
- Time: as short as the chain rules allow. The swaps run side by side. Not part of ctest.

## 4. Branch rule

`AGENTS.md`, section "Branch and PR rule": a thread pushes its branch with its spec before the first source change,
and first lists the `claude/*` branches that touch the same directory.

## 5. Review of the daemon that stays

Guardian pass over funding, signing, lock, claim, fee and refund in `src/SwapDaemon` as hostile peer, careless
operator and crash at any step. Findings are fixed here with a test and a mutation each.
