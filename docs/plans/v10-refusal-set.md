# v10 refusal set: inventory of Heatwave state handled below v11 in 1.10.13

Source: branch `claude/release-1.10.13-v10-refusal` (base 21073147, 1.10.13 line). Line numbers refer to that tree.
Parser: `parseTransactionExtra`, `src/CryptoNoteCore/TransactionExtra.cpp:43`. Every consumer acts only when the parse succeeds, so an extra holding any tag the parser does not list (default branch, line 460) is inert.
Block handler: `Blockchain::pushBlock`, tx loop from line 2954. State handler: `pushToBankingIndex` (4,0xx lines) and `pushTransaction` (5060+).

Classes: HEATWAVE (refuse), LEGACY (keep). Items first marked UNCLASSIFIED were decided by the owner on 2026-12-16; see Owner decisions.

## Extra tags the 1.10.13 parser reads

| Tag | Name | Parser | Handled at v10 | Class |
|-----|------|--------|----------------|-------|
| 0x00 | padding | TransactionExtra.cpp:62 | none | LEGACY |
| 0x01 | tx public key | :82 | all txs | LEGACY |
| 0x02 | nonce / payment id | :90 | payment id index, Blockchain.cpp:5189 | LEGACY |
| 0x03 | merge mining | :104 | proof of work | LEGACY |
| 0x04 | message | :112 | none | LEGACY |
| 0x05 | TTL | :120 | pool, TransactionPool.cpp:220 | LEGACY |
| 0x08 | HEAT commitment (XFG burn) | :130 | Blockchain.cpp:3926 banking fee, :3966 burn to Eternal Flame and SWF, commitment index | HEATWAVE (owner 2026-12-16: refuse) |
| 0x18 | burn receipt | :191 | parse only; no handler in Blockchain.cpp | HEATWAVE (owner 2026-12-16: refuse) |
| 0xD5 | deposit secret | :202 | read and discarded | LEGACY (owner 2026-12-16: keep) |
| 0xCB | legacy bond | :164 | Blockchain.cpp:3319 claim check, :4073 register, :5555 pop | HEATWAVE |
| 0xCC | legacy bond claim | :180 | Blockchain.cpp:3002 and :3289 claim validation, :4111 pool debit | HEATWAVE |
| 0xCE | cold migration | :146 | Blockchain.cpp:4012 commitment index | HEATWAVE |
| 0xF0 | AMM swap | :212 | none | HEATWAVE |
| 0xF1 | AMM add liquidity | :226 | Blockchain.cpp:3376 check, :5231 state (v11+) | HEATWAVE |
| 0xF2 | AMM remove liquidity | :239 | Blockchain.cpp:3395 check, :5254 state (v11+) | HEATWAVE |
| 0xF3 | AMM compound | :255 | Blockchain.cpp:3410 | HEATWAVE |
| 0xF4 | AMM claim | :262 | Blockchain.cpp:3412 check, :5264 state (v11+) | HEATWAVE |
| 0xF5 | HEAT mint auth | :278 | Blockchain.cpp:2982, :3202 mint validation, :3090 balance | HEATWAVE |
| 0xF6 | AMM swap auth | :301 | none | HEATWAVE |
| 0xF7 | LP add auth | :318 | Blockchain.cpp:2988 | HEATWAVE |
| 0xF8 | LP remove auth | :334 | Blockchain.cpp:2995 | HEATWAVE |
| 0xF9 | HEAT send auth | :291 | Blockchain.cpp:3018 balance branch | HEATWAVE |
| 0xFA | order place | :350 | none | HEATWAVE |
| 0xFB | limit deposit | :394 | Blockchain.cpp:3022 balance, :5281 state (v11+) | HEATWAVE |
| 0x0F | order cancel | :364 | none | HEATWAVE |
| 0xFC | market buy auth | :372 | Blockchain.cpp:3006 balance branch | HEATWAVE |
| 0xFD | market sell auth | :385 | Blockchain.cpp:3012 balance branch | HEATWAVE |
| 0xFE | limit withdraw | :407 | Blockchain.cpp:3032 balance, :5295 state (v11+) | HEATWAVE |
| 0xEC | alias release | :415 | Blockchain.cpp:4204 | HEATWAVE |
| 0xED | alias transfer | :426 | Blockchain.cpp:4242 | HEATWAVE |

## Tags the 1.10.13 parser rejects (extra fails to parse, no consumer acts)

