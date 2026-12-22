---
name: hearth-notes
description: Fuego's Hearth Notes, the planned bearer form of a HEAT Certificate of Deposit (CD). Holds the definition, the maturity-class model, pricing, privacy limits, what exists in code and what does not, rules any design must keep, and the claims that are safe to publish. Use it whenever someone mentions Hearth Notes, Hearthnotes, bearer bonds, bearer CDs, tokenized CDs, selling or transferring a CD, a secondary CD market, maturity buckets, epoch buckets, a HEAT yield curve, or CDs as collateral (Kiln Credit), and before writing v12 CD rules, docs, site copy or pitches that touch any of these, even when the name "Hearth Note" is not used.
---

# Hearth Notes

A Hearth Note is a HEAT CD that can change owner before maturity. Whoever holds the owner secret holds the principal and the yield. Consensus enforces lock, maturity and payout. There is no issuer who can refuse to pay.

## Status first

Nothing of this is built. State that whenever you describe Hearth Notes, because readers otherwise take a design for a product.

| Item | State |
|------|-------|
| CDs | Open at v12. Blocks enforce four amounts (8, 80, 800, 8,000 HEAT) and four terms (6, 18, 36, 72 epochs: about 30, 90, 180, 360 days) |
| Moving a CD | Not allowed. Owner decision of 2026-12-22: CDs stay with their owner until Hearth Notes ship. The consensus rule is in progress; check that it is in the code |
| Hearth Notes | Planned for a later version. No date, no spec, no code |
| Kiln Credit (notes as collateral) | An idea. Nothing in the repository |

Check `docs/V12_LAUNCH_TODO.md`, section 8 of `docs/plans/2026-12-22-positions-and-pq-signatures.md` and `src/CryptoNoteConfig.h` before you repeat this table. It ages.

## What it is, in finance terms

**Bearer instrument** is the accurate term. "Bond" is shorthand for "fixed maturity, pays yield".

| | Bond | Hearth Note |
|---|------|-------------|
| Backed by | The issuer's promise, courts, collateral | HEAT locked under consensus rules |
| Can the payer default? | Yes | There is no payer. The principal is already locked |
| Income | Usually a fixed coupon | A variable share of protocol fees |
| Ownership | A register or custodian | Knowledge of a secret |

The nearest old equivalent is a gold certificate: paper that stood for metal in a vault. Here the vault is the chain, and the holder can check it.

No issuer risk does not mean no risk. Name what remains:

- **Yield varies.** It comes from fees people paid. The floor is about 0.8% a year (`CD_YIELD_FLOOR_RATE`) and holds only while the Bonus Vault can pay it.
- **HEAT can miss its target.** The note returns HEAT, not dollars or purchasing power.
- **Code risk.** A consensus bug takes the place of a defaulting issuer.
- **Price risk.** Selling early means taking the market price, and there may be no buyer.
- **Bearer risk.** A lost secret is a lost note. A stolen secret is a stolen note. Nobody can reverse either.

## Maturity classes

A market needs many identical notes. If every CD ended on its own date, every CD would be a different asset, and its end date would also be a fingerprint.

So holders choose a **maturity date from a shared schedule**, not a private countdown. Treasury bills work the same way: buyers pick an issue that matures on a set day.

Two notes are interchangeable only when all of these match:

1. amount
2. maturity epoch
3. start epoch, because the yield earned so far depends on it

Point 3 is easy to miss. Two notes that mature together but started apart have earned different yield, so they are worth different sums. Matching maturity alone does not make them fungible.

The number of live classes decides liquidity and privacy. With terms of 6, 18, 36 and 72 epochs:

| Start allowed | Start and term pairs live at once | Times 4 amounts |
|---------------|-----------------------------------|-----------------|
| Every epoch (5 days) | up to 132 | 528 |
| Every 6 epochs (30 days) | up to 22 | 88 |

Fewer classes give deeper markets and larger crowds. The cost is a wait of up to 30 days before a CD starts to earn.

