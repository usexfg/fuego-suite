# Swap fees and daemon integration for note-split escrow (1.11.00)

**Status:** spec, 2026-12-22. Builds on [`2026-12-18-swap-escrow-option-a.md`](2026-12-18-swap-escrow-option-a.md) (keys, signatures, messages) and [`2026-12-22-v11-output-format-and-decoys.md`](2026-12-22-v11-output-format-and-decoys.md). Where this file differs from the option A spec, this file wins.

**Owner decisions it carries:** both sides pay 1%, as privately as possible (2026-12-20); the initiator prepays both and the claimant repays through the swap quote (2026-12-18); escrow types are gone before v11 (2026-12-09); swaps are live at v11 (2026-12-16).

Bob funds the XFG side and holds the adaptor secret. Alice locks the counter-chain side and claims the XFG.

## 1. Who pays what

- `E` is the XFG amount in escrow. The protocol fee is `2 * E * SWAP_FEE_RATE_BPS / 10000`, exactly 2% of `E`.
- Bob pays all of it through tag 0x1D.
- Alice repays her 1% on the counter chain. The amount she locks is `C + ceil(C / 100)`, where `C` is the price agreed for `E` before fees.
- Both daemons compute the same lock amount from `C`. Every quote shows `C`, the fee part and the total.
- Nothing on either chain shows a repayment.

## 2. Why the fee needs hiding

Note amounts are public at v11 and the fee is a fixed share. A fee paid for one swap gives away `E` exactly. An observer can then look for a transaction near that time whose notes contain the note split of `E`. That finds the funding transaction. Three rules answer this.

### 2.1 Round swap sizes
`E` has at most two significant decimal digits (1200, 350 and 0.47 are allowed, 1234.5 is not) and is at least the smallest note.
- Many swaps then share one size, one fee and one note split.
- A swap below 1,000 XFG needs at most 8 notes and one below 10,000 XFG at most 13, so there are fewer signing rounds and smaller claims. The cap of 32 notes stays and limits a swap to 32,000 XFG.
- An offer with another size is refused, and the error names the nearest allowed sizes below and above.

### 2.2 Batched payment
One 0x1D payment covers up to 64 swaps of one Bob.
- Tree of fixed depth 6. Leaf hash: `H("fuego-swap-fee-leaf-v1" | feeId | le64(fee) | salt)`. Node hash: `H("fuego-swap-fee-node-v1" | left hash | le64(left sum) | right hash | le64(right sum))`. Sums use checked addition.
- `feeId = H("fuego-swap-fee-id-v1" | swapId)`. It never appears on chain, and it differs from the note binding that a unilateral refund publishes.
- Unused positions hold leaves with fee 0, a random id and a random salt. Positions are shuffled with the system random source.
- The on-chain binding is `H("fuego-swap-fee-root-v1" | network id | root hash | le64(root sum))`. The on-chain amount equals the root sum.

### 2.3 No added wait
- A swap joins the open batch when its funding transaction is broadcast.
- The batch closes when its oldest member is within `FEE_CONFIRMATIONS + 1` blocks of the depth Alice waits for on the funding transaction. It also closes when it is full.
- Alice waits for that depth anyway, so batching adds no delay.
- `FEE_CONFIRMATIONS` is 2. A reorg that drops the fee costs the protocol, not Alice.

## 3. Proof to Alice

New peer message 26, `FEE_PROOF`: fee transaction hash, leaf position, salt, and six siblings (hash and sum). Alice locks the counter chain only when all of these hold:
1. The path rebuilds the binding found in the 0x1D field, and the root sum equals its amount.
2. The leaf carries her own `feeId` and exactly 2% of `E`.
3. The transaction is in a v11 block with `FEE_CONFIRMATIONS` confirmations.

On any doubt she does not lock, and the swap runs into Bob's refund.

## 4. Order of steps

1. Key exchange and adaptor exchange, then `NOTE_TERMS` and `NOTE_KI`.
2. Bob funds the notes through `fund_swap_notes` and sends `ESCROW_FUNDED`.
3. Rings, nonces and Alice's presignatures, as in the option A spec.
4. Bob verifies Alice's presignatures. Only then may the batch that holds this swap be paid. A swap that has not reached this point when the batch closes moves to the next one.
5. Bob sends his presignatures and `FEE_PROOF`.
6. Alice checks presignatures, funding depth and fee proof, then locks the counter chain.
7. Bob claims the counter chain. Alice extracts the secret and claims all notes in one transaction.

## 5. Money safety in the daemon

- **Pay once.** Before `fund_swap_notes` and before `pay_auntpol_fee`, the daemon stores its intent with the note keys or the binding. After a crash it searches the chain and the wallet for that payment before it pays again. If it cannot tell, it stops and asks the operator.
- **Persist before send** for every nonce, presignature, claim and refund, as in section 3.5 of the option A spec. Alice stores her partial responses in the same write that marks the nonce as used, and after a restart resends exactly those bytes.
- **Refund** only at or after the refund height, only for notes whose key image is unspent, and never after Bob has claimed the counter chain.
- **Bob claims the counter chain only while Alice still has time** to claim the XFG before the refund height, by the existing `claimRunwayBlocks` margin.
- **Reorg.** If the funding transaction, a ring member or the fee transaction leaves the chain before Alice locks, she waits again from zero.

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
- If Alice stops after the fee is paid, Bob loses the 2%.
- A batch with one swap still shows that swap's size. Round sizes make the size common, not secret.
- Each taker sees the partial sums on its own path, without the swaps they belong to.