0xEA alias registration (handler at Blockchain.cpp:4125 is unreachable), 0xA8 DIGM mint, 0x0A, 0x0B, 0x0C, 0x1C DIGM tags, 0x07 yield commitment, 0xCD cold commitment, 0x69 cold receipt, 0x06, 0x09, 0x0D, 0x0E, 0x10, 0x1D, 0x38, 0x39, 0xD6, 0xFF. Class: HEATWAVE where named for Heatwave (aliases, DIGM, CD, FCI, treasury, remint); no state effect at 1.10.13, so refusing them changes validity only for a tx that carries one. Not touched by the predicate unless the owner asks; see open item 3.

## Input types (CryptoNoteSerialization.cpp:87)

| Tag | Type | Handler | Class |
|-----|------|---------|-------|
| 0xFF | base input | coinbase | LEGACY |
| 0x02 | key input | Blockchain.cpp:2150s | LEGACY |
| 0x03 | multisignature input (deposit withdrawal) | Blockchain.cpp:5112 | LEGACY |
| 0x04 | commitment spend (CD or HEAT note) | Blockchain.cpp:2199, :5117 | HEATWAVE |
| 0x08 | commitment transfer | Blockchain.cpp:2223, :5157 | HEATWAVE (owner 2026-12-16: refuse) |
| 0x05 | unified input | already refused: "unsupported type", Blockchain.cpp:2248 | HEATWAVE (already refused) |

## Output types (CryptoNoteSerialization.cpp:130)

| Tag | Type | Handler | Class |
|-----|------|---------|-------|
| 0x02 | key output | | LEGACY |
| 0x03 | multisignature output, term 0 or deposit term | check_tx_outputs, Blockchain.cpp:2610 | LEGACY |
| 0x03 | multisignature output, term HEAT_TERM at height >= 821000 | Blockchain.cpp:2619 | HEATWAVE (owner 2026-12-16: refuse) |
| 0x04 | commitment output (CD, HEAT, DIGM, LP, pool terms) | Blockchain.cpp:5163 | HEATWAVE |
| 0x05 | unified output | asset typing only, Currency.cpp:514; its input is refused | HEATWAVE |
| 0x06 | order output | none | HEATWAVE |

## Not in 1.10.13

Swap escrow input and output types, tags 0x1D and 0xFF (AuntPoL and treasury), and DIGM tags are not parsed or deserialized in this tree; a transaction carrying them is already refused or inert. HEAT and DIGM mints are the commitment outputs above plus tag 0xF5 (`HeatMintEngine`, `DigmMintEngine`; Blockchain.cpp:3161, :3207, :3240, :3254).

## Owner decisions (2026-12-16)

| Item | Decision | Reason |
|------|----------|--------|
| Tag 0x08 heat commitment and tag 0x18 burn receipt | REFUSE | Mainnet never used 0x08 or any burns |
| Tag 0xD5 deposit secret | KEEP | Read and discarded; no state, so refusing only adds risk |
| Input 0x08 commitment transfer | REFUSE | v11 HEAT-spend machinery; commitment outputs are already refused |
| Multisig output with term HEAT_TERM | REFUSE | Same burn feature as tag 0x08, never used. Multisig deposits with other terms stay legacy and valid |
| Tags the 1.10.13 parser cannot parse (0xEA, DIGM tags, the rest) | KEEP | Both lines ignore them the same way; refusing would only make v10 stricter |

## Activation

`V10_HEATWAVE_REFUSAL_HEIGHT` (`CryptoNoteConfig.h`, `Currency::v10HeatwaveRefusalHeight`): mainnet 1,036,000; testnet 28 (inside the v10 range 26 to 30). `Currency::heatwaveRefusalActive(height, majorVersion)` is true when `height >= V10_HEATWAVE_REFUSAL_HEIGHT` and the major version is below 11. Block validation, the coinbase check, the first-transaction balance check, the pool and the pool-load filter all call it, so they cannot drift. Below the height, behaviour is that of 1.10.12.

## Predicate

`heatwaveTransactionRefusedBeforeV11` in `src/CryptoNoteCore/HeatwaveRefusal.h` refuses a transaction when any of these holds:
- the extra parses (1.10.13 table) and holds a refused tag from the first table;
- an input is a commitment spend, commitment transfer or unified input;
- an output is a commitment, unified or order output, or a multisig output with term HEAT_TERM.

