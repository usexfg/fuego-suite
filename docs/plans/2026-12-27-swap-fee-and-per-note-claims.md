# Swap protocol fee and per-note claims (v11 note escrow)

Base: `claude/v11-note-escrow-daemon` at a18a37b8. Branch: `claude/v11-swap-fee`.
Scope: `src/SwapDaemon`, its tests, `scripts/testnet-note-escrow.sh`, docs, `CHANGELOG.agent.md`.
No change in `src/CryptoNoteCore`, `src/crypto` or `CryptoNoteConfig.h`. If one is needed, stop and report.

## Money rules (owner decisions)

1. A completed swap pays exactly one protocol fee: 2% of the XFG amount, through one `TX_EXTRA_AUNTPOL_FEE` (0x1D) transaction.
2. Each side bears 1%.
3. A swap that fails or is refunded pays no protocol fee.
4. Every swap note is claimed in its own transaction.
5. Swap sizes are round: at most two significant digits. No random variation.

## Design

Bob sells XFG, funds the escrow and knows t. Alice locks the counterparty coin (CTR) and receives XFG. X is the XFG amount in atomic units, C the quoted CTR amount.

**Fee notes.** Bob funds the swap notes `split(X)` and then the fee notes: `split(2 * feeEach)` followed by one 0.001 XFG note for the network fee, with `feeEach = X / 100`. They use the same joint keys, key images, rings, nonces and refund terms as the swap notes. Both daemons compute the list from X alone; `acceptTerms` refuses any other list, order or total.

**Spend groups.** The escrow is spent by a fixed list of transactions, each signed jointly in advance:
- one claim per swap note: one input, paid to Alice's payout address, network fee taken from that note;
- one fee transaction: all fee notes as inputs, no outputs, extra holds a 0x1D tag of exactly `2 * feeEach` with `binding = H("fuego-swap-fee-v1" || swapId)`.

A presignature covers the prefix hash of its own transaction, so neither side can redirect a fee note. A fee note has two possible spends: the gateway, or Bob's refund from the refund height.

**Who sends the fee.** Either side can complete it once t is known.
- Alice sends it after her claims are saved and relayed.
- Bob sends it only after his CTR claim has the pair's full confirmation count. A completed fee signature reveals t to Alice, so an earlier send would let her claim the XFG while Bob's CTR claim can still fail.
- Both build the same prefix and key images. A fee transaction refused because its images are spent counts as paid only after the node shows those images spent.

**Each side bears 1%.** Bob pays X plus 2%. Alice locks `C + ceil(C / 100)`. The quote C stays the price that the live rate check and the UI use; the lock amount is what adapters lock and verify.

**Not enforceable.** Two modified daemons that agree with each other can skip the fee, as they could by trading outside swapd. One modified side cannot stop the other from paying it.

## Rules the code must hold

- R1. Claim transactions of one swap share no public data. `swapClaimTxKey` takes the group index in its preimage; today it derives one key per swap, and reusing it would publish the same transaction key on every claim.
- R2. Every group has its own nonce per input. Changing any group's skeleton after a nonce is consumed starts a new session number, as today.
- R3. Alice locks CTR only when every presignature of every group, fee group included, is accepted.
- R4. Bob never refunds any note, fee notes included, once his CTR claim may be out (`refundHold` as today). Claims take notes one by one, so a refund covers every note still unspent, is replaced when a claim takes one of its notes, and is complete only when no note is left.
- R5. Alice sends all claims at once when fewer than `urgent claim` blocks remain to the refund height. Before that she sends them in random order, each delayed by 0 to 5 blocks. All are saved before the first is sent.
- R6. A swap is final only when every claim and the fee transaction are confirmed. A swap waiting only for its fee keeps its record, blocks nothing else, and relays on every tick.
- R7. A size is accepted when it has at most two significant digits, is at least 1 XFG, and its swap and fee notes together number at most `MAX_SWAP_NOTES`. Both sides check. At 1 XFG and above the smallest note is 0.001 XFG, so no note is too small to pay its own way.
- R8. Funding still refuses when any note amount, fee notes included, has fewer than `RING_DECOYS` decoys.
- R9. No adaptor secret, nonce secret or swap key in logs or in plaintext on disk.

