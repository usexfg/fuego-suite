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

The 1.10.13 rules stop at block major version 11: `heatwaveRefusalActive` is false from v11. On the 1.11.00 line the first transaction of a block is settled like every other from v11, and a v11 or later coinbase may pay key outputs only (`paysOnlyKeyOutputs`), so neither rule lapses at block 1,111,111. The predicate there parses extras with the 1.10.13 tag table (`parseTransactionExtraAt` at v10) and is checked against the vendored 1.10.13 copy by `HeatwaveRefusalDifferentialTest`.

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
