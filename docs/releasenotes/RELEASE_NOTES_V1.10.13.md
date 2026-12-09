# Fuego Daemon 1.10.13 (Heatwave)

| | |
|---|---|
| **Codename** | Heatwave |
| **Replaces** | 1.10.11 (tag 1.10.11, 2026-07-30), and 1.10.12 |
| **Block version change** | `BLOCK_MAJOR_VERSION_11` at mainnet height 1,111,111 |
| **Aliases** | Closed in v11 blocks, open at v12 |
| **Build number** | 1176 |

1.10.13 is cut from `master` (b3273b13 plus the release commit). It ships the
Heatwave (v11) consensus code, which stays inactive until mainnet height
1,111,111. Until that height the chain continues to produce version 10 blocks.
Every node and every miner must run this build before that height.

## Mining pool and RPC fix

Release 1.10.11 was built with Release flags `-O3 -DNDEBUG` and without
`-fno-strict-aliasing`. `src/crypto/jh.c` type-puns its bitslice state, and
GCC 13 at `-O3` miscompiles it under strict aliasing. JH is one of the four
CryptoNight finalizers, selected by `state.hs.b[0] & 3`, so about one block in
four takes the broken path. The daemon computed a wrong proof-of-work hash for
those blocks and rejected them with "too weak proof of work". Effects: a pool
that found a block on the JH path got `Block not accepted` from `submitblock`,
and a node following the chain refused valid blocks from peers.

Reproduced on this tree with GCC 13.3: the repository's 321 JH known-answer
vectors (`tests/Hash/tests-extra-jh.txt`) give 315 mismatches at `-O3` without
the flag and 0 with it.

- The flag is set in `CMakeLists.txt` (commit 22e7e264, already on `master`
  after 1.10.11).
- New ctest cases `hash_vectors_fast`, `hash_vectors_extra-blake`,
  `hash_vectors_extra-groestl`, `hash_vectors_extra-jh` and
  `hash_vectors_extra-skein` run the known-answer vectors with the build's own
  flags. Removing the flag makes `hash_vectors_extra-jh` fail. They are built
  with `-DBUILD_TESTS=ON`.
- The embedded swap daemon now dials the RPC address the node is bound to
  instead of `127.0.0.1` (commit 22e7e264). Nodes started with a specific
  `--rpc-bind-ip` no longer log "Cannot query fuegod height" every 30 seconds.

The `submitblock`, `getlastblockheader`, `getblockheaderbyhash` and
`getblockheaderbyheight` handlers are unchanged between 1.10.05, 1.10.11 and
this release. `getblocktemplate` changed only by the added field. `getblocktemplate` still returns
`blocktemplate_blob`, `difficulty`, `height`, `reserved_offset` and `status`,
plus the new `blockhashing_blob` (see "Pool operators" below);
`reserved_offset` points one byte past the first byte of the reserved nonce,
as before, so write at most `reserve_size - 1` bytes.

### Swap fees are no longer injected into consensus state

The embedded swap daemon used to report each swap fee to its own node through
`/addswapfee`, which added it to the epoch fee counter. No block carries that
number, so epoch work (CD yield pool, bonus vault and, before v11, the LP and
AMM reserves) saw different inputs on different nodes: a node restarted from
its cache kept the value, a node that rebuilt from the chain computed 0, and
anyone holding the swap-control token could add up to 1e14 atomic units per
call. Those state differences reach CD claim validity and the v11 Hearth state
check.

- `/addswapfee` is removed, along with the RPC handler, `core::addSwapFee`,
  `Blockchain::addSwapFee` and the swap daemon's `FuegoRpcClient::addSwapFee`
  and both callers. The swap fee is recorded only as the stealth treasury
  output of the escrow spend, as before.
- The epoch fee counter is now 0 on every node, which is what a node replaying
  the chain computes. The serialized fields stay.
- The block cache archive version is 25. The first start rebuilds the node
  cache once.
- swapd no longer stores `escrow_claim_fee_report_attempted` and
  `escrow_refund_fee_report_attempted`; old swap records that contain them still
  load.
- Scripts that call `/addswapfee` get a 404 and should drop the call.
- The RPC fields `current_epoch_swap_fees`, `swap_fees_collected` and
  `epoch_swap_fees` remain and now always read 0. Explorers and dashboards that
  show them will show no swap fees.
- The swap-fee share of CD yield and of the bonus vault has no input until
  on-chain fee carriage lands in the v11 package. Until then those shares are 0.

### RPC behavior to know about

- Plain `/getinfo` and `/getheight` work. JSON-RPC `getinfo` and `get_info`
  return "Method not found", as in 1.10.05. `getblockcount` needs a `params`
  object, `{}` is enough.
- On mainnet, `getblocktemplate` and the header methods return "Core is busy"
  until the node reports itself synchronized.
- The default `Access-Control-Allow-Origin: http://127.0.0.1` header is gone.
  CORS is opt-in with `--enable-cors <domain>`. Browser front ends served from
  another origin need that flag; server-side pool software is not affected.
- Swap control endpoints refuse all requests unless `--swap-control-token` is
  set.
- Known issue, unchanged: `queryblocks.bin`, `queryblockslite.bin` and
  `getblocks.bin` held an empty-body POST open until the client timeout in a
  local test. Other requests were served meanwhile.

### Pool operators: v11 changes the hashing blob, `blockhashing_blob` added

From v11 the block hashing blob carries a 32-byte Hearth state hash after the
transaction count (`get_block_hashing_blob`). Pool software that builds the
hashing blob itself from `blocktemplate_blob` (for example with a generic
CryptoNote `convert_blob`) does not know this field, and from v11 it commits
the wrong hash.

