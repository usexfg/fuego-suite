# Fuego 1.10.13

Release name: Heatwave (unchanged from 1.10.11). Build number 1176 (1.10.11 was 1175).

1.10.13 is a hotfix on top of tag 1.10.11, the version mainnet runs. It contains only the changes listed below. For a node that never received an `/addswapfee` call, block and transaction validity is the same as 1.10.11, and `git diff 1.10.11 1.10.13 -- src/CryptoNoteCore src/CryptoNoteConfig.h src/crypto` shows only the removal of the `addSwapFee` methods and the block cache version number.

v11 (Heatwave) still activates at height 1,111,111 with the v11 rules that 1.10.11 already contains. A mandatory 1.11.00 release will precede that height. Do not run 1.10.11 or 1.10.13 past 1,111,111: both lack v11 fixes that 1.11.00 carries, including a `rebuildCache` that does not recompute v11 state.

1.10.11 reports itself as v1.11.00 (its `version.h.in` was never bumped). 1.10.13 reports v1.10.13, a lower number than the binary it replaces.

## Security: 1.10.11 nodes can be forked off remotely

In 1.10.11 the `/addswapfee` route has no authentication. Anyone who can reach a node's RPC port can add to its epoch swap-fee counter. At the next 900-block epoch boundary that counter feeds the treasury share, part of which is recorded as an Eternal Flame burn in the banking index. From v10 the coinbase must match the burn total exactly, so the node then rejects every canonical block with "Coinbase mismatch at height ...". Reported fees of about 1.31 XFG are enough. The embedded swap daemon also made this call after each claim it broadcast.

- A node that stalled with "Coinbase mismatch" recovers by upgrading to 1.10.13: the cache version bump discards the bad state and the chain replays.
- Until you upgrade, firewall the RPC port of any 1.10.11 node, or bind RPC to 127.0.0.1.

- **Memory exhaustion from a few bytes.** A peer could declare a string, array or Levin packet of up to 10 GB in a few bytes and the node allocated it before reading the data (a 6-byte transaction extra pushed a test node to 3 GB). Deserializers now allocate as bytes arrive. Parse results are unchanged: the same inputs succeed or fail with the same bytes and messages (differential over 1,000,000 inputs, new test `alloc_bound_tests`).

- **Crash from a small nested message.** About 40 KB of nested arrays in a portable-storage message (sent before the handshake, or to a `.bin` RPC endpoint) overflowed the stack and crashed the node. Nesting deeper than 32 levels is now refused; honest messages nest at most 11 levels.

- **Crash from a small nested JSON body.** About 200 KB of nested `[` in a JSON body overflowed the stack and crashed a node. The JSON parser now refuses nesting deeper than 64 levels; honest JSON-RPC messages nest at most 12 levels. The walletd request check uses the same limit (it was 32).

## Mining pools

### Cause of the rejected blocks

1.10.11 was built without `-fno-strict-aliasing`. With GCC 13.3 at `-O3`, that miscompiles `src/crypto/jh.c`: 315 of the 321 vectors in `tests/Hash/tests-extra-jh.txt` hash wrongly. JH is one of the four CryptoNight finalizers (chosen by `state.hs.b[0] & 3`), so about one block in four got a wrong proof-of-work hash and was refused with "too weak proof of work", including blocks pools had mined correctly.

1.10.13 adds `-fno-strict-aliasing` to the base C and C++ flags in `CMakeLists.txt` (the change from master commit 22e7e264). With the flag, all 321 vectors pass.

A new ctest group, `hash_vectors_fast`, `hash_vectors_extra-blake`, `hash_vectors_extra-groestl`, `hash_vectors_extra-jh` and `hash_vectors_extra-skein`, runs the repository's known-answer vectors in the build's own flags. A build without the flag fails `hash_vectors_extra-jh`.

### `getblocktemplate` returns `blockhashing_blob`

The `getblocktemplate` response has one new field, `blockhashing_blob`: the hex of `get_block_hashing_blob` for the template block. The existing fields (`difficulty`, `height`, `reserved_offset`, `blocktemplate_blob`, `status`) are unchanged.

What the blob is in 1.10.11 and 1.10.13: the serialized block header, then the 32-byte transaction tree root, then a varint holding the transaction count including the coinbase. At v11 in 1.10.11 `get_block_hashing_blob` does not add anything to this, so the field equals `get_block_hashing_blob` at every height, before and after 1,111,111. A pool that builds the blob itself from `blocktemplate_blob` gets the same bytes. The field is built from the template as returned, with the reserved bytes at zero. The transaction tree root covers the coinbase, so a pool that writes an extranonce into the reserved bytes must rebuild the blob from its modified template; the field is only valid for an unmodified template.

This is not Monero's `blockhashing_blob`. Fuego v2+ blocks are merge-mined: the proof-of-work input is the parent block's hashing blob, not this blob. Pool software that feeds this field to the miner as the PoW input will produce shares the node rejects.