There is no wrapping step and no "off-spec" CD. Since v12 blocks accept only standard amounts and terms, every CD is born in a class.

## Pricing

`price = (principal + yield expected at maturity) / (1 + r × days_left / 360)`

- Notes of one class have one fair price. They have the same time left.
- Across classes, a nearer maturity has a smaller discount. Plotting `r` against maturity gives the HEAT yield curve.
- Example: 800 HEAT, 90 days left, buyers want 5% a year, no yield counted: 800 / 1.0125 = 790.12 HEAT. Expected yield raises that.
- Yield at maturity is an estimate until it is earned. Show it as one.

## Privacy: what holds and what does not

- A class is a crowd, and only as large as the number of notes in it. Quote a real count from the chain, never "thousands".
- Amount, start and term are public. Who funded a note is hidden in a ring of 8, which a quantum computer could open later.
- **Claims name the note they close.** Post-quantum signatures (SLH-DSA) have no ring form, so opening and closing are publicly linked. A sale built the same way would link old owner and new owner's notes, though not their identities.
- Hiding which note moved needs the later STARK proof. Do not promise "untraceable notes" or "ring signatures over a bucket" before it exists.

## Rules any design must keep

Each one closes a way to lose or create money.

1. **A sale happens on chain.** Handing over the secret is not a sale: the seller still has a copy and can claim first. A transfer must retire the old secret and create an owner only the buyer knows.
2. **Payment and note move in one transaction**, or either side can cheat. The v11 claim format allows one position input and nothing else, so a sale needs its own transaction format.
3. **Transfer changes the owner only.** Amount, start and maturity carry over exactly. The retired transfer input (tag 0x8, `TransactionInputCommitmentTransfer`) does not meet this rule. Do not revive it.
4. **No early exit.** A transfer never releases HEAT before maturity, by any path.
5. **Yield is counted once,** from the original start, and paid at maturity to the holder at that time.
6. **Yield comes only from fees paid.** Never from inflation, burned value or the CD creation fee (see `AGENTS.md`).
7. **Post-quantum from the start:** hash commitments and scheme 2 (SLH-DSA), like every position since v11.
8. **Supply totals stay equal** through transfer, claim, block reversal and cache rebuild. Test all four.
9. **A new rule needs a fork height** and a review with the `fuego-guardian` skill.

## Decisions still open

Bring these to the owner. Do not settle them silently.

- **Start schedule.** Every epoch or every 6 epochs? Decide it before the v12 CD rules are final, because CDs opened before then keep their class for up to 72 epochs. Recommended: every 6.
- **Conversion.** Do CDs opened at v12 become transferable when Hearth Notes ship? Recommended: yes, same commitment format, no action by the holder.
- **Market.** Hearth call auction per class, or direct sales? 88 thin books are worse than one good one.
- **Transfer fee**, and where it goes. A fee someone paid can fund yield.
- **Collateral.** Kiln Credit needs its own rules for liquidation and price source.

## Writing about Hearth Notes

| Avoid | Write | Why |
|-------|-------|-----|
| "Risk-free", "better than a bond" | "No issuer to default" | The risks above remain |
| "A pre-defined slice of future output" | "A variable share of protocol fees" | The share is not fixed |
| "Guaranteed yield" | "A floor of about 0.8% a year while the Bonus Vault can pay it" | The vault can run low |
| "Invisible to chain analysis" | "Shares its class with N others" | The link between open and close is public |
| "Impossible to copy" | "Enforced by consensus, not by a contract" | Others can fork the code |
| "Buy a Hearth Note" | "Planned" | It does not exist |

Transferable instruments that pay yield are regulated as securities in many places, whatever they are called. Flag public copy, listings and "bond" wording for legal review.

## Before you hand over work on this

- Does it say that Hearth Notes are planned?
- Are amounts, terms and heights read from the code today?
- Does every fungibility claim include the start epoch?
- Does a design state how the old owner loses the note?
- Are open decisions listed as open?