## Tasks

One commit per task. Each has a test and a mutation run: break the change, see the test fail, restore, see it pass. Commit messages end with "OKOC gates applied." and carry no co-author or session lines. No em dashes, no stubs.

| # | Task | Files | Success check | Mutations |
|---|------|-------|---------------|-----------|
| 0 | Prove on the chain harness that a v11 transaction with note inputs, no outputs and a 0x1D tag passes the pool and a block, moves `getCurrentEpochAuntPolFees` by the tag amount and pays the miner the 0.001 note. If it is refused, stop and report | `note_escrow_live.cpp` or a swap test using the core harness | the counter moves by exactly the tag amount | tag amount one unit above the surplus is refused |
| 1 | `quoteSwapFees` (restore from f2cf89f8 and adapt), `planSwapNotes` returns swap notes and fee notes, size rule R7, `counterToLock` | `SwapNoteEscrow.*` | table test over every two-digit size from 1 to 9900 XFG, overflow cases | floor instead of ceil for CTR; fee on one side only; three-digit size accepted |
| 2 | Spend groups in `NoteSwapSession`: one context, skeleton, transaction key and challenge per group | `NoteSwapSession.*`, `SwapNoteEscrow.*` | for 1, 2, 7 and 23 notes every claim verifies alone; no two claims share a public key, output key or ring response | group index left out of the key preimage; two groups sharing a prefix |
| 3 | Fee group and its 0x1D transaction, presigned by both sides | same | a changed amount, binding, input or added output makes the peer refuse the presignature | drop the fee group from `allPeerPresigsAccepted`; pay 1% |
| 4 | Storage: per-group transaction hex, id and state. Peer protocol 4 to 5. Legacy records still load | `SwapTypes.h`, database, `SwapPeerProtocol.*` | round trip, old record, protocol 4 peer refused | one group's hex not saved |
| 5 | Driver: claims (R5), fee send for both sides, final state (R6), refund covers all notes (R4). `swapFeeSatisfied` removed | `NoteEscrowDriver.*`, ports | fault injection below | Bob sends the fee before his CTR claim is buried; swap closes with the fee unpaid; claims all sent late |
| 6 | CTR lock amount: `ctrQuoted` kept beside the lock amount, both bound in the key exchange, every adapter locks and verifies the lock amount, `initiate` reserves 2% plus the fee note, AFK path included | `SwapDaemon.cpp`, `main.cpp`, `RpcServer.cpp`, peer messages | Alice's lock equals C plus ceil(1%); rate check uses C | adapter given C; peer sends another quote |
| 7 | Live script: a completed swap raises both nodes' epoch AuntPoL counter by exactly 2% once; a refunded swap leaves it unchanged; Alice receives X minus her claim network fees | `testnet-note-escrow.sh`, `note_escrow_live.cpp` | the script's own assertions | fee sent twice; fee sent on refund |
| 8 | Docs: remove "swapd does not pay this fee" from `AGENTS.md`, `README.md` and the fee pages; user pages show the 1% on each side | docs | `python3 tests/docs/test_docs_fee*.py` as CI runs it | none |

**Fault injection (task 5).** Crash before and after every save, call and send; either side silent; reorgs; either side never sending the fee. In every run: at most one funding call; XFG goes to exactly one party or stays refundable by Bob; the fee is paid exactly once when Bob's CTR claim confirmed and never otherwise; no CTR lock when a gate condition fails.

## Defaults the owner can change

Minimum swap 1 XFG. Claim spread 0 to 5 blocks. Network fees: Alice pays those of her claims, Bob pays the fee transaction's 0.001 XFG.