The coinbase is checked separately by `coinbaseIsPlainBeforeV11`, called from `prevalidate_miner_transaction` for blocks below v11: it must pass the predicate and every output must be a key output. `pushBlock` and the alternative-chain path both reach that function.

The pool and block validation share one version mapping (`getBlockMajorVersionForHeight`), so the predicate stops applying at the same height in both. A saved pool file is filtered when the node starts.

An extra the parser rejects is never refused, because no 1.10.13 consumer acts on it. Tags 0xEC and 0xED never parse successfully (the parser does not advance past their payload), so no transaction can reach the alias entries; they stay so the list matches the table above.

## Carry-over for 1.11.00

The 1.10.13 rules stop at block major version 11: `heatwaveRefusalActive` is false from v11. The first-transaction balance check and the plain-coinbase rule must also apply at v11 and later in 1.11.00; otherwise both return from block 1,111,112. Add this to `docs/V12_LAUNCH_TODO.md` on the master line (that file is not on the 1.10.x line).

## Testnet

The testnet will be reset for v11, so the testnet refusal height 28 and the v10 range 26 to 30 exist for the tests only.

## Scanning a data directory with fuego-chainscan

`fuego-chainscan` reports three findings for every block below v11 between `--from` and `--to`:

| Finding | Meaning |
|---------|---------|
| `refused-before-v11` | A regular transaction `heatwaveTransactionRefusedBeforeV11` refuses. The detail names the reason: `input N`, `output N` or `extra` |
| `coinbase-not-plain` | A coinbase `coinbaseIsPlainBeforeV11` rejects: a non-key output, or a refused input, output or extra |
| `first-tx-unbalanced` | The first regular transaction of a block has inputs below outputs, by the amount functions `Blockchain::pushBlock` uses |

Blocks of v11 and later are not judged; the Heatwave transactions they carry are valid there. The extra check parses with the tag table released in 1.10.13 (`parseTransactionExtraAt` at block version 10), so it answers what a 1.10.13 node would refuse, whatever the later parsers read.

### Block source

`--data-dir PATH` reads `blocks.dat` and `blockindexes.dat` directly (`testnet_` prefixed with `--testnet`). Both files are opened for reading only; a missing, short or truncated file stops the scan with exit 2 and nothing is created or repaired. This path does not touch the node's RPC, so it is not affected by the `/getblocks.bin` hang recorded in AGENTS.md, and the node can stay stopped. `--daemon-address HOST:PORT` still pages `/getblocks.bin`.

The `/getblocks.bin` handler (`RpcServer::on_get_blocks`) was read and shows no unbounded loop; the hang could not be reproduced without a live node, so it is not fixed here.

### Command for a mainnet data directory

Stop the node first, so the files do not grow during the scan, then run:

```
fuego-chainscan --data-dir ~/.fuego
```

Replace `~/.fuego` with the directory that holds `blocks.dat`. Progress goes to stderr every batch; findings and the totals line go to stdout.

Clean output is a totals line with no finding lines before it and no finding counts after the transaction count, and exit status 0:

```
blocks=<chain height> transactions=<count>
```

Any `height=... finding=refused-before-v11`, `coinbase-not-plain` or `first-tx-unbalanced` line, or a `<finding>=<count>` entry in the totals line, ends the run with exit status 1. Exit status 2 means the scan could not finish. The older findings (`0x06`, `0x09`, `commitment-output`, `rejected`) use the same output and exit codes; for this refusal only the three above matter.

## Verifying the ring signatures of a data directory

`fuego-chainscan --verify-ring-signatures` is an independent audit of the ring signatures stored in a data directory. It re-verifies every `KeyInput` of a stopped node's `blocks.dat`. It starts no node and opens `blocks.dat` and `blockindexes.dat` for reading only.

```
fuego-chainscan --data-dir ~/.fuego --verify-ring-signatures [--threads N] [--from HEIGHT] [--to HEIGHT]
```

The stored chain must hold together before an input is checked. Each of these ends the run with exit status 2 and names the height:

- block 0 is not the genesis block of the network;
- a block's `previousBlockHash` is not the hash of the stored block before it;
- a block does not store as many transactions as it lists, or a stored transaction does not hash to its entry in `transactionHashes`;
- on mainnet, a stored block does not hash to the built-in checkpoint of its height. Testnet has no checkpoints, as in the node.

