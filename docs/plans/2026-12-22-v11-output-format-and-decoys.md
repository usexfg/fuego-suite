# v11 output format, ring decoys at launch, and post-quantum readiness

**Status:** spec, 2026-12-22. Section 7 lists what still needs an owner decision. Read [`v11-release-charter.md`](v11-release-charter.md) first. Background: [`2026-12-08-pq-public-amount-binned-notes.md`](2026-12-08-pq-public-amount-binned-notes.md).

## 1. What v11 can and cannot promise

- v11 is **ready for** post-quantum spends. It is **not** quantum safe. Every v11 spend is still authorized by an Ed25519 key, so a quantum computer could take any v11 coin.
- Supply is safe at v11. Amounts are public, so no broken proof can create coins unseen.
- Closing the theft risk takes a post-quantum spend type. No such type is implemented. It arrives in a later version.
- The goal here: when that type arrives, nothing v11 put on chain has to be removed or redone.

## 2. Findings (read in code at 64fd24ef; F1 and F2 also executed)

| # | Finding | Evidence | Severity |
|---|---|---|---|
| F1 | Every HEAT, CD and LP output carries 288 bytes that no code sets or checks: `amountCommitment` and `amountProof` in `TransactionOutputCommitment`. Their content has no meaning and links outputs. | Probe on the end-to-end wallet harness: 27 of 27 outputs held 190 to 216 nonzero bytes. All ten notes of one mint held identical bytes. | CRITICAL before v11 |
| F2 | LP shares cannot be withdrawn on mainnet. A withdrawal is a ring spend of the exact share amount. The mainnet pool requires a ring of 8, and an exact share amount has one output. | Probe: the LP position was 692,876,964 shares with one output and a ring of 1. Mainnet minimum ring is 8, testnet 0. `Core.cpp:341` has no exemption. | CRITICAL before v11 |
| F3 | CDs have the same defect at v12: `followsNoteRule` lets them keep exact amounts. | Read only | HIGH, v12 |
| F4 | No HEAT note exists before v11, so the first HEAT holders cannot fill a ring of 8. Their sends fail. | Read only | HIGH |
| F5 | The minimum ring is a pool rule only. A miner can include a ring of 1, which weakens other users' rings. | `check_tx_mixin`, `!keeped_by_block` | MEDIUM |
| F6 | Limit orders, order stops, LP records and swap refunds have no signature-scheme byte. | `TransactionExtra.h`, `CryptoNote.h` | HIGH for section 1 |
| F7 | Order keys derive from the wallet spend key, not the seed. Whoever recovers the spend key recovers them all. | `deriveLimitOrderKeys` | MEDIUM |

F1 also links transactions: notes built by one wallet process share address bytes. In walletd, a network service, the published addresses weaken the memory protections an attacker would have to beat.

Mainnet has never held a commitment output, so F1, F2 and F6 can be fixed with no migration. After 1,111,111 they cannot.

## 3. Output and position format at v11

### 3.1 HEAT note
- New output, tag `0x8`: `scheme (1 byte) | key (32 bytes) | term (varint)`. No Pedersen commitment and no proof.
- Scheme 1 is today's one-time Ed25519 key. Any other value is refused at v11, in parsing, pool, template and block.
- Tag `0x4` outputs are refused from v11. Below v11 the 1.10.13 rules stay as they are.
- Saves 287 bytes per note.

### 3.2 Positions: LP shares and limit orders now, CDs at v12
A position is public state with an exact amount. A ring adds no privacy when the amount is unique. It is owned by a key and leaves the ring system.
- Create: the record stores `scheme` and `ownerHash = H(domain | scheme | ownerPublicKey)`.
- Claim: `positionId | scheme | ownerPublicKey | signature`, with public key and signature length-prefixed, so a larger post-quantum key and signature fit the same record.
- The signature covers the domain, network id, position id, amount taken and the hash of all outputs.
- A partial LP withdrawal leaves the rest under a fresh `ownerHash`.
- One shared type serves LP and limit orders. Pushing and popping a block restores every record exactly.
- Owner keys derive from the 26-word seed when the wallet has one, else from the spend key (F7).