How the blob is used: with an empty merge-mining branch (depth 0), the merge-mining tag in the parent block's coinbase carries `merkleRoot = cn_fast_hash(varint(len) || blob)`, where `len` is the length of the blob. The hash is taken over the blob with its varint length prefix in front, not over the raw blob bytes. This was checked against the node's own `getObjectHash` (a 300-byte blob gets the 2-byte prefix `ac 02`). Code that hashes the raw blob gets a different value and the block fails the merge-mining check.

`reserved_offset` is unchanged.

## `/addswapfee` removed

The `/addswapfee` RPC route is removed, together with `COMMAND_RPC_ADD_SWAP_FEE`, `RpcServer::on_add_swap_fee`, `core::addSwapFee`, `Blockchain::addSwapFee` and `FuegoRpcClient::addSwapFee`. The embedded swap daemon no longer calls it after a claim. In 1.10.11 the route was registered without swap-control authentication.

Why: the call added to `m_currentEpochSwapFees` on the one node that received it. No block carries that value, and epoch work reads it (the CD yield and treasury shares). A node that took the call held different epoch state from a node that replays the chain, and from v10 that difference reaches block validity through the burn total (see Security above). The counter now has no writer, so it is 0 on every node, which is what a node replaying the chain computes.

The counter and its serialized fields (`current_epoch_swap_fees`, `total_swap_fees_collected`) are kept, along with the arithmetic that reads them. They stay at 0.

Three RPC fields read the counters and now return 0:

- `epoch_swap_fees` in `/heat_metrics` and `/amm_pool_info`
- `current_epoch_swap_fees` in `/get_fee_pool_info`
- `swap_fees_collected` per epoch in `/get_epoch_history`

The transactions that claim a swap are unchanged by this release. What they pay, as the code builds them:

- Embedded escrow claim (`SwapTxBuilder::buildUnsignedEscrowSpend`, called from `SwapDaemon.cpp`): one output of the escrow amount minus `MIN_FEE` (10000 atomic units) to the destination key. The only fee is that network fee. It builds no output to a fee address.
- Wallet AFK claim (`WalletLegacy::claim_afk_swap`): an output to the payout address, plus an output to `fee_address` when one is given and the computed fee-pool amount is above zero.

Only the report to the daemon is gone.

### One-time cache rebuild

`CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER` goes from 10 to 11. On first start, a node with a block cache saved by an earlier version ignores it and runs `rebuildCache`, which rebuilds the transaction, key-image, output, commitment and banking indexes from the stored blocks. It does not run block-connect transitions, so state kept only in the cache (HEAT supply, locked CD total, AMM pool, fee-pool and epoch counters) starts from its defaults. Mainnet is at v10, which has no HEAT, Hearth, LP, CD, alias or swap transactions, so none of that state has a source yet. A cache that holds a nonzero swap-fee counter is discarded. Expect a longer first start. The block cache format is otherwise unchanged.

## Network summary RPC

`/get_network_summary` (HTTP POST, empty JSON body) and the JSON-RPC method `get_network_summary` return one response with `status`, `height`, `note` and four groups: `heat` (the `/heat_metrics` response), `amm` (`/amm_pool_info`), `treasury` (`/get_treasury_info`) and `price` (`/get_fuego_price`). Each group equals the standalone endpoint's response. The handler only reads core state and changes nothing. Like the standalone routes it is open and allowed while the core is busy. Ported from master commits 1faf5add and 67699da5.

Differences from master:

- `/get_fuego_price` is new in this release line, ported with the summary. 1.10.11 has no Fuego Cost Index state, so `hearthstone` is the launch constant of 158 cents (`1.5800`) held in `RpcServer.cpp`. Master reads it from `getHearthstoneCents()`; under v11 that value is the same constant.
- Master registers the route `/get_network_summary` only. This release also registers the JSON-RPC method name.
- Group responses are value-initialized, so fields a handler does not set read 0 instead of uninitialized memory.
- `price.height` is not set (reads 0), as on master.
- The master dashboard changes in 1faf5add are skipped: `dashboard/` is not in this tree.

`charming/` holds the Fuego Network Stats app from 67699da5. It calls `/get_network_summary` on `FUEGO_RPC_URL` (default `http://127.0.0.1:18180`). Fields that this release line does not return (`reminted_xfg`, `fee_pool_balance`, `bonus_vault_balance`, `hearth_cd_share_pct`) display as 0 or are omitted; the burned figure falls back to `heat.burned_xfg`. The `server.fetch` permission in its `package.json` still names the placeholder host from master and must be set to the node's URL before the app can fetch.

`docs/api-reference/overview.mdx` and `mcp/fuego-mcp-server/src/context.ts` describe the route.

## CI and build

- `check.yml` and `release.yml`: Windows uses the `Visual Studio 18 2026` generator and `setup-msbuild@v2`; macOS builds on `macos-15` and `macos-26` (arm64, Homebrew boost and secp256k1); macos-13 is retired.
- `release.yml`: `swapxfg` builds to `swapxfg-bin` because `swapxfg/` is a source directory; Raspberry Pi builds natively on `ubuntu-24.04-arm`; AppImage builds on `ubuntu-24.04` with a pinned `appimagetool`; Docker builds each architecture natively and joins them in a manifest job.
- The Ubuntu check job and the Ubuntu release job configure `-DBUILD_TESTS=ON` and run `ctest -R "hash_vectors|int128_differential"` before packaging, so a miscompiled finalizer or a Windows 128-bit mismatch fails the job.
- `hash_vectors_tests` rejects a malformed vector row (wrong digest length, odd-length or non-hex field, incomplete row) with a line number instead of reading it as a short digest.
- The new tests use a random-suffix scratch directory instead of `getpid()`, so they no longer need `<unistd.h>`.

