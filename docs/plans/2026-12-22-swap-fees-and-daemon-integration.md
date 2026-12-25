# Swap fees and daemon integration for note-split escrow (1.11.00)

**Status:** spec, 2026-12-22. Builds on [`2026-12-18-swap-escrow-option-a.md`](2026-12-18-swap-escrow-option-a.md) (keys, signatures, messages) and [`2026-12-22-v11-output-format-and-decoys.md`](2026-12-22-v11-output-format-and-decoys.md). Where this file differs from the option A spec, this file wins.

**Owner decisions it carries:** both sides pay 1%, as privately as possible (2026-12-20); the initiator prepays both and the claimant repays through the swap quote (2026-12-18); escrow types are gone before v11 (2026-12-09); swaps are live at v11 (2026-12-16).

**Owner decision 2026-12-24:** the fee is paid only when a swap completes. Each side still pays 1%.

Bob funds the XFG side and holds the adaptor secret. Alice locks the counter-chain side and claims the XFG.

## 1. Who pays what

- `E` is the XFG amount in escrow. The protocol fee is `2 * E * SWAP_FEE_RATE_BPS / 10000`, exactly 2% of `E`.
- Bob funds it in **fee notes** before Alice locks, together with the network fee of the fee transaction. The fee transaction pays it through tag 0x1D, and only a completed swap can send that transaction.
- A swap that does not complete returns the fee notes to Bob, less network fees.
- Alice repays her 1% on the counter chain. The amount she locks is `C + ceil(C / 100)`, where `C` is the price agreed for `E` before fees.
- Both daemons compute the same lock amount from `C`. Every quote shows `C`, the fee part and the total.
- Nothing on either chain shows a repayment.

## 2. Fee notes

### 2.1 Round swap sizes
`E` has at most two significant decimal digits (1200, 350 and 0.47 are allowed, 1234.5 is not) and is at least the smallest note.
- Many swaps then share one size, one fee and one note split.
- A swap below 1,000 XFG needs at most 8 notes and one below 10,000 XFG at most 13, so there are fewer signing rounds and smaller claims. The cap of 32 notes stays and limits a swap to 32,000 XFG.
- An offer with another size is refused, and the error names the nearest allowed sizes below and above.

### 2.2 The notes
- Their total is `2% of E` plus the minimum network fee, rounded up to 1,000 atomic units, split into canonical notes. The network fee is on top of the 2%, never taken out of it.
- They use the same joint keys, refund key and refund height as the escrow notes, under their own binding `H("fuego-swap-fee-note-v1" | note binding)`.
- Bob funds them by a `fund_swap_notes` transaction of their own, so it shares no input and no change output with the escrow funding. It is sent immediately before the escrow funding, with no block gap: any gap would delay Alice's lock, and the default timelock has one block to spare.

### 2.3 The fee transaction
- One transaction spends all fee notes. It has no output and one extra field: tag 0x1D with exactly 2% of `E` and the binding `H("fuego-swap-fee-tag-v1" | shared point | note binding)`, which commits to the swap and shows nothing.
- Both sides build it from agreed data, byte for byte the same. Its ring signatures are adaptor signatures under the same point `T` as the claims.
- All its inputs are needed, so it pays the whole 2% or nothing.
- It goes out at a height 1 to 24 blocks after a side learns the secret. The offset is drawn from the shared seed, so both sides use the same one. It goes out at least 60 blocks before the refund height, or at once when that is no longer possible.

## 3. What Alice checks

Alice locks the counter chain only when the fee notes are exactly the agreed split, both fundings are confirmed to the funding depth, and she has verified Bob's presignature of every escrow note and fee note. Bob claims the counter chain only when he holds hers.

## 4. Order of steps

1. Key exchange and adaptor exchange, then `NOTE_TERMS` and `NOTE_KI` for escrow and fee notes.
2. Bob funds the fee notes, then the escrow notes, and sends `ESCROW_FUNDED` with both transaction hashes.
3. Rings, nonces and Alice's presignatures, as in the option A spec, one ring per note.
4. Bob verifies Alice's presignatures and sends his.
5. Alice checks presignatures and funding depth, then locks the counter chain.
6. Bob claims the counter chain. Alice extracts the secret and claims each escrow note by its own transaction.
7. Either side sends the fee transaction when its height comes. Both keep the swap open until it is confirmed.

## 5. Money safety in the daemon

- **Pay once.** Before each `fund_swap_notes` the daemon stores its intent with the note keys. After a crash it searches the chain and the pool for that payment before it pays again. If it cannot tell, it stops and asks the operator. The fee transaction spends fixed key images, so however often it is sent it is credited once.
- **Persist before send** for every nonce, presignature, claim, fee transaction and refund.
- **Refund** only at or after the refund height, only for notes whose key image is unspent, and never after Bob has claimed the counter chain. It covers fee notes and escrow notes alike, also when only one of the two fundings was ever sent.
- **Cooperative refund** signs each escrow note by its own transaction and all fee notes in one, all back to Bob.
- **Bob claims the counter chain only while Alice still has time** to claim the XFG before the refund height, by the existing `claimRunwayBlocks` margin.
- **Reorg.** If a funding transaction or a ring member leaves the chain before Alice locks, she waits again from zero. A fee transaction that leaves the chain is sent again.

## 6. Consensus: escrow types end at v11

Outputs 0x5, 0x6 and 0x7 and inputs 0x5 and 0x6 are refused at v11 in the pool, a kept-by-block pool add, the template and a block. No mainnet transaction ever used them. Below v11 the verdicts stay those of 1.10.13.

The daemon's direct escrow route goes with them. Stored records of that format are refused at load with a message that names the swap.

## 7. New swaps

- From the first v11 block, new swaps use note-split escrow only.
- From 179 blocks before v11 until v11, new swaps are refused, as now.
- A legacy swap still open at v11 pays out in notes, each to its own key (defect D3). Decided: mainnet has never had a swap, so no legacy payout can exist there; no sweep command is built.
- Decided (owner, 2026-12-09): direct XFG-XMR swaps are dropped for now and refused.

## 8. Limits to state in the user documentation

- Consensus does not enforce swap fees. Two people who run changed software can skip them.
- The fee amount is public and gives `E`. An observer who sees a fee transaction can look for fundings of `E` and of the fee notes near each other in time: the two fundings go out back to back.
- The fee transaction has no output, so it looks unlike any other payment. It has its own ring for each fee note.
- Fees are no longer batched: every completed swap shows its own fee.
- Bob needs spendable money in two separate outputs, or the escrow funding waits for the change of the fee funding.
- If Bob's counter claim is undone by a reorg after the secret is out, the swap is exposed as before, and the fee goes with whoever takes the notes.