`getblocktemplate` now also returns `blockhashing_blob`: the hex of the exact
bytes the daemon produces with `get_block_hashing_blob` for that template, for
every height. The new field is additive; existing fields keep their name, type
and value. From v11 pools must take the hashing blob from this field.

How it is used, as checked on a local testnet: the template carries no
merge-mining tag. The miner sets the tag's merkle root in the parent block
coinbase extra to `cn_fast_hash` of `blockhashing_blob` serialized as a byte
array (varint length, then the bytes), then searches the nonce. The daemon
recomputes that hash from the block when it validates. On the testnet schedule
the blob was 67 bytes at height 30 (v10) and 99 bytes at height 31 (v11), the 32
extra bytes being the Hearth hash. The proof-of-work hash itself is unchanged.

## Changes since 1.10.11

Grouped from `git log 1.10.11..HEAD` (380 commits). The list is not exhaustive.

### Consensus and chain state

- Hearth/HEAT audit fixes: CD creation fee to the AuntPoL XFG leg, Hearth state
  committed in the block hashing blob, re-mint burn type (#79).
- The v11 coinbase commitment hole is closed; alt-chain iterator and epoch pop
  fixes.
- Validation rule sets are resolved from each block's own `majorVersion`;
  transactions are unwound when a block is rejected for cumulative size.
- Block cache loads only an exact archive version and rebuilds otherwise.
  Cache version 24 makes nodes drop alias tags their cache applied from v11
  blocks; version 25 drops the swap-fee counters (see above). Expect one cache
  rebuild on first start.
- Treasury vault: any transaction naming a vault key image is rejected; vault
  cache deserialization hardened.
- Input-total overflow guard; intra-transaction key-image uniqueness.
- Maximum ring size check accepts `maxMixin + 1` for non-block-kept inputs.

### HEAT, Hearth and CDs

- HEAT launch ratio 8 XFG per HEAT; Hearth genesis seed 8,000 XFG / 1,000 HEAT.
- Hearth settlement is one rule set for v11: XFG-only fees, curve pricing,
  exact reversal. Pool-as-maker fills reversed and escrow isolated from pool
  inventory. Backstop volume cap.
- HEAT spends work end to end in consensus, node, transfers and both wallets.
- CDs are HEAT and open at v12. Flat yield floor of 0.8% per year. Interest no
  longer accrues past maturity.
- Fixed per-epoch HEAT mint rate from the previous epoch average; epoch CD
  yield mint priced at TWAP.
- Fuego Cost Index miner basket oracle; rice added, quorum gate 3 of 6.
- Wallet: sell and mint quotes, `amm_swap`, `dev_donate`, automatic withdraw of
  ended limit orders. Wallet order ids no longer start with the pool prefix.

### Aliases and subaddresses

- Aliases open at v12. v11 blocks, the pool and the block template refuse every
  alias tag (0xEA, 0xEC, 0xED). Wallets refuse to register before v12. Blocks
  before v11 replay unchanged.
- Alias owners live at minor index `0x80000000 + k`; payment subaddresses stay
  below that base.
- V2 (funsa) subaddresses gated at v11; janus base on every key-input
  transaction.

### RPC and wallet RPC

- New `get_network_summary` (HTTP and JSON-RPC), `/get_fuego_price`, release
  registry proof routes, commitment index routes, `/get_limit_orders`.
- `walletd`: `getViewKey` returns the public view key and `getSpendKeys` no
  longer returns the secret spend key (since 1.10.06). Subaddress methods added.
- `walletd` `sendTransaction` uses `max(anonymity, 8)` decoys on mainnet.
- Per-IP rate limit on `/sendrawtransaction` and `/placeorder`.
- Exception text is no longer echoed from release routes.

### Cross-chain swaps (xfg-swapd, SwapXFG)

- Point-timelock (PTLC) swaps for EVM, BTC, LTC, BCH and SOL; BIP340 and BCH
  Schnorr adaptor signatures; ed25519/secp256k1 cross-curve DLEQ proof.
- BTC, LTC and BCH swaps ACTIVE; full-node and SPV paths; encrypted keystore for
  swapd secrets.
- Price feeds: DeFiLlama and CoinGecko with staleness handling; Gate A funding
  check; swap control requires an authenticated token.

### Build, CI and tests

- `-fno-strict-aliasing` in the base C and C++ flags (see the fix above).
- Hash known-answer ctest cases added in this release.
- `BUILD_TESTS` now builds the gtest suites; swap tests registered with ctest.
- Windows, AppImage and Docker workflow fixes.

## Upgrade instructions

1. Stop the daemon with `exit` in its console so state is saved.
2. Replace the `fuegod` binary (and `fire_wallet`, `walletd`, `xfg-swapd` if you
   run them) with the 1.10.13 builds.
3. Start the daemon with your existing data directory. The first start may
   rebuild the block cache (cache version 25); allow it to finish before
   restarting.
4. Mining pools: restart pool software against the new daemon, and test share
   and block submission before height 1,111,111 (see the `blockhashing_blob` note
   above).
5. Wallet RPC users: if you read `privateViewKey` or `privateSpendKey` from
   `walletd`, those fields are gone.
6. Nothing needs doing at height 1,111,111 itself. Nodes on older builds apply
   different v11 rules and will not follow the chain.

Testnet was relaunched during this cycle (v11 at block 30, v12 after block
1000); testnet nodes must wipe their testnet data directory.

Aliases, CDs and the Hearth fee flip belong to v12 and are not active in this
release.