## Windows build

1.10.11 had no Windows binary: MSVC has no `__int128`, and the hand-written 128-bit types that stood in for it did not compile on MSVC 2026. They also gave different answers from Linux and macOS nodes: division by a divisor of 2^64 or more was wrong, signed right shifts of negative values rounded the other way, and negative `int` values were not sign-extended. A Windows node built from them could reject blocks that Linux nodes accept.

1.10.13 replaces them with `src/Common/Int128Emulated.h`, a portable two's-complement implementation. `int128_differential_tests` checks every operator and conversion against the native `__int128` on Linux (161,688,767 comparisons per run) and runs in the Ubuntu CI job. Linux and macOS builds still use the native type and are unchanged.

## Build fixes

- `src/NodeRpcProxy/NodeRpcProxy.cpp`: explicit instantiation of `jsonCommand` for `COMMAND_RPC_GET_LIMIT_ORDERS` (the change from tag 1.10.12, commit 8d1de1f8). Without it `fire_wallet` fails to link on 1.10.11.
- `BUILD_TESTS=ON` now sets `DO_TESTS`, so the vendored gtest is built. `tests/CMakeLists.txt` in 1.10.11 was an empty stub; it now registers only the tests listed below.

## Tests added

- `hash_vectors_*` (5 ctest cases), described above.
- `int128_differential_tests`, described under Windows build.
- `network_summary_rpc_tests`: a real testnet core driven through `RpcServer::processRequest`. Over HTTP and over JSON-RPC, it checks status `OK`, the height, and that each of the four groups equals the standalone endpoint's response; it also checks the hearthstone value and that the core height is unchanged by the calls.
- `getblocktemplate_blob_tests`: a real testnet core driven through `RpcServer::processRequest`. It mines block 1 using only RPC fields, and checks `blockhashing_blob` against `get_block_hashing_blob` on a pre-v11 template and on a v11 template. The v11 case uses a currency whose upgrade heights are set to height 1, because testnet blocks from major version 4 have a difficulty floor of 10000 in 1.10.11, which makes mining a chain through v11 take minutes. A v11 block is not mined in this test.
- `epoch_swap_fee_tests`: epoch state across a pre-v11 and a v11 testnet boundary equals the state after `rebuildCache`, after reloading the saved cache (a marker written into the counter survives the load), after loading a cache stamped with archive version 10 (`rebuildCache` runs and the marker is gone) and after popping the boundary block. Blocks in this test are connected inside a checkpoint zone, which skips proof of work. Compile-time checks fail the build if `addSwapFee` returns on `Blockchain` or `core`.

## Heatwave transactions refused below v11 (from height 1,040,000)

From height **1,040,000** until v11, blocks and the pool refuse every transaction type that 1.10.x shipped for Heatwave before its rules were finished: the HEAT burn, burn receipt, legacy bond, cold migration, AMM, mint and send, limit and market order and alias tags, commitment spend and transfer inputs, unified inputs, commitment, unified and order outputs, and multisig outputs with the HEAT term. Mainnet has never carried one. The coinbase is covered too: from that height a block is refused when its coinbase carries any of these items or has an output that is not a key output. Below 1,040,000 the 1.10.11 rules apply unchanged, so a node syncing from scratch accepts every historical block.

The v10 per-asset balance check also runs for every regular transaction in a block, including the first, from the same height. The mainnet chainscan is a confirmation run for these rules, not a condition for shipping.

The pool uses the same height and version mapping as block validation, including at the upgrade height, and drops refused transactions when it loads a saved pool file. The height constant is `V10_HEATWAVE_REFUSAL_HEIGHT`.

**Every pool and miner must upgrade before height 1,040,000.** That is about 31 days after tip 1,034,320 (2026-12-16) at 480 s per block, so upgrade immediately. This is a soft fork: every block 1.10.13 produces is valid on 1.10.11. A node or miner still on 1.10.11 after 1,040,000 can accept a block that 1.10.13 refuses and so follow a different chain.

The list is in `docs/plans/v10-refusal-set.md`. Test: `heatwave_refusal_tests`.

## Upgrade notes

- Replace the 1.10.11 binaries. No configuration change is needed.
- Pools: nothing is required. `blockhashing_blob` is additive; read the limits on its use above.
- Any script that calls `/addswapfee` receives HTTP 404.
- The first start rebuilds the block cache (see above).
- Known issue: a node bound to a specific IP with `--rpc-bind-ip` logs "Cannot query fuegod height" every 30 seconds from the embedded swap daemon, which dials 127.0.0.1. This is the 1.10.11 behaviour, is harmless, and is fixed properly in 1.11.00.
