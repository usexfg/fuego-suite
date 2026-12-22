# Positions, post-quantum signatures and private withdrawals

**Status:** spec, 2026-12-22. Replaces section 3.2 of [`2026-12-22-v11-output-format-and-decoys.md`](2026-12-22-v11-output-format-and-decoys.md).

**Owner decisions (2026-12-22):** LP deposits leave the ring system. LP deposits and limit orders are claimed with SLH-DSA at v11. LP deposits come in standard sizes. Each deposit is prepared for hidden withdrawals. New wallets use the 26-word seed. The v12 height of 2,000,000 is a placeholder. Everything from v11 on is post-quantum, or prepared for it.

A **position** is value the chain holds for one owner: an LP deposit or a limit order at v11, a CD or an alias at v12.

## 1. What is private and what is not

- Private: which coins funded a position (rings of 8), who owns it, and which positions share an owner.
- Public: its amount, when it opened, when it closed, and that both events belong to the same position. Section 7 removes that last link.
- The funding rings can be opened by a quantum computer later. Nothing in v11 prevents that.

## 2. Commitment

- `spentTag = H("fuego-position-tag-v1" | positionSecret)`
- `commitment = H("fuego-position-v1" | networkId | kind | scheme | ownerPublicKey | spentTag)`
- Only `kind`, `scheme` and `commitment` go on chain when a position opens. The tag costs no extra bytes until the claim.
- The commitment is the position's id. A second position with the same commitment is refused.
- `positionSecret = H("fuego-position-secret-v1" | positionRoot | firstKeyImage)`, where `firstKeyImage` is the first ring input of the opening transaction. A wallet restored from its seed finds its positions by rescanning.
- `positionRoot` comes from the 26-word seed. A wallet without one derives it from the spend key. Such a wallet is told that its positions are not quantum-safe, because its spend key can be recovered from its addresses.
- The SLH-DSA key pair is generated from `positionSecret` with separate domain tags for each seed value.

## 3. Claim

- New input, tag `0xa`: `kind | commitment | scheme | ownerPublicKey | spentTag`. The signature sits with the other input signatures, outside the transaction prefix.
- The signature covers the transaction prefix hash, so it covers outputs, extra field and transaction public key. **This fixes a defect:** today's limit-order withdrawal signs only the outputs. Anyone can move that claim into another transaction with a different transaction public key, and the owner's wallet then does not recognize the payout.
- A claim transaction has one claim input and no other input. It pays its fee from the payout. No ring ties it to the owner's other coins.
- A transaction opens at most one position and claims at most one.
- `spentTag` joins a chain-wide set. A tag can appear once, for every kind and every later claim type.
- An order stop keeps its own record. It reveals key and tag, and signs a separate domain with the order id. Replaying it only stops the same order.

## 4. Signature scheme

