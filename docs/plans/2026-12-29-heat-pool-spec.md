# HEAT pool: build spec

Opt-in shielded pool, HEAT only, with public limits.

> **SHELVED by the owner, 2026-12-29. Do not build this.** No exception to the post-quantum rule: a HEAT pool waits for the hash-based proof system (STARK). Sections 1, 4, 6, 7 and 11 (limits, fee burn, block and reorg rules, incident plan) carry over to that version. Section 2 (circuit), 5 (sizes and signatures) and 8 (keys) do not.

- Date: 2026-12-29. Status: design, nothing built, not in scope of any release. [`v11-release-charter.md`](https://github.com/usexfg/fuego-suite/blob/claude/v11-pq-package/docs/plans/v11-release-charter.md) wins over this file wherever they disagree.
- Code checked against: fuego-suite `3afe5ebf` (the pinned submodule), spot checks on suite master `b3273b13e`, v11 package branch `claude/v11-pq-package` at `a07c9a0`, fuego-valise `701fb46`, crates `orchard 0.17.0` and `halo2_gadgets 0.6.0`.
- Line numbers are from `3afe5ebf`. Build on the v11 package once it is merged, never on today's master: the package replaces the HEAT output type and several checks named here.
- Needs a hard fork in fuego-suite. It cannot ship as part of V11.
- Labels on numbers: **[fact]** read from code or computed from it, **[start]** a proposed starting value the owner can change, **[measure]** unknown until WP0 measures it.

---

## 1. What it does, and what it does not

**Does**

- Hides sender, receiver and amount for HEAT sent inside the pool. There are no rings and no decoys inside.
- Lets a user mint HEAT, or buy it on Hearth, straight into the pool. That path never needs HEAT decoys.
- Publishes one number anyone can check: how much HEAT is in the pool.
- Refuses any exit that would take that number below zero.

**Does not**

| Claim people will make | Truth |
|---|---|
| "The limit prevents printing" | It prevents printed HEAT from raising total supply. It does not prevent a forger from making fake notes inside the pool. |
| "Depositors are safe" | No. If the proof system breaks, the forger swaps fake notes for real HEAT that other people deposited. The last honest people to leave lose. The most that can be lost is the pool balance, so the cap is the size of the bet. |
| "We would notice" | Not from inside. Fakes are invisible until exits run the pool dry. Zcash cannot prove its own bug went unused for four years. |
| "Entry and exit are private" | No. Amount and time of every entry and exit are public. Only what happens in between is hidden. |
| "It covers LP and limit orders" | No. The v11 package handles those as one-time-key positions. They stay outside the pool. |
| "It is quantum-safe" | No. A quantum computer that breaks elliptic curves could forge notes and drain the pool up to its public count, and read old notes sent to addresses it knows. See section 2. |
| "It is private from day one" | A small cap means few users. Early privacy is weak. The cap and the crowd size pull against each other and there is no way around that. |

Shielded coins can also cost exchange listings. That is a business risk, not a code one.

---

## 2. Decision: use Zcash's current circuit, unmodified

### What happened to Orchard

Orchard, the design recommended for this pool, had a counterfeiting bug from its 2022 launch until June 2026. One missing constraint in elliptic-curve multiplication (`halo2_gadgets::ecc::chip::mul`) let a prover create unlimited coins that nobody could detect. It passed the earlier reviews. It was fixed in `halo2_gadgets 0.5.0`; every older release from 0.2.0 is yanked.

Sources: the `halo2_gadgets` changelog, [BlockSec analysis](https://blocksec.com/blog/web3-security-zcash-orchard-soundness-bug-analysis), [Zcash forum disclosure](https://forum.zcashcommunity.com/t/the-orchard-counterfeiting-vulnerability-and-next-steps/56015).

Zcash then did what this spec copies: closed the old pool to exit-only behind its public count and opened a new pool, Ironwood, in July 2026 ([ZODL](https://zodl.com/ironwood-is-live-on-zcash/)).

### Why it is still the best base

- The fixed circuit has machine-checked soundness proofs in Lean ([zcash/ironwood](https://github.com/zcash/ironwood)), an outside audit in July 2026 ([zkSecurity](https://reports.zksecurity.xyz/reports/zcash-orchard.md)), and an outside attack on the proofs themselves ([zkSecurity](https://reports.zksecurity.xyz/reports/ironwood-fv/)). The status page says the link between the proofs and the production code is still being worked on ([Zakura](https://zakura.com/ironwood/audits/)).
- No home-made circuit would get that much checking.
- Licence is MIT or Apache-2.0. Ship the licence text with the binaries.

### Conflict with the post-quantum rule

The owner's rule of 2026-12-22 is that everything from v11 on is post-quantum, or prepared for it ([positions spec](https://github.com/usexfg/fuego-suite/blob/claude/v11-pq-package/docs/plans/2026-12-22-positions-and-pq-signatures.md)). That spec also plans one hash-based proof system (STARK) for a later version, which could hide HEAT as well. This pool does not meet the rule:

- Its proofs and signatures rest on elliptic curves. No setting changes that.
- What it has: the note format is built so that a later proof could rescue notes from a quantum attacker ("quantum-recoverable" in the crate). Zcash designed that rescue for its own chain. Fuego would have to build and audit one.
- Compared with ordinary v11 HEAT: v11 spends and rings can also be broken by a quantum computer. The pool adds one new risk, unseen forgery, and L1 and L2 bound it to the pool balance.

| Choice | Gain | Cost |
|---|---|---|
| A. Exception for this pool (refused) | Checked cryptography that exists today | Breaks the rule on purpose. A second proof system to maintain until the STARK arrives. |
| **B. Wait for the STARK (owner decision)** | Meets the rule, one proof system | Nothing of it exists. No date, and new cryptography starts with no audit history. |

The owner refused A on 2026-12-29.

### Rejected

| Option | Why not |
|---|---|
| Finish suite's `Unified` hidden-amount outputs | Rings of 8 instead of the whole pool, home-made proofs. The v11 package removes these types. |
| New STARK pool now | Choice B above. The older full-pool plan in `docs/PQ-MIGRATION-PLAN.md` is no longer planned for v12. |
| Older Orchard releases | Counterfeiting bug. |

### Hard rules

1. Pin `orchard = "=0.17.0"` and `halo2_gadgets = "=0.6.0"` with a committed `Cargo.lock`. Never below `orchard 0.14` or `halo2_gadgets 0.5`.
2. Use `BundleVersion::ironwood_v3()` only. `orchard_insecure_v1`, `InsecureV1` and `InsecureUnanchoredBase` must not appear in our code. CI greps for them.
3. **Do not change the circuit, its constants, or its domain strings.** Any change voids the proofs and the audit. Separation from Zcash comes from our own signing hash and key seed (sections 5 and 8).
4. Features: leave `unstable-voting-circuits`, `unstable-frost` and `runtime-precomputation` off. Keep `zeroize` on.

---

## 3. Threat model

| Attacker | Can try | Stopped by |
|---|---|---|
| Proof forger | Fake notes, then exit | Public count, cap, exit limit. **Not** stopped inside the pool. |
| Relay or peer | Swap the pool section for their own | Ring signatures and pool signatures both sign the whole prefix (section 5) |
| Miner | Reorder, censor | Nullifiers, per-block state. Censorship is **not** stopped. |
| Spammer | Expensive proofs | Cheap checks first, action caps, fee, peer penalty (section 7) |
| Whale | Use up the exit limit so others wait | Only with own HEAT in the pool. Can delay others, cannot take funds. |
| Lying remote node | Hide notes, give a wrong tree | Wallet rebuilds the tree and compares the root with the block (section 9) |
| Chain watcher | Match entry to exit | Fixed sizes, delay, whole-pool crowd. Weak while the pool is small. |
| Seed thief | Everything | Not in scope |

---

## 4. Consensus state

New files `src/CryptoNoteCore/HeatPoolState.{h,cpp}`. One record per pool id, so a second pool can open beside a broken first one without redesign.

```cpp
struct HeatPoolState {            // committed in every block from the pool fork
  uint8_t  poolId;                // 1
  uint64_t balance;               // HEAT atomics inside
  uint64_t heatSupply;            // m_heatSupply, which the cap depends on
  uint64_t exitAllowance;         // HEAT that may leave right now
  Crypto::Hash noteRoot;          // tree root after the last block
  uint64_t noteCount;
  Crypto::Hash nullifierDigest;   // d' = cn_fast_hash(d || nullifier), in block order
};
```

- Commit it the way `HearthState` is committed: a domain-separated hash (`"FuegoHeatPoolStateV1"`) appended in `get_block_hashing_blob` (`CryptoNoteFormatUtils.cpp:629`). Each block carries the state **before** the block; `pushBlock` refuses a mismatch, as at `Blockchain.cpp:3950`. `Core.cpp:699` fills the template.
- Node also stores, uncommitted: the nullifier set (grows forever, 32 bytes each), the roots of the last `HEAT_POOL_ANCHOR_WINDOW` blocks, and the tree frontier (opaque bytes from Rust).
- `m_heatSupply` keeps counting **all** HEAT, inside and out. Entry and exit never change it.
- `m_heatSupply` is not committed in blocks today (`HearthState` leaves it out). The cap makes it decide which blocks are valid, so two nodes that disagree on it would split the chain. That is why it is in the struct above. Before relying on it, prove that a normal sync, a cache load and a rebuild from blocks all give the same number.
- Start of life: `balance = 0`, `exitAllowance = HEAT_POOL_EXIT_FLOOR`, `noteRoot` = empty-tree root, which is also the first valid anchor.

### Parameters (`CryptoNoteConfig.h`)

| Name | Value | Note |
|---|---|---|
| `HEAT_POOL_SIZES` | 0.1, 1, 10, 100 HEAT | [start] All four are in both `HEAT_BILL_DENOMINATIONS` and the v11 package's `HEAT_NOTE_DENOMINATIONS`. Fewer sizes, bigger crowd per size. |
| `HEAT_POOL_CAP_BPS` | 500, then 1000 at +16,200 blocks, then 2500 at +65,700 | [start] Percent of `m_heatSupply`: 5%, 10% after 90 days, 25% after a year (180 blocks a day [fact]). |
| `HEAT_POOL_EXIT_BPS_PER_DAY` | 1000 (10% of balance) | [start] |
| `HEAT_POOL_EXIT_FLOOR` | 10 HEAT | [start] Lets a small pool empty. |
| `HEAT_POOL_FEE` | 0.001 HEAT, exact | [start] See section 6. |
| `HEAT_POOL_MIN_ACTIONS` / `MAX_ACTIONS_PER_TX` | 2 / 4 | [start] |
| `HEAT_POOL_MAX_ACTIONS_PER_BLOCK` | 32 | [start] Lower it if WP0 timings say so. |
| `HEAT_POOL_ANCHOR_WINDOW` | 900 blocks (5 days) | [start] |

### The three limits, exactly

All integer maths, `uint128_t` for products, applied per transaction in block order. `in` and `out` exclude the pool fee.

**L1, public count.** Entry: `balance += in`. Exit: `balance -= out + feeHeat`. Refuse if it would go below zero. Zcash has the same rule.

**L2, cap.** Entry is refused if `balance + in > m_heatSupply * capBps(height) / 10000`. Exits and private sends never check the cap, so a falling cap can never trap anyone.

**L3, exit limit.** A bucket that refills each block:

```
capacity      = max(HEAT_POOL_EXIT_FLOOR, balance * EXIT_BPS / 10000)   // balance at block start
block start:    exitAllowance = min(capacity, exitAllowance + ceil(capacity / 180))
exit:           refuse if out > exitAllowance;  exitAllowance -= out
entry:          exitAllowance = min(capacity, exitAllowance + in)
```

Entries give allowance back, so moving HEAT in and out does not burn everyone's allowance.

What L3 costs, stated plainly:

- A full bucket plus a day of refill means up to about **20%** can leave in the first 24 hours, more if others are depositing.
- In a run on the pool, 90% leaves in about **22 days** [fact, at 10% a day]. Honest users wait in that same queue.
- It buys time only if someone is watching. Section 11 covers that.

---

## 5. Transaction format

Pool data cannot go in `tx.extra`: the limit is 4,096 bytes and a two-action proof alone is 7,264 [fact]. Add transaction version 3.

`serialize(TransactionPrefix&)` (`CryptoNoteSerialization.cpp:250`) refuses versions above 2 today. For version 3 it reads, after `extra`:

```
HeatPoolSection            in the prefix, so every signature covers it
  poolId        u8         = 1
  feeHeat       varint     = 0 or HEAT_POOL_FEE
  flags         u8         = 0x07 (spends, outputs, cross-address)
  valueBalance  i64 LE     positive leaves the pool, negative enters
  anchor        32
  actions       varint n, then n * 820 bytes:
                cv_net 32 | nullifier 32 | rk 32 | cmx 32 | epk 32 |
                encCiphertext 580 | outCiphertext 80

HeatPoolAuth               in Transaction, after signatures
  proof         2720 + 2272*n bytes, exact, no length prefix
  spendAuthSigs 64*n
  bindingSig    64
```

Size of the pool part [fact]: **9,137 bytes** for 2 actions, 15,449 for 4.

### Signing hash

```
prefixHash = existing transaction prefix hash (now covers HeatPoolSection)
poolSigHash = BLAKE2b-256(personal "FuegoHeatPoolSig",
                          genesisBlockHash || poolId || prefixHash)
```

Ring signatures sign `prefixHash`; pool signatures sign `poolSigHash`. Neither half can be removed, replaced or replayed on another chain. If the section sat outside the prefix, any relay could keep your HEAT inputs and swap in a pool note paying itself.

### Transaction key: a trap to close

Today `r = Hs(viewSecret || H(tx.inputs))` (`CryptoNoteFormatUtils.cpp:269`, and `deterministic_tx_key` in the wallet SDK). An exit has **no** `tx.inputs`. Every exit by one wallet would then use the same `r`: the same public transaction key links them all, and two exits of the same shape produce the same output key, so the second one can never be spent.

Rule for version 3: `r = Hs(viewSecret || H(tx.inputs) || H(nullifier_1 || ... || nullifier_n))`. Change it in both places and in the scanner path at `TransfersConsumer.cpp:456` in the same work package.

### Six allowed shapes, nothing else

`size` is one of `HEAT_POOL_SIZES`. XFG fee means at least `MINIMUM_FEE`, paid to the miner as today.

| # | Shape | Tag in `extra` | Transparent side | `valueBalance` | Fee |
|---|---|---|---|---|---|
| S1 | Deposit | none | HEAT in = size + HEAT change; XFG in for fee | -size | XFG |
| S2 | Mint into pool | `HeatMintAuth` | XFG in, no HEAT outputs, `heatMinted` = size | -size | XFG |
| S3 | Private send | none | no inputs, no outputs | feeHeat | HEAT |
| S4 | Withdraw | none | no inputs, one HEAT output = size | size + feeHeat | HEAT |
| S5 | Sell from pool | `AmmSwapAuth` direction 1 | no inputs, XFG outputs, `inputAmount` = size | size | XFG, from the proceeds |
| S6 | Buy into pool | `AmmSwapAuth` direction 0 | XFG in, no HEAT outputs, `outputAmount` = size | -size | XFG |

Also required for every version 3 transaction: `unlockTime == 0`; HEAT inputs and outputs are plain HEAT notes (tag `0x8`, scheme 1 in the v11 package), with no CD, LP or swap terms; the package's per-output XFG fee floor applies to every shape that pays XFG; 2 to 4 actions; no other settlement tag. LP, limit orders and CDs stay out of version 1 of the pool.

Fixed sizes are a consensus rule, not wallet advice. One wallet withdrawing 137.4482 HEAT marks its owner for everyone. The price: withdrawing 7 HEAT takes seven transactions, and less than 0.1 HEAT plus the fee cannot leave, only be sent inside.

---

## 6. Balance and fee rules

In `validateSettlement` (`Blockchain.cpp:8300`), map the section onto the existing `AssetFlows`:

```
valueBalance > 0:  flows.heatSource += valueBalance
valueBalance < 0:  flows.heatSink   += -valueBalance
feeHeat      > 0:  flows.heatSink   += feeHeat
```

`settleAssetFlows` already demands exact HEAT balance, so no second balance rule is needed. Negate through `uint64_t`, and refuse `INT64_MIN`.

**S2 needs a change in `HeatMintEngine`.** `scanMintTx` returns false when a mint has no HEAT outputs. Pass in the amount entering the pool and count it as minted output. The burn, price, 1% premium and 8% per-block mint cap rules stay as they are.

**HEAT fee.** AGENTS.md says fees are XFG only, because a visible fee asset reveals the transaction type. Here the type is already visible, and paying XFG would attach an XFG ring to every private send. So S3 and S4 pay a flat HEAT fee.

- **Owner decision 2026-12-29: the fee on private sends is paid in HEAT and burned.** This spec applies the same rule to withdrawals. `balance` and `m_heatSupply` both fall by `feeHeat`. This is the first consensus path that lowers `m_heatSupply` other than a block being undone.
- Miners are paid in XFG only, so they earn nothing from S3 and S4. The default template must reserve space for them (section 7). A miner who edits that out can ignore pool sends, and consensus cannot force them.
- The burn is public: supply falls by exactly 0.001 HEAT per S3 or S4. Show the running total in `getheatpool` and count it in its own audit field, separate from XFG burns.
- The burn never funds yield, AuntPoL or the dev fund.

---

## 7. Validation, mempool, blocks

**Order of checks, cheap first.** A peer must not be able to buy a proof verification with a malformed message.

1. Size, version, exact proof length, action count, flags, fee, allowed shape.
2. `valueBalance` matches the size list; L1, L2, L3.
3. Anchor in window; nullifiers unique in the transaction, the mempool and the chain.
4. Ring signatures on transparent inputs.
5. Pool signatures and proof, in Rust.

A peer that sends a transaction failing step 5 is penalised. Cache successful proofs by full transaction hash so a block does not verify them twice. Caching must never skip steps 2 and 3.

**Code that must change**

| Where | What |
|---|---|
| `Core.cpp` `check_tx_semantic` | Refuses empty `tx.inputs`. Allow it for S3, S4, S5 only. |
| `Core.cpp` `versionsToCheck` | List stops at V11, so the mempool applies V11 rules forever, on master too. Existing bug; fix first. |
| `Core.cpp` `check_tx_fee` | Accept `feeHeat == HEAT_POOL_FEE` in place of the XFG minimum for S3 and S4. |
| `TransactionPool.cpp` | Index pool nullifiers next to `m_spent_key_images`. After each block or reorg, drop transactions whose anchor or nullifier is no longer valid. |
| `fill_block_template` | Sorts by XFG fee and checks each candidate against the tip alone. Add running totals for cap, exit allowance and actions, and reserve half the action limit for S3 and S4. |
| `Blockchain.cpp` `pushBlock`, `pushTransaction` | Connects one transaction at a time, so pool state must advance per transaction and unwind on every failure path. |
| `check_tx_outputs`, `Currency::getTransactionFee`, `getTransactionAllInputsAmount` | Read inputs minus outputs. Audit each caller for version 3. |

**Block budget** [fact, from the starting values]: 32 actions is 16 two-action transactions, 146,192 bytes, 34% of the 430,080-byte full-reward zone. That is 2,880 transactions a day and at most 9.6 GB of chain growth a year. Filling the lane for a day costs a spammer about 2.9 HEAT. That is cheap; the cap on actions is what protects nodes, not the fee.

**Reorgs.** Never undo with arithmetic. Save `{HeatPoolState, frontier, nullifiers added}` for each block, and restore the previous record on pop. Suite's own undo history is limited (`MAX_ROLLBACK_HISTORY`), and past it the node logs that consensus state may diverge. The pool must not copy that: keep records at least as deep, and past that depth rebuild pool state from blocks or refuse the reorg. Never continue on a guess. A rejected epoch-boundary block must leave no entry in `m_epochSnapshots`; the v11 package handles this, keep it. Cover `popBlock`, `popTransactions` on failed blocks, `rollbackBlockchainTo`, `switch_to_alternative_blockchain` and its rollback.

**Storage.** Bump `CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER`. A cache without pool data rebuilds from blocks.

**Checkpoint zone.** `isInCheckpointZone` may skip proofs. It must still update the tree, nullifiers and all limits.

**Rust inside the node.** Suite already builds a Rust static library with cargo (`cross_curve_dleq`, `src/CMakeLists.txt:356`), and `Rpc` links it into fuegod. Two Rust static libraries in one binary can clash on runtime symbols, so build **one** umbrella library exposing both.

```c
int  fuego_heat_pool_check_bundle(section, section_len, auth, auth_len, sighash32);
int  fuego_heat_pool_check_batch(items, count, first_bad_out);
int  fuego_heat_pool_tree_append(frontier, len, cmxs, n, frontier_out, cap, len_out, root_out32);
int  fuego_heat_pool_empty_root(root_out32);
```

- Every function catches panics and returns "refused". A panic that stops the node is a remote kill switch.
- Return codes: valid, invalid, internal error. Internal error stops the node; it must never count as valid or as invalid.
- No secrets and no proving code in fuegod.
- A dependency upgrade is a consensus change. Same review as a fork.

---

## 8. Keys and addresses

- Pool key seed: `BLAKE2b-512(personal "FuegoHeatPoolKey", root)`. `root` comes from the 26-word seed, as `positionRoot` does in the positions spec. A 25-word wallet has only its spend key, so `root` is that key; tell its owner that these notes cannot be rescued from a quantum attacker. Then `SpendingKey::from_zip32_seed(seed, 0x46554547, account)`. The coin type spells "FUEG"; it is not a registered number, and the separate seed already prevents clashes with a Zcash wallet.
- The wallet's existing words restore everything. No new backup.
- Address: the 43-byte raw address in Bech32m, prefix `fheat` (testnet `tfheat`). Normal Fuego addresses cannot receive pool notes. The two must be impossible to confuse in the UI.
- **The existing view key does not see the pool.** A separate 96-byte pool viewing key does. Say so wherever a view key is exported.
- New receiving addresses are free and cannot be linked to each other, unlike today's sub-addresses.
- `SpendingKey` and anything derived from it: loopback only, wiped on vault lock, never logged.

---

## 9. Wallet

All in `fuego_walletd`, using the `orchard` crate directly.

- **Scan:** walletd already reads every block. Try to decrypt every action, keep a `shardtree`, store notes and witnesses in the same atomic batch as the block (see AGENTS.md on sync).
- **Remote nodes can lie.** Rebuild the root from every `cmx` and compare it with `noteRoot` in the next block. A mismatch stops pool sends and shows an error. Ask nodes for whole block ranges only; asking about single notes reveals which are yours.
- **Anchor:** use the root 10 blocks back for every spend, so the anchor does not identify the wallet. New notes are spendable after that.
- **Proof building:** on the user's machine, off the UI thread. Time and memory on phones are unknown [measure]. iOS cannot run walletd until `docs/IOS_WALLETD_FFI_SCOPE.md` is done, so **iOS has no pool until then**.
- **Withdraw plan:** split into fixed sizes, spread over random delays, survive restart. Offer "all now" with a warning.
- **Withdraw only spendable sizes.** The v11 package opens large HEAT notes one size at a time, once 64 mature ones exist. Offer a size only when its note is open, or the user receives a note no ring can spend. Deposits (S1) spend ordinary HEAT notes, so they need full rings too. Minting or buying into the pool does not.
- **Same-day round trips:** warn when a withdrawal has the size and day of the user's own deposit.
- **Memo:** 512 encrypted bytes. Empty by default.
- **RPC:** `heat_pool_status`, `heat_pool_address`, `heat_pool_deposit`, `heat_pool_mint`, `heat_pool_send`, `heat_pool_withdraw`, `heat_pool_swap`, `heat_pool_plan`. Money-moving calls need the walletd auth token from the iOS scope doc first.
- **Default:** offer the pool first for new mints once the cap is at step two. On-chain it always stays optional. Before that, opt-in behind a one-time notice.

Notice text: "HEAT in the pool is private. If the pool's cryptography is ever broken, HEAT in the pool can be stolen and you may not get yours back. Withdrawals can be delayed when many people leave at once."

Screens must show: pool balance and cap, exit room left right now, your HEAT inside and outside as two numbers, and unread as unread, never as zero.

---

## 10. Activation

1. V11 ships and Hearth runs. The pool is not part of it.
2. **The version numbers collide.** V12 is already defined as SILENTFIRE (2,666,666 on master, 2,000,000 as a placeholder in the v11 package) and turns on CDs through `majorVersion >= 12` checks. Versions must rise with height, so a pool fork before that height cannot be "13": it would switch CDs on early. Either the pool takes 12 and SILENTFIRE moves to 13 (13 is marked deprecated; its one remaining use is the highest version the block parser accepts, `CryptoNoteSerialization.cpp:512`), or the V12 height comes down and both ship together. Owner decides before WP2.
3. Testnet first: at least 16,200 mainnet-equivalent blocks, with the attack tests in section 13 run against it.
4. Mainnet height set only after every gate in section 14 passes.
5. Raising a limit later is a hard fork. Lowering one, or closing entries or exits, is a soft fork, which is faster. That is why the caps start low.

Nothing before the fork accepts version 3, so nothing needs migrating.

---

## 11. If it breaks

There is no kill-switch key. A key that can freeze the pool can be stolen or demanded. The tools are the limits and a fast release.

**Watch, from day one:** a public page with balance, cap, exit room, entries and exits per day. Alert the maintainers when exit room stays under 20% for a day, or balance falls 25% in three days. These are signs, not proof. Watch new `orchard`, `halo2_gadgets` and `halo2_proofs` releases daily.

**On a credible report:**

1. Release that closes entries **and** exits (soft fork). Closing only entries lets a forger keep cashing out.
2. Say publicly what is known. Do not say "no funds lost"; it cannot be known.
3. Fix, review outside, then open pool id 2 with an empty tree. Pool 1 becomes exit-only under L1 and L3, new notes disabled.
4. If fakes were cashed out, pool 1 runs dry with honest notes still inside. Those holders lose. There is no way to tell honest notes from fake ones, and no fund covers it. Decide now, not then, whether anything would.

Have the closing release written, tested on testnet and ready before mainnet opens.

---

## 12. Work packages

In order. One package per hand-off. Each ends with tests, a mutation run (break the rule, watch the named test fail, restore), a signed `CHANGELOG.agent.md` entry, and a fuego-guardian pass with no open finding. No stubs, and no package merges to master before section 14.

| WP | Repo | Build | Done when |
|---|---|---|---|
| 0 | outside the repo | Measure `orchard 0.17.0` on a desktop, the weakest node we support and a mid-range Android phone: verify one and a batch of 16, prove 2 and 4 actions, memory, key build time, binary growth. Confirm Rust 1.88 or newer in every build (CI, Docker, flatpak, snap, macOS) and offline builds from vendored crates. | Numbers written into section 4. If a full block takes over 2 seconds to verify on the weakest node, lower the action cap. If phones cannot prove, stop and report. |
| 1 | suite | Fix `versionsToCheck`; settle version numbers (section 10); prove `m_heatSupply` is the same after sync, cache load and rebuild. | Mempool picks V12 rules at V12 in a unit test; three-way `m_heatSupply` test green on a chain with mints, epochs and a reorg. |
| 2 | suite | Umbrella Rust library, C header, CMake, panic safety, fuzz targets. | Known-good bundle passes; each flipped field fails; a forced panic returns "internal error"; no duplicate symbols in fuegod and xfg-swapd on Linux, macOS, Windows. |
| 3 | suite | Version 3 format, signing hash, transaction key rule, JSON and explorer output. | Round trip; versions 1 and 2 byte-identical; C++ and Rust agree on shared vectors; swapped section fails ring signatures. |
| 4 | suite | `HeatPoolState`, tree, nullifiers, L1 to L3, block commitment, per-block records. No transactions yet. | Section 13 state tests on hand-made inputs. |
| 5 | suite | Six shapes in `validateSettlement`, mint engine change, connect and disconnect, reorg, cache, checkpoint zone. | Conservation test after every block of a random 5,000-block run with reorgs. |
| 6 | suite | Mempool, template, peer penalty, RPC `getheatpool` and block-range actions, closing release branch. | Template always connects; spam test stays inside the time budget. |
| 7 | valise | Port wire format and key rule to the SDK; keys, address, scan, tree, reorg in walletd. | `fuegod_wire.rs` round trip against a real node; restore from seed finds every note. |
| 8 | valise | Deposit, mint, send, withdraw, sell, buy, withdraw plan, RPC auth. | Each shape mined on testnet; exits never reuse a transaction key. |
| 9 | valise | App screens and texts, both themes, unread states. | Widget tests; live run on desktop and Android. |
| 10 | both | Testnet fork, watch page, attack exercise, closing drill. | Section 14. |

No package starts while this is shelved. The `versionsToCheck` fix in WP1 stands on its own; the owner decides whether it joins the charter. WP4 and WP5 need the most capable model and the closest review. WP3, 6, 7 and 9 suit lower-cost models with this file as the brief.

---

## 13. Tests that must be able to fail

| Rule | Test | Mutation that must turn it red |
|---|---|---|
| Conservation | HEAT outside + pool + reserves + vaults == `m_heatSupply` after every block, extending `getPublicAuditSnapshot` | Skip `balance -=` on exit |
| L1 | Test-only build that skips the proof forges a note of balance + 0.1 and exits | Compare after subtracting |
| L2 | Entry landing on the cap passes, one size over fails; exits pass above the cap | Check the cap on exits |
| L3 | Exits stop at the allowance, refill over 180 blocks; in-and-out cycles do not drain it | Drop the credit on entry |
| Block order | Two exits that fit alone but not together | Check each against the block start |
| Nullifier | Repeat within one transaction, one block, two blocks, after a reorg, in the mempool | Skip each place in turn |
| Binding | Swap the section, the outputs, the anchor, the genesis hash | Leave each out of the hash |
| Fee burn | After S3 and S4, `balance`, `m_heatSupply` and the burn total move by exactly `HEAT_POOL_FEE`; undone on reorg; any other fee is refused | Lower only `balance` |
| Transaction key | Two identical withdrawals give different keys and both spend | Use `H(tx.inputs)` only |
| Shapes | Every mix outside the six, generated, is refused | Allow one extra |
| Mint | S2 minting one atomic above the price is refused | Do not count the pool amount |
| Reorg | Pop and re-push gives the same state hash, at depth 1, 50, across an epoch boundary, and one past the kept records | Skip restoring the allowance; continue past the kept records |
| Failed block | A block failing on its last transaction leaves state unchanged | Return before unwinding |
| Checkpoint zone | Same state hash with and without the skip | Skip the tree update |
| Node agreement | x86-64 and ARM, Linux, macOS and Windows reach the same state hash | Seed one with another crate version |
| Lying node | Withheld action, wrong root, wrong anchor are caught by walletd | Trust the node's root |
| Circuit version | An `orchard_v2` and an `insecure_v1` bundle are refused | Accept the bundle's own version |

The test-only build must be impossible to compile into a release. CI checks the release binaries for its marker string.

---

## 14. Gates before mainnet

1. Outside audit of our integration: format, signing hash, limits, reorg, FFI. The Zcash audits cover none of this.
2. Written confirmation that the pinned crates match the versions the Lean proofs and the zkSecurity audit covered, or a list of what differs. **Not checked yet.**
3. All of section 13 green on the pinned release, with mutation results kept.
4. Testnet soak and attack exercise finished; every finding closed.
5. Closing release drilled on testnet.
6. Hearth live long enough that `m_heatSupply` and the price are not test numbers.
7. Two maintainers who can ship an emergency release on their own.

No pool is better than a pool without gate 1.

---

## 15. Owner decisions

| # | Question | Default here | Needed by |
|---|---|---|---|
| 1 | Post-quantum rule: exception for this pool, or wait for the STARK? | **Decided 2026-12-29: wait for the STARK** | Done |
| 2 | Pool takes version 12, or the V12 height comes down? | Pool takes 12, SILENTFIRE moves to 13 | WP1 |
| 3 | Cap steps 5%, 10%, 25%? | As written | WP4 |
| 4 | Exit limit 10% a day? | As written | WP4 |
| 5 | Sizes 0.1, 1, 10, 100? | As written | WP4 |
| 6 | Any compensation if honest holders are stranded? | None, and say so in the app | Gate 5 |
| 7 | Who pays for and picks the auditor? | Open | WP5 |

Decided 2026-12-29: private sends pay their fee in HEAT, and it is burned. Open detail: the amount, 0.001 HEAT as a starting value.

## 16. Not proven

- No code was written or run for this spec. Suite line numbers are from the pinned commit and will move.
- Proof times, phone memory and binary size are unknown.
- The Rust symbol clash is a known class of problem, not one reproduced here.
- The Zcash reports are cited from search summaries and package files. The full reports were not read.
- Demand is unknown. A pool nobody uses gives no privacy.
