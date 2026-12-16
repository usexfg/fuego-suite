# v10 refusal set: inventory of Heatwave state handled below v11 in 1.10.13

Source: branch `claude/release-1.10.13-v10-refusal` (base 21073147, 1.10.13 line). Line numbers refer to that tree.
Parser: `parseTransactionExtra`, `src/CryptoNoteCore/TransactionExtra.cpp:43`. Every consumer acts only when the parse succeeds, so an extra holding any tag the parser does not list (default branch, line 460) is inert.
Block handler: `Blockchain::pushBlock`, tx loop from line 2954. State handler: `pushToBankingIndex` (4,0xx lines) and `pushTransaction` (5060+).

Classes: HEATWAVE (refuse), LEGACY (keep), UNCLASSIFIED (owner decision needed; nothing is refused for it yet).

## Extra tags the 1.10.13 parser reads

| Tag | Name | Parser | Handled at v10 | Class |
|-----|------|--------|----------------|-------|
| 0x00 | padding | TransactionExtra.cpp:62 | none | LEGACY |
| 0x01 | tx public key | :82 | all txs | LEGACY |
| 0x02 | nonce / payment id | :90 | payment id index, Blockchain.cpp:5189 | LEGACY |
| 0x03 | merge mining | :104 | proof of work | LEGACY |
| 0x04 | message | :112 | none | LEGACY |
| 0x05 | TTL | :120 | pool, TransactionPool.cpp:220 | LEGACY |
| 0x08 | HEAT commitment (XFG burn) | :130 | Blockchain.cpp:3926 banking fee, :3966 burn to Eternal Flame and SWF, commitment index | UNCLASSIFIED |
| 0x18 | burn receipt | :191 | parse only; no handler in Blockchain.cpp | UNCLASSIFIED |
| 0xD5 | deposit secret | :202 | read and discarded | UNCLASSIFIED (inert) |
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
| 0x08 | commitment transfer | Blockchain.cpp:2223, :5157 | UNCLASSIFIED (charter section 9 lists "CommitmentTransfer refusal" as open) |
| 0x05 | unified input | already refused: "unsupported type", Blockchain.cpp:2248 | HEATWAVE (already refused) |

## Output types (CryptoNoteSerialization.cpp:130)

| Tag | Type | Handler | Class |
|-----|------|---------|-------|
| 0x02 | key output | | LEGACY |
| 0x03 | multisignature output, term 0 or deposit term | check_tx_outputs, Blockchain.cpp:2610 | LEGACY |
| 0x03 | multisignature output, term HEAT_TERM at height >= 821000 | Blockchain.cpp:2619 | UNCLASSIFIED |
| 0x04 | commitment output (CD, HEAT, DIGM, LP, pool terms) | Blockchain.cpp:5163 | HEATWAVE |
| 0x05 | unified output | asset typing only, Currency.cpp:514; its input is refused | HEATWAVE |
| 0x06 | order output | none | HEATWAVE |

## Not in 1.10.13

Swap escrow input and output types, tags 0x1D and 0xFF (AuntPoL and treasury), and DIGM tags are not parsed or deserialized in this tree; a transaction carrying them is already refused or inert. HEAT and DIGM mints are the commitment outputs above plus tag 0xF5 (`HeatMintEngine`, `DigmMintEngine`; Blockchain.cpp:3161, :3207, :3240, :3254).

## Why Part 1 stops here

Five items cannot be classified with certainty from the code:
1. Tag 0x08 (and 0x18): the code treats it as a HEAT burn feeding the Eternal Flame, but an XFG burn for L2 HEAT is also the legacy Embers burn that mainnet may have used. Refusing it would break legacy burns; keeping it leaves Heatwave state (SWF balance, commitment index) reachable.
2. Tag 0xD5: parsed and discarded, no state; classification is a naming question only.
3. Input 0x08 commitment transfer: the owner left this open.
4. Multisig output with HEAT_TERM: allowed by check_tx_outputs "for burn deposits (HEAT)"; legacy or Heatwave is not decidable from the code.
5. Tags that fail to parse (list above): refusing them needs a tag walker that duplicates the parser, or a parser change; no 1.10.13 consumer acts on them.
