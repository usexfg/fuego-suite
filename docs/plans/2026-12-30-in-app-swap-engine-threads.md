# In-app swap engine: thread specs S1 and S2

Design: "In-app swap engine for Valise: design spec" (owner's Claude doc, 2026-12-30). Owner decision, 2026-12-30: swaps run inside the app on every OS; macOS is Apple silicon only.
"Rules for every thread" in `2026-12-28-always-on-daemons-threads.md` apply. Extra rule: S1 and S2 touch money code. Commit locally and do not push source changes until the coordinator has returned an independent Fuego Guardian review and its findings are fixed. Push the branch with its spec only at the start.

Suite reference for both: `claude/v11-swap-hardening` at `198fefb1`. Another session works on that branch: never push to it.

## S1: v11 wallet rules in Valise (branch `feat/v11-wallet-rules`, from `origin/feat/aod-walletd-supervisor`)

Findings, read from source:

| ID | Finding | Where |
|----|---------|-------|
| N1 | Amounts split into digits (7000, 80000). v11 refuses any XFG output that is not 1 or 3 times a power of ten | `transaction_builder.rs` `decompose_amount`, `decompose_change`; suite `Blockchain.cpp` `followsNoteRule`, `isCanonicalNote` |
| N2 | The dust output of a send or change breaks the same rule | same |
| N3 | Output tag 0x8 (HEAT note: scheme, key, term) is unknown. Parsing returns an error | `serialization.rs` `read_output_at`, `parse_kv_output`; `scanner.rs` |
| N4 | HEAT, CD, LP and pool outputs are written with tag 0x4, refused from v11 | `transaction_builder.rs` |
| N5 | `DEFAULT_MIXIN` 4 gives a ring of 5; the pool minimum from v10 is 8 | `wallet_service.rs` |

Tasks:

1. Read the suite's rules first and list every difference between v10 and v11 that affects a transaction Valise builds or reads: outputs, inputs, extra tags, fees, ring size, dust, unlock rules. Add what is missing from the table above.
2. Choose the format by the height of the block the transaction will enter, taken from the node, with a margin near the fork so that nothing built under old rules is mined under new ones. Below v11 the bytes stay exactly as today, except N5.
3. Implement N1 to N5 and what task 1 finds. The scanner reads old and new outputs across the fork. An unknown future tag skips that output with a warning and never stops the scan.
4. Fees and note counts: an amount with many digits must not exceed the size limit. Follow the suite's wallet for splitting and consolidation.
5. Test data from the suite's own C++ (a small generator built against the reference commit, kept outside this repo; commit only its output and the command). Cover sends, change, HEAT mint and send, and reads, on both sides of the fork.
6. Prove acceptance: a private suite testnet (v11 starts at height 30) accepts each transaction type into a block, and a spend of each received output is accepted too.

Out of scope: `fund_swap_notes` (S4), new transaction types, any change to key derivation.

## S2: engine library in fuego-suite (branch `feat/swap-engine-lib`, from `claude/v11-swap-hardening`)

1. `src/SwapEngine/`: C interface `fuego_swap_start`, `_call`, `_tick`, `_deadlines`, `_stop`, `_string_free`, on top of `SwapDaemonLib`. JSON in and out. Catch every exception at the boundary.
2. `_call` dispatches the same methods as `RpcServer`, from one shared function, so the HTTP server and the library cannot drift. The HTTP behaviour does not change.
3. Replace direct HTTP in `FuegoRpcClient` with a transport interface: the current sockets as the default, a caller-supplied callback for the library. Cover wallet and node calls.
4. Library mode opens no listening port and starts no price or status server unless asked. The tick loop can be driven by `_tick` alone.
5. `_stop` interrupts waiting network calls, finishes the current record write, and returns in time. A stopped engine can start again in the same process.
6. `_deadlines` lists each open swap with its next action, height, estimated time and what is at risk, from the state machine's own rules.
7. No `exit`, `abort`, signal handler or `std::cout` in library paths.
8. Tests: existing engine tests pass unchanged; the note swap end-to-end scenarios run once through the library; 500 start-stop cycles with no leaked thread, socket or file; a kill at each record write, then recovery through the library.

Do not change swap protocol, cryptography, timelocks, fees or consensus. If one of these seems wrong, stop and report it.