- Scheme 2 is SLH-DSA-SHAKE-128s from FIPS 205: public key 32 bytes, signature 7,856 bytes. It relies on hash functions only, and signing twice with one key is safe.
- Positions accept scheme 2 only. Scheme 1 stays the scheme of notes. Any other value is refused in parsing, pool, template and block.
- Candidate: [slhdsa-c](https://github.com/pq-code-package/slhdsa-c) at commit `4d41884ab277ad7511fdc54123744a565b79b9a1`, plain C, no dependencies, MIT, ISC or Apache-2.0 licence.
- **Its authors do not recommend it for production yet.** Activation needs either their first stable release or an outside review of the pinned code. Until then it stays a v11 candidate.
- Checked on 2026-12-22: all 1,248 NIST ACVP cases pass, and the independent Python package `slh-dsa` 0.2.5 accepts 4 of 4 of its signatures and refuses damaged ones. Measured on a busy build machine: key generation about 0.13 s, signing 1.0 to 1.5 s, verification 0.9 to 1.9 ms.
- The code lives in the tree under `external/`, pinned by commit. It never links to a system library, because a library update must not change a verdict.
- It has to pass the NIST test vectors for key generation, signing and verification, and agree with a second independent implementation on random and damaged inputs.
- Signing uses the hedged mode with system randomness. Secrets are wiped after use.
- Verification cost is measured. The fee floor for a claim has to make a flood of claims cost at least as much per millisecond of checking as ring spends do.

## 5. Standard LP sizes

- An LP position holds 1 or 3 times a power of ten shares. Blocks refuse any other size.
- The wallet splits a larger deposit into several positions, one transaction each, with random delays. It shows how much stays undeposited.
- A position is claimed whole. Partial withdrawal means claiming some of the positions.
- Pool ratios move between building and mining. Excess keeps today's treatment. The thread reports how large it gets and who receives it.

## 6. Limit orders

- `addressHash` becomes the commitment of section 2. The order id becomes the commitment.
- Withdrawals use the claim input of section 3. Order amounts stay free, because a size limit would hurt price discovery. An order is therefore easier to recognize than an LP position.

## 7. Hidden withdrawals and ordinary coins, later version

- One hash-based proof system (STARK) serves three uses: withdrawing one position among all of its class, spending XFG and HEAT notes, and rescuing coins that belong to a 26-word seed.
- A proof shows that some commitment in the class is known, reveals its `spentTag`, and binds to the transaction prefix. Sections 2 and 3 already fix every value this needs.
- Nothing of this exists. It needs its own design, implementation and outside audit. It is not promised for v11.

## 8. v12: CDs and aliases

- **CDs:** blocks enforce four amounts (8, 80, 800, 8,000 HEAT) and four terms (6, 18, 36, 72 epochs). Today blocks accept any term in that range, and only one wallet checks amounts. A CD starts only at an epoch number that is a multiple of 6 (every 30 days). All CDs opened between two starts begin together at the next one, earn nothing while they wait, and count their term from it, so equal CDs also earn and mature equally. Consensus computes the interest; no wallet declares it. Claims follow section 3.
- **CDs stay with their owner until maturity** (owner decision 2026-12-22). From v11 the commitment transfer input (tag 0x8) is refused in the pool, the template and blocks; the wire type stays so old blocks parse. The CD offer relay and the swap TUI's CD market are off. Hearth Notes are planned for a later version, with no date.
- **Aliases:** a registration publishes the owner's full subaddress. A quantum computer can compute the view key from it, then the subaddress spend key, then the wallet's main spend key. Alias addresses therefore use a separate key pair derived from the seed by hashing, with no arithmetic link to the main keys. Transfer and release are signed with SLH-DSA. The record has room for a post-quantum encryption key.

## 9. Swaps

Adaptor signatures have no ready post-quantum replacement. Exposure lasts as long as one swap. A hash-lock variant would be visible on both chains and is safe only when the other coin is.

## 10. Work order and tests

1. SLH-DSA in the tree, with vectors, cross-check, timing, and builds on every CI platform.
2. Commitment, tag set and claim input, in consensus, pool, template, cache, push and pop.
3. LP positions, then limit orders. Remove the old LP output (term marker), the old withdrawal field and its signature code.
4. Both wallets and walletd: open, find after restore, claim, delays. Existing v11 testnet positions are not migrated; the testnet is reset.
5. The 26-word seed becomes the default in `fire_wallet` and `walletd`. It ships only once the GUI and mobile wallets can restore it.

Tests that decide:
- Every test runs with mainnet ring rules (minimum 8).
- A claim copied into another transaction is refused, with any changed output, extra byte or public key.
- One tag twice: in a block, across blocks, in the pool, across a reorg.
- Block pushed and popped, and cache rebuilt: identical state, tag set included.
- Restore from seed finds every open position, and only those.
- Damaged, short, long and empty signatures and keys are refused without a crash.
- No supply change: pool reserves plus positions plus notes balance at every height.
- Each rule is proven by mutation.