### 3.3 Swap refund input
Input `0x9` gains a scheme byte ahead of `refundKey`. The note tweak commits to it.

### 3.4 Types removed from v11 blocks
Unified (`0x5`), order (`0x6`) and old swap escrow (`0x7`, input `0x6`) are refused at v11 and were never used on mainnet. Tests cover each refusal. Code removal follows once 1.10.13 parity tests pass without them.

## 4. Decoys at launch

### 4.1 XFG notes
- v11 note amounts are 1 and 3 times a power of ten. Old wallets already make those amounts, so old outputs serve as decoys from the first v11 block.
- The count per amount on mainnet is **not known**. `fuego-chainscan` gains a census: outputs per note amount, total and mature.
- Any amount under 64 mature outputs gets filled before the fork. Version 10 accepts these outputs today, so filling can start now, from many wallets, spread over weeks.
- Swap escrow notes are XFG notes. They use this same pool and need no seeding.

### 4.2 HEAT notes
HEAT starts at zero, so timing and shape matter.
1. At launch wallets make only the seven notes from 0.01 to 10 HEAT. Larger amounts repeat the 10 HEAT note. The 30, 100 and 300 notes open one by one, when the node counts 64 mature notes of the next size down and the wallet can fill the ring.
2. Every mint is split into at least 16 notes, favouring the thinnest amounts. Ordinary use then builds the pool.
3. Seeding batch: 64 notes of each of the seven amounts is 924 HEAT, about 7,470 XFG burned at 8 XFG per HEAT with the 1% premium. Split across 16 minters, each mints 4 of each note, about 467 XFG.
4. The wallet holds a HEAT send until 32 mature notes from at least 8 transactions exist for each amount it spends. It shows the count instead of failing.

Seeding all ten amounts would take 28,444 HEAT, about 230,000 XFG. The Hearth pool opens with 1,000 HEAT, so that much could not be sold back. Rule 1 avoids it.

### 4.3 Limits
- Whoever makes the seed notes can rule out their own notes in other people's rings. One person seeding everything gives no privacy from that person. Hence 16 independent minters.
- Seed notes that never move look like seed notes. Minters must spend some of them over the following weeks.
- A ring of 8 is small. Seeding makes sends possible. Volume is what makes them private.

### 4.4 Ring minimum as a block rule
From v11 a block may include a ring only if its size is at least the smaller of 8 and the number of eligible outputs of that amount. This closes F5. It also frees old XFG outputs whose amount has fewer than 8 outputs, at the cost of a weak ring for those spends.

## 5. Seeds
- A 25-word seed is the spend key. A quantum attacker who recovers the key owns everything the seed owns, and no later proof can tell the two apart.
- A 26-word seed is hashed into the keys. Its owner can later prove knowledge of the seed, which the attacker cannot. Those coins can be rescued by a later version.
- New wallets should therefore use the 26-word seed by default from 1.11.00. Existing wallets keep working. Their owners are told that moving coins to a 26-word wallet is what makes them rescuable.

## 6. Work order
1. Output tag `0x8`, refusal of `0x4`, wallets and indexes (3.1). Test: serialized outputs hold no byte the code did not set.
2. Position records for LP and limit orders (3.2). Test: add and remove liquidity under **mainnet** ring rules.
3. Swap refund scheme byte (3.3), refused types (3.4).
4. Ring minimum as a block rule (4.4).
5. Wallet note policy, mint splitting and send hold (4.2).
6. Chainscan census (4.1).
7. Seed default (section 5).
8. Testnet reset with a second test network that uses mainnet ring rules. F2 passed every test because testnet allows a ring of 1.

Each step: Sonnet thread, mutation-proven tests, signed changelog row, guardian pass before push.

## 7. Owner decisions needed
1. Positions leave the ring system (3.2). Without it, LP deposits are stuck on mainnet.
2. The 26-word seed becomes the default (section 5).
3. The ring minimum rule (4.4).
4. Who the 16 or more seed minters are.
