# Fuego 1.10.13

Release name: Heatwave (unchanged from 1.10.11). Build number 1176 (1.10.11 was 1175).

1.10.13 is a hotfix on top of tag 1.10.11, the version mainnet runs. It contains only the changes listed below. For a node that never received an `/addswapfee` call, block and transaction validity is the same as 1.10.11, and `git diff 1.10.11 1.10.13 -- src/CryptoNoteCore src/CryptoNoteConfig.h src/crypto` shows only the removal of the `addSwapFee` methods and the block cache version number.

v11 (Heatwave) still activates at height 1,111,111 with the v11 rules that 1.10.11 already contains. A mandatory 1.11.00 release will precede that height. Do not run 1.10.11 or 1.10.13 past 1,111,111: both lack v11 fixes that 1.11.00 carries, including a `rebuildCache` that does not recompute v11 state.

1.10.11 reports itself as v1.11.00 (its `version.h.in` was never bumped). 1.10.13 reports v1.10.13, a lower number than the binary it replaces.

## Security: 1.10.11 nodes can be forked off remotely

In 1.10.11 the `/addswapfee` route has no authentication. Anyone who can reach a node's RPC port can add to its epoch swap-fee counter. At the next 900-block epoch boundary that counter feeds the treasury share, part of which is recorded as an Eternal Flame burn in the banking index. From v10 the coinbase must match the burn total exactly, so the node then rejects every canonical block with "Coinbase mismatch at height ...". Reported fees of about 1.31 XFG are enough. The embedded swap daemon also made this call after each claim it broadcast.

- A node that stalled with "Coinbase mismatch" recovers by upgrading to 1.10.13: the cache version bump discards the bad state and the chain replays.
- Until you upgrade, firewall the RPC port of any 1.10.11 node, or bind RPC to 127.0.0.1.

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

The swap fee itself is unchanged: it is still paid on chain by the swap transactions. Only the report to the daemon is gone.

### One-time cache rebuild

`CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER` goes from 10 to 11. On first start, a node with a block cache saved by an earlier version ignores it and replays the chain, so a cache that holds a nonzero swap-fee counter is rebuilt. Expect a longer first start. The block cache format is otherwise unchanged.

## Build fixes

- `src/NodeRpcProxy/NodeRpcProxy.cpp`: explicit instantiation of `jsonCommand` for `COMMAND_RPC_GET_LIMIT_ORDERS` (the change from tag 1.10.12, commit 8d1de1f8). Without it `fire_wallet` fails to link on 1.10.11.
- `src/Daemon/Daemon.cpp`: the embedded swap daemon dials the interface `--rpc-bind-ip` names, falling back to 127.0.0.1 for an empty, `0.0.0.0` or `::` bind (the `Daemon.cpp` part of master commit 22e7e264). Before, it always used 127.0.0.1, so nodes bound to a specific address logged "Cannot query fuegod height" on every 30-second tick. This does not touch consensus.
- `BUILD_TESTS=ON` now sets `DO_TESTS`, so the vendored gtest is built. `tests/CMakeLists.txt` in 1.10.11 was an empty stub; it now registers only the tests listed below.

## Tests added

- `hash_vectors_*` (5 ctest cases), described above.
- `getblocktemplate_blob_tests`: a real testnet core driven through `RpcServer::processRequest`. It mines block 1 using only RPC fields, and checks `blockhashing_blob` against `get_block_hashing_blob` on a pre-v11 template and on a v11 template. The v11 case uses a currency whose upgrade heights are set to height 1, because testnet blocks from major version 4 have a difficulty floor of 10000 in 1.10.11, which makes mining a chain through v11 take minutes. A v11 block is not mined in this test.
- `epoch_swap_fee_tests`: epoch state across a pre-v11 and a v11 testnet boundary equals the state after `rebuildCache`, after reloading the saved cache (a marker written into the counter survives the load), after loading a cache stamped with archive version 10 (the marker is gone, the chain replays) and after popping the boundary block. Blocks in this test are connected inside a checkpoint zone, which skips proof of work. Compile-time checks fail the build if `addSwapFee` returns on `Blockchain` or `core`.

## Upgrade notes

- Replace the 1.10.11 binaries. No configuration change is needed.
- Pools: nothing is required. `blockhashing_blob` is additive; read the limits on its use above.
- Any script that calls `/addswapfee` receives HTTP 404.
- The first start rebuilds the block cache (see above).