Per input it checks, in this order:

| Failure | Meaning |
|---------|---------|
| `ring-member-unresolved` | A ring member is not an output of an earlier block with the input's amount: no outputs of that amount, an index beyond the stored outputs, or a member created in the spending block or later |
| `key-image-invalid` | The key image is not in the prime-order group (`l * image` is not the identity), the test `check_tx_input` applies |
| `ring-signature-invalid` | `Crypto::check_ring_signature` over the transaction prefix hash, the key image and the resolved ring keys returns false |
| `key-image-reused` | The key image was already spent by an earlier input (any key-image input type), at the height named in the detail |

Each failure prints one line on stdout: `height=H block=<block hash> tx=<txid> input=<index> failure=<name> detail="..."`. The last line is `blocks=... transactions=... key_inputs=...`, one `<failure>=<count>` entry per failure kind found, then `checkpoints_matched=... tip_height=... tip_hash=...`. The tip is the last block that `blockindexes.dat` lists. Compare it with the node's own tip to confirm that the directory holds the chain you expect. A run that checked only part of the chain (`--from` above 0, or `--to` below the tip) adds `partial range_checked=A-B stored_range=0-T`.

| Exit status | Meaning |
|-------------|---------|
| 0 | Every block that `blockindexes.dat` lists was checked and nothing failed |
| 1 | At least one failure, in a full or a partial run |
| 2 | The verification could not complete: missing, short, unparsable or unlinked data |
| 3 | Nothing failed, but only part of the chain was checked |

Bytes in `blocks.dat` after the last listed block are not read. The run prints a warning with their count and keeps its exit status, because a node that popped blocks leaves such bytes. A `blockindexes.dat` whose count was lowered looks the same, so check the warning against the tip height.

The scan has two passes. The first reads the chain from height 0 up to `--to` on one thread, checks the linkage and builds the per-amount output table and the key-image table, because a ring member and a key-image reuse depend on every earlier block. The second verifies heights `--from` to `--to` on `--threads` threads (default: the number of cores) in chunks of 128 blocks. Progress goes to stderr about every two seconds and names the lowest height below which every block is done (`resume with --from H`). After an interruption, run again with that `--from`: the resumed run does not check the ring signatures of the earlier blocks, says so, and exits 3 at best. The first pass is repeated on every run. Memory holds one entry per key output (36 bytes) and one per key image.

Not checked: the time-lock of the outputs a ring uses, input types other than `KeyInput` (multisignature, commitment and escrow inputs are not signature-checked; their key images do count toward reuse), and the per-amount output model of chains that carry hidden-amount outputs (v12). The fields `blocks.dat` keeps beside each block (height, sizes, difficulty, coins, output indexes) are not verified. No later block links to the tip and testnet has no checkpoints, so a change to the tip's header shows only in `tip_hash`.

## Counting the note outputs (census)

`--census` adds a count of the XFG note outputs to a run over a data directory. It only reads, and uses the same pass over the chain as the run it is added to. The run to use is one command on a stopped mainnet node:

```
fuego-chainscan --data-dir ~/.fuego --verify-ring-signatures --census
```

Without `--verify-ring-signatures` the census joins the plain scan: `fuego-chainscan --data-dir ~/.fuego --census`. `--census` needs `--data-dir` and refuses `--from`, because it counts from block 0; `--to HEIGHT` counts the chain as it stood at that height. The exit status is that of the run; the census does not change it.

It prints, after the totals line:

- `census tip_height=T not_a_note=N`: `N` key outputs whose amount is none of the note amounts.
- One `census amount=A ...` line for each of the 15 XFG note amounts of the v11 table (atomic units, ascending).
- One `census-short amount=A mature=M shortfall=S` line for each amount with fewer than 64 mature outputs.

`total` counts every key output of the amount, coinbase included. `mature` counts those a ring in block `T + 1` could use under the exclusions of the v11 ring minimum. The others are counted once, under the first of these that applies:

| Field | Excluded because |
|-------|------------------|
| `off_curve` | The output key is not a curve point |
| `time_locked` | The transaction's unlock time is a timestamp |
| `height_locked` | A height unlock that is later than the 60-block depth and not reached at `T + 1` |
| `immature` | Fewer than 60 blocks deep at `T + 1` (a coinbase reaches its unlock height at the same time) |

Commitment, multisignature and escrow outputs are not key outputs and are not counted. This build has no JSON output.
