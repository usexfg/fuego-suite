# HEAT notes a quantum computer cannot trace: two-part keys

**Status:** design for an owner decision, 2026-12-30. No code. It has to be settled before the 1.11.00 note format is final. Background: [`2026-12-22-v11-output-format-and-decoys.md`](2026-12-22-v11-output-format-and-decoys.md).

## 1. The problem

A HEAT note's key is `P = xG`. A spend reveals the key image `I = x * Hp(P)` and proves that it belongs to one of 8 ring members.

A quantum computer can compute `x` from any `P`. For each ring member it then checks whether `x * Hp(P)` equals `I`. One matches, and the ring is open. It can do this years later to every ring recorded on the chain.

## 2. The change

The key gets a second secret part: `O = xG + yT`. `T` is a fixed point nobody knows the logarithm of: `T = Hp("fuego-note-generator-T-v1")`. The key image stays `I = x * Hp(O)`.

For any ring member `O_i` and any image `I`, some pair `(x_i, y_i)` fits both. So every member explains the image equally well. There is nothing left to compute, whatever the computer.

The signature proves knowledge of both parts for one member without showing which:
- per member three numbers `(c, r, s)` instead of two;
- `L_i = r_i G + s_i T + c_i O_i` and `R_i = r_i Hp(O_i) + c_i I`;
- all `c_i` add up to `H(domain | networkId | prefix hash | ring keys | I | all L_i, R_i)`.

This is today's ring signature (`crypto.cpp`, `generate_ring_signature`) with one more term. The real member's numbers have the same uniform distribution as the others, so the signature does not tell members apart either.

Monero's next protocol gets the same property from a second generator, there with a different membership proof. Its [Carrot specification](https://github.com/jeffro256/carrot), sections 2.1.1 and 9.3, describes what it protects.

## 3. What it protects, and when

| Observer with a quantum computer | Today's keys | Two-part keys | Two-part keys and ML-KEM |
|---|---|---|---|
| Does not know your address | Sees the real spend in every ring | Sees nothing beyond the ring | Same |
| Knows your address | Sees every payment you got and where you spent it | Same as today: it can compute the shared secret, and from it `x` | Cannot link payments to you or see where you spent them |
| Watches notes you send to yourself (change, mint and Hearth proceeds, vault and LP payouts) | Sees them all | Hidden, if the wallet derives them from its seed (section 4) | Same |

Not covered:
- Amounts are public, and so is which transaction paid which notes.
- XFG inputs keep today's keys. A mint shows which XFG paid for it.
- A ring of 8 is still a ring of 8. Timing and co-spending still leak.
- The person who paid you knows which note they paid.

## 4. Key derivation

- Payment: `x' = H("fuego-note-x-v1" | shared secret | index)`, `y = H("fuego-note-y-v1" | shared secret | index)`, `O = B + x'G + yT`. The recipient spends with `x = b + x'` and `y`. Addresses do not change.
- ML-KEM later adds its secret to the shared secret. Nothing in the note changes.
- Notes to yourself: the shared secret is `H("fuego-note-self-v1" | selfRoot | first key image)`, where `selfRoot` comes from the 26-word seed. No sender or address is involved, so knowing the address does not help. A scan tries it only on transactions that spend one of the wallet's own coins or positions.
- A 25-word wallet has no secret beyond its spend key. Its notes to itself get protection only against an observer who does not know its address.

## 5. The price: double spends under a quantum computer

With `P = xG` a note has exactly one key image, for any computer. With `O = xG + yT` that rests on nobody knowing the logarithm of `T`. A quantum computer can find it, and then spend one note many times under different images.

The spend cap that v11 already has bounds this: per HEAT amount, never more spends than notes (`LegacySpendCap`).

| | Today's keys | Two-part keys |
|---|---|---|
| Extra HEAT created | None | None, because of the cap |
| Most that can be stolen | Every unspent note | The same amount |
| Work for the attacker | One computation per note stolen | One computation, once |
| Who loses | The owner of each stolen note | Whoever tries to spend an amount after its cap is used up |
| Can the victims be told apart afterwards | Yes, their image is on the chain | No |

So two-part keys make a theft cheaper and blur who was robbed. That matters for a later rescue of coins by their 26-word seed: it has to happen before an attack, or share the loss.

The remedies are the same for both: vaults for savings, an announced height after which curve keys stop working, and a hash-based spend proof.

## 6. Rules

- HEAT note output (tag `0x8`): new scheme value for two-part keys. If this is adopted, v11 accepts that value only, so all HEAT rings are of one kind.
- A ring never mixes schemes. A one-part member could be tested and ruled out.
- `O` and `I` must be in the prime-order group. `I` must not be the neutral element, or notes with `x = 0` would share an image.
- Two notes with the same `O` in a transaction, a block or the chain: refused, as for today's keys.
- Applies to every HEAT ring spend: send, Hearth sell, LP and order funding, HEAT vault opening.
- Positions and vaults are claimed with SLH-DSA and do not change.
- The spend cap becomes a rule that supply depends on. Its tests are extended first.

## 7. Cost

- 32 more bytes per ring member: 256 bytes per input with 8 members. A HEAT input's signature grows from 512 to 768 bytes.
- One more fixed-point multiplication per member when verifying. Not measured.
- New code: sign and verify, one consensus path, derivation and scanning in both wallet libraries, the GUI and mobile wallets, ledger-style export formats.
- **An outside cryptographer has to review it.** The proof is short and of a known kind, but this exact signature has no published review that we know of.

## 8. Why HEAT now and XFG later

HEAT has no notes before v11. If the first note has a two-part key, there is never an exposed HEAT set. At v12 there would be two sets, and early holders would have to move.

XFG has years of one-part notes, which cannot serve as ring members for new ones. A change there needs a fresh set and a migration at any version, so waiting loses little. Swap notes also use joint keys and pre-signatures built for one-part keys (`docs/plans/2026-12-18-swap-escrow-option-a.md`). They would need a new protocol and a new review.

## 9. Choices

| | A. HEAT two-part keys at v11 | B. Keep one-part keys at v11 | C. Two-part keys at v12 |
|---|---|---|---|
| HEAT rings stay closed to a quantum computer | From the first note | No | From v12 |
| Outside review needed before 1.11.00 | Yes | No | No |
| Risk to the v11 date | The review and new consensus code | None | None |

**Recommendation: A, with a fixed way back.** Build it behind the scheme value. If the outside review is not finished and clean 90 days before the 1.11.00 release, ship B: the format, the wallets and the positions are the same apart from that value. The same review can cover the SLH-DSA code, which needs one too.

## 10. Work order, if adopted

1. Signature with test vectors, plus a second independent implementation that agrees on random and damaged inputs.
2. Spend cap tests: no order of spends, reorgs or rebuilds passes the cap.
3. Consensus rule for scheme, ring, image and duplicate keys, in pool, template and block through one function.
4. Derivation and scanning in the wallet libraries, notes to yourself included. Restore from 26 words finds everything.
5. Outside review of 1 to 4, then guardian pass, then testnet.

Tests that decide: with `log T` known to the test, one note yields two valid spends under different images, and the cap refuses the first spend beyond the number of notes. With all logarithms known to the test, every ring member fits every image.

## 11. Not verified

- The argument in section 2 is this document's own. Nobody outside has checked it.
- No timing or size was measured. The sizes follow from the format.
- How a wallet should tell its owner that an amount's cap is used up is open.
