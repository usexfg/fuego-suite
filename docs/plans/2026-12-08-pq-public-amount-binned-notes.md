# Post-quantum stance: public amounts, binned denominations, supply no proof can inflate

**Status:** proposal, 2026-12-08. Not consensus. If accepted, it replaces the "full unified shielded pool" direction in [`PQ-MIGRATION-PLAN.md`](../PQ-MIGRATION-PLAN.md) §2 item 1 and the hidden-amount design in [`2026-09-29-v11-pq-shielded-note-pool.md`](2026-09-29-v11-pq-shielded-note-pool.md). The rest of those plans carries over unchanged: HNDL transport, ML-KEM delivery, hash-derived keys, the STARK backend gate, ML-DSA checkpoints, HTLC swaps, and the P0 legacy commitment-key fix.

## 1. Position

Amounts stay public. Privacy covers *who*, not *how much*.

1. **Supply is checked with arithmetic, never with a proof.** Every amount is a public denomination, so every transaction balances in the clear.
2. **Double spends are capped without trusting a proof.** Outputs are partitioned into fixed-size bins (Cachin & Wicht, *Toxic Decoys*, PoPETs 2025), each holding one denomination. A bin of s outputs accepts at most s spends, whatever any proof says. A broken proof system or a quantum computer can steal unspent notes from open bins. It cannot create money.
3. **Who paid whom is post-quantum private.** Notes are hash commitments. A spend reveals a hash nullifier and a transparent, hash-based zero-knowledge proof of membership in its bin. Recipients get notes through ML-KEM, hybrid with X25519.
4. **Amount privacy is partial.** Denominations, randomized splits and fixed output counts hide a payment among the subset sums of a transaction's outputs. Hidden amounts would hide more. That gap is the price of point 1, and no design avoids it (§4.3).

## 2. What is wrong with the single STARK pool

| Problem | Effect | Replacement |
|---|---|---|
| All value sits in one pool with hidden amounts; conservation is proven inside the circuit | A soundness bug in prover, verifier, circuit or transcript mints coins nobody can see. Zcash's Sprout counterfeiting flaw ([CVE-2019-7167](https://nvd.nist.gov/vuln/detail/CVE-2019-7167)) was live for about two years (launch to the October 2018 Sapling fix); the only evidence it went unused was the Sprout pool's total value. | Public denominations and the per-bin spend cap (§4) |
| The current plan has no turnstile | Nothing bounds what a broken proof can mint, even at pool exit | Each bin is a turnstile: value out ≤ its size × d |
| Large circuit: range checks, per-asset conservation, mint/burn, CD, LP and Hearth policy notes | Big audit surface, slow phone proving, every feature is a circuit change | The spend relation proves membership, ownership and nullifier only (§6.1). Outputs need no proof. |
| Nullifier set grows forever | Unbounded state | A bin closes after as many spends as its size; its leaves and nullifiers are then pruned. A bin holding a lost note stays open (§5.3) |
| Hearth, CDs and LP are public state | Hidden pool amounts still leak at every protocol boundary (the plan's own value-path matrix says so) | Public by design, owners hidden |

The CryptoNote line has paid for linkability bugs before: the 2017 key-image torsion flaw allowed up to 8 spends per output and was exploited on Bytecoin ([Monero disclosure](https://getmonero.org/2017/05/17/disclosure-of-a-major-bug-in-cryptonote-based-currencies.html)). Fuego has the subgroup check (`Blockchain.cpp:3107`, copied for commitment spends), but the next bug of that class would be uncapped today. A quantum computer is a different case. The ring signature proves discrete-log equality, which is sound without any hardness assumption in the random-oracle model, given the subgroup check. So with public amounts it can steal and deanonymize, but not double-spend. Hidden amounts would give that up.

Drop the hidden-amount BP+/CLSAG plan in [`PRIVACY_ROADMAP.md`](../privacy/PRIVACY_ROADMAP.md) Phase 5 as well. Pedersen binding rests on the discrete log, so a quantum computer could inflate supply under it with no trace. The same holds for the dormant v12 SILENTFIRE types (`TransactionOutputUnified` and `TransactionInputUnified`: Pedersen commitment plus a 1-of-N denomination proof, `include/CryptoNote.h:102-125`) and the V12 label "unified outputs + hidden amounts" (`CryptoNoteConfig.h:553`). Consensus rejects both types today (`CryptoNoteFormatUtils.cpp:449`, `Blockchain.cpp:3048`). Never activate them; remove them and the label once this plan is accepted.

## 3. The paper, and whether it applies

[`PRIVACY_ROADMAP.md`](../privacy/PRIVACY_ROADMAP.md) (line 118) records an earlier design: "N=28, 16 padded outputs, 28 Merkle trees, epoch sub-bins, flooding analysis". The same roadmap cites one paper for bin-root membership, sub-tree pruning and flooding resistance (lines 203-206, 235). [`MLSAG_DEV_PLAN.md`](../privacy/MLSAG_DEV_PLAN.md) plans per-denomination Merkle bins with "no toxic decoys" (line 351). That paper is **Christian Cachin and François-Xavier Wicht (University of Bern), "Toxic Decoys: A Path to Scaling Privacy-Preserving Cryptocurrencies", PoPETs 2025(4)** ([ePrint 2025/1124](https://eprint.iacr.org/2025/1124), [PoPETs](https://petsymposium.org/popets/2025/popets-2025-0165.php)). The earlier design's spec, `DENOMINATION_SYSTEM.md`, is not in fuego-suite's master history (1,505 commits) or on the default branch of any usexfg repository (GitHub code search). Only the references survive. `usexfg/zk-fire` holds a design proposal, with no contract yet, for a separate Tornado-style pool for CD tokens on EVM (`xfg-stark/v1/docs/PRIVACY_TUMBLER_DESIGN.md`): fixed denominations, one Merkle leaf per deposit, nullifiers. That is the same leaf-per-denomination idea at contract level.

What the paper does (ePrint version of 9 June 2025, read in full):
- Outputs are shuffled with unbiased public randomness and cut into k bins. An input references a whole bin and proves in zero knowledge that it opens one commitment in it, revealing a nullifier (§5.2). No hand-picked decoys.
- A bin "cannot be referenced more than R times", R being its size (proof of Lemma 2). Prune needs exactly |bn| valid proofs and |bn| distinct nullifiers (Fig. 9). The bin, its outputs and its nullifiers can then be dropped.
- Two constructions. Merkle: each bin is a subtree at height log2(k) (§5.2). RSA accumulator (§5.3): trusted setup, 2048-bit digests, and in the authors' words "no efficient post-quantum accumulator constructions are currently known".
- Outputs commit to the amount and prove a range (Fig. 7), so amounts are hidden. Without that, a bin must group outputs of one denomination, and rare amounts become a problem (§4).
- A year of Monero (May 2024 to April 2025), 5-block epochs, k = ⌊n/β⌋, β ≥ 16 (§6). About 60% of outputs become prunable: 349.5 MB of output and nullifier data instead of over 1.6 GB. One 32 B bin root replaces 16 references, saving 480 B per transaction.
- Flooding: estimate attacker outputs ĉ as the excess over a 100-day mean and grow bins, k = ⌊(n − e·ĉ)/β⌋, tested on the March 2024 Monero flood (§7). The authors conclude "no perfect solution exists against a well-funded adversary" (§8).
- Randomness: block hashes and timestamps "are often insufficient, as adversaries can influence them" (§8). They name RANDAO, built-in chain randomness, drand, and for Monero and Zcash a beacon run by mining pools (§9).

**Verdict: it applies, and fits public amounts better than it fit the original plan.**

| Paper property | Use in Fuego |
|---|---|
| Partitioned rings | Removes toxic decoys and chain-reaction deduction, which Fuego's per-amount random rings suffer today. Partitioning is a sampler analysed in Ronge et al., "Foundations of Ring Sampling", PoPETs 2021 ([ePrint 2020/1550](https://eprint.iacr.org/2020/1550)). |
| One kind of output per bin | The paper's case without hidden amounts (§4). Public amounts require it: a bin belongs to one (asset, denomination) stream |
| Prune after as many references as the bin's size | Read as a consensus rule, this is the supply cap of §4. The paper frames it as storage pruning; the soundness reading is this document's derivation. |
| Merkle construction | Maps onto hash-based post-quantum membership proofs |

Where Fuego departs from the paper:

| Paper | Problem for Fuego | Fuego rule |
|---|---|---|
| Hidden amounts, a range proof per output (Fig. 7) | Supply rests on proof soundness again | Public denominations, one stream per bin (§4, §5) |
| Pruning is local. A node that kept a spent bin rejects a re-spend only on a duplicate nullifier (§9) | A forged proof with a fresh nullifier passes where the bin was kept and fails where it was pruned: a chain split, and no cap | `refs(b)` is consensus state. The extra reference fails on every node, pruned or not (§4.1) |
| The output's creator draws the nullifier and commits to it (Fig. 7) | The sender sees when the recipient spends. A sender can give two outputs one nullifier, so only one is spendable. A Pedersen commitment would let a quantum computer reopen it under a new nullifier. | Nullifier = PRF(recipient key, bin, position), hash-based (§6.1) |
| Bin size n/k varies with each epoch | Proof size and cap unit drift | Size β, leftovers carry forward. Bins grow under flooding (at most 32 in Phase 1, 4β in Phase 2) and shrink only through the stuck-output guard (§5.3) |
| Beacon or built-in randomness; block hashes called insufficient | Fuego has no beacon, and a miner can bias a block hash | Seed from a buried block hash. Bias costs a forfeited block reward per redraw and touches privacy only, never supply. A delay function hardens it (§5.3). |
| Optional bin expiry burns unspent outputs (§8) | Destroys owners' funds | No expiry. Stuck-output guard instead (§5.3) |
| No post-quantum analysis | The RSA construction is not post-quantum | Merkle construction, hash-based proof (§6) |
| Monero volume | Fuego's volume is far lower, so bin fill time binds | 1-3 series, β set from measured rates (§5.3) |

Why the old design was dropped, and why that no longer holds. `PRIVACY_ROADMAP.md` rejected it for 32 KB transactions and "~3500-4000 LOC of its own system complexity". BP+ promised about 2.5 KB. In the post-quantum design an output is 33 bytes, so 32 padded outputs cost about 1.1 KB. The size moves into the per-transaction proof, which every PQ design pays. The single pool's circuit is the larger one. BP+ itself is out (§2). The bin state machine remains real work; the single pool needs the same tree, nullifier and rollback state plus its larger circuit.

## 4. Supply firewall

### 4.1 Rule
A bin `b` has a stream (asset, d), a size `s(b)` (β normally, larger under flooding, smaller from the stuck-output guard; §5.3) and a counter `refs(b)`. Consensus accepts a spend that references `b` only if `b` is sealed and `refs(b) < s(b)`, then increments `refs(b)`. At `refs(b) = s(b)` the bin closes. The counter is consensus state, so a node that pruned the bin and a node that kept it reject the same spends. Each output belongs to exactly one bin. A binned output can be spent only through its own bin: no legacy ring may use it as a member, or the cap could be bypassed.

### 4.2 Why no proof failure can inflate supply
- Each reference withdraws exactly d of the asset, in public.
- At most `s(b)` references succeed, so value leaving `b` ≤ `s(b)`·d = value that entered `b`.
- Consensus assigns bin members from public outputs of publicly balanced transactions.
- Coinbase, HEAT mint and protocol payouts are public arithmetic.

Total value honoured never exceeds total value issued, even if the spend proof, the nullifier scheme or the curve breaks. A break still lets forged spends race honest owners for every free slot of every open bin, so all unspent binned value is exposed, as under any broken signature scheme. Owners who lose that race hold notes that can no longer be spent. That is theft, capped at the unspent binned value, never inflation.

### 4.3 The β dial
A spend's source hides among the members of the set it references. A rule that does not trust the proof can only count references to that set. With public denominations every such count is a supply cap, so at any β a break is theft of unspent notes, never inflation. β sets the rest:
- β = 1: a bin is one output. No proof needed against double spends, no privacy (Bitcoin).
- β = whole stream: largest anonymity set. The cap becomes the per-denomination count of §4.5. Nothing prunes, and a forgery shows only when the last honest owners of that denomination fail to spend.
- Fixed β: anonymity β. Closed bins prune, and a forgery shows as soon as an owner holds an unspent note in a closed bin (§4.4).

Hidden amounts make a count of references meaningless, since values are unknown. Their only proof-free bound is a turnstile at the pool boundary: withdrawals never exceed deposits. It caps the damage at the pool's balance and bounds nothing inside it. With overlapping rings instead of bins, the proof-free bound is Hall's condition: any group of spends must reference at least as many distinct outputs as it has spends. Bins reduce that check to one counter per bin.

### 4.4 Canary
In a sound system a closed bin holds no unspent note. A wallet holding a valid note in a closed bin therefore holds evidence of a forged spend, and wallets watch the bins of their own notes. Nodes keep each closed bin's leaf root and nullifier root (64 bytes), folded into a Merkle mountain range so only its peaks stay in node state. A "bin overdraw" message carries a valid spend proof, the bin's roots with their path in that range, and a non-membership proof against the nullifier root. Producing one requires a forged proof or a consensus bug, so every alarm is real. Nodes relay it as an alarm; consensus may also suspend spends under that proof version (§10). Optional containment: a daily cap on value spent under each proof version, set well above honest volume, for example 25% of binned value. A forger then needs four days to drain everything, time for the canary and a suspension. A holder cycling coins to fill the cap pays the per-output fee on every hop.

### 4.5 Legacy outputs
Outputs created before bins use per-amount random rings, so no per-bin cap fits them. Cap them per ring index, that is per (input type, asset, amount): reject a spend if the key images in that index would exceed its ring-eligible outputs. XFG key inputs count key outputs of amount d. HEAT commitment spends count commitment outputs of that asset class and amount, less every output no ring may spend: pre-v11 HEAT burns, DIGM, coinbase-minted, slashed and pool-marker outputs (`Blockchain.cpp:3157-3163`, `3317-3330`). Such rings already hold one asset class (`Blockchain.cpp:3251`). Multisig outputs never count. Legacy rings draw only legacy outputs. Lost coins make the cap loose, but it is sound: no break can honour more spends in an index than ring-eligible outputs in that index. Rule-only change.

## 5. Denominations

### 5.1 Findings in the current code

| # | Finding | Location | Effect | Fix |
|---|---|---|---|---|
| D1 | Consensus accepts any nonzero output amount. `is_valid_decomposed_amount` exists; no consensus path calls it. | `src/CryptoNoteCore/CryptoNoteFormatUtils.cpp:742` | Unique amounts have no same-amount decoys | Canonical-denomination rule for every new note output (§5.2) |
| D2 | HEAT sends pay the recipient one output of the exact amount; WalletGreen's change is one exact output too. Mints, swap proceeds and legacy change use bills but add the sub-0.1 remainder to the largest bill (`bills.front() += rem`). | `src/WalletLegacy/WalletTransactionSender.cpp:1903-1906`, `src/Wallet/WalletGreen.cpp:2202`, `:2209`; bills at `WalletTransactionSender.cpp:1451`, `WalletGreen.cpp:1367` | Any HEAT send that is not one bill value (3 HEAT, say), and nearly every mint, makes a near-unique amount. It cannot fill a ring to the mempool minimum (stuck), or a miner includes it with a tiny ring (traceable). | Exact decomposition plus the remainder rules of §5.2 |
| D3 | V11 coinbase decomposition folds the sub-dust remainder into the last output, and the 33-output cap merges tail outputs | `src/CryptoNoteCore/CryptoNoteFormatUtils.h:163`, used at `Currency.cpp:769`; cap at `Core.cpp:771`, `Currency.cpp:783-786` | Rewards are unrounded, so about 999 in 1000 v11 coinbases end on a non-canonical amount: the same unique-amount problem for mined XFG | Coinbase pays the reward rounded down to the smallest denomination |
| D4 | Digit decomposition (1-9 × 10^k) for transfers, plus one output summing every digit below the dust threshold | `CryptoNoteFormatUtils.h:127`, `WalletTransactionSender.cpp:156`, `:1121-1124`, `WalletGreen.cpp:113-116` | Nine streams per decade split a small volume | One series (§5.2) |
| D5 | Minimum and maximum ring sizes are checked only for the mempool (`!keeped_by_block`) | `src/CryptoNoteCore/Core.cpp:299-350` | A miner can include one-member rings; their deductions weaken other users' rings | Ring = bin makes ring size a block rule |
| D6 | Per-amount random rings | node decoy selection | Toxic decoys and chain reactions | Bins |

### 5.2 Recommended system

**Series: 1-3 per decade (×1, ×3) for both assets.** XFG goes up to 1000 (owner decision, 2026-12-08). Two notes per decade balance best when the second sits near the decade's geometric middle, √10 ≈ 3.16.

| Series (XFG up to 1000) | XFG notes | Payment + change notes: mean, share over 32 | Transactions using the slowest note | Distinct transactions per 16-note bin | Seal wait, one note per transaction per bin | Phase 1 signature bytes vs today |
|---|---|---|---|---|---|---|
| 1-9 (today) | 64 | 12.6, 0% | 19% | 15.3 | 10.4 windows | 2.0× |
| 1-2-5 | 22 | 23.8, 0.4% | 64% | 11.9 | 2.7 windows | 3.8× |
| **1-3** | **15** | **29.4, 23%** | **84%** | **9.4** | **2.3 windows** | **4.7×** |
| 1-5 | 15 | 35.0, 67% | 75% | 8.8 | 2.2 windows | 5.6× |
| 8 powers of ten | 8 | 62.9, 99.8% | 99% | 6.4 | 1.9 windows | about 10× |

Model: uniform digits, 7-digit payment and change, 100,000 trials. The bin columns simulate 4 transactions per 2-hour window and β = 16. The wait counts whole windows after the note's own window, before the fixed W + k (§5.3).

Counting notes overstates what fewer streams buy. Eight powers of ten send about 9 notes of one transaction into the same stream, so a random 16-note bin holds 6.4 distinct transactions against 9.4 for 1-3. Bins that take at most one note per transaction (§5.3) remove that effect. Eight tiers then seal 17% sooner (1.9 against 2.3 windows), for 2.1× the notes and about 10× today's Phase 1 signature bytes. Every note is also a later input, and a payee who spends one payment's notes together links them (§8). The 1-5 series costs more notes than 1-3 for no gain, so it is dominated. Against 1-2-5, 1-3 costs 1.24× the notes and reaches 31% more transactions in its slowest stream. Phase 2 inputs share one proof per transaction, so there the byte cost of extra notes mostly disappears; the bin and co-spend costs remain. If measured Phase 1 bytes prove too heavy, 1-2-5 has the fewest notes.

- XFG: 0.0001 (today's dust threshold) to 1000 XFG, 15 streams. Few holders exceed 100,000 XFG, which is 100 top notes. HEAT: 0.01 to 300 HEAT, 10 streams, replacing today's bills of 0.1 to 500 HEAT (`HEAT_BILL_DENOMINATIONS`); 300 HEAT is worth about 2,400 XFG at the launch ratio. Larger amounts repeat the top note.
- Consensus rejects any new note output (XFG key output, HEAT bill, PQ note) that is not a denomination of its asset. Positions stay exempt: CDs, LP shares, pool markers and escrows are public state, not notes.
- No remainder ever becomes an output:
  - Coinbase pays the reward rounded down to 0.0001 XFG. Since v10 the coinbase must equal the computed reward exactly (`Blockchain.cpp:2214`), so this is a rule change: it must equal the rounded-down reward. `already_generated_coins` must then grow by what was paid minus fees, as the checkpoint path already computes (`Blockchain.cpp:2191`), not by the computed base reward (`Currency.cpp:324`). The remainder stays on the emission curve and later blocks pay it.
  - The quarterly re-mint payout is one output of the exact due total today (`coinbasePaysRemint`). It becomes canonical outputs to the dev fund for the rounded-down total; the remainder stays due.
  - HEAT mint rounds down to 0.01 HEAT. The XFG burn is unchanged; issue sits slightly below backing. Wallets size the burn so the mint lands on a boundary.
  - Hearth proceeds, LP payouts, CD interest and principal returns round down. The remainder stays in the paying pool (AMM reserves, CD yield pool).
  - Fees are multiples of the smallest denomination once every input is canonical. Until then a legacy XFG input's sub-0.0001 remainder goes to the fee, and the rounded-down coinbase returns it to the emission curve.
  - HEAT must balance exactly (`Blockchain.cpp:4195`), so a legacy HEAT output with a sub-0.01 remainder cannot be spent into canonical outputs. Fix the HeatMintEngine miscount that `AssetType.h:68-80` describes, then let a transaction credit each legacy HEAT input's sub-0.01 remainder to the treasury HEAT reserve. Until both land, one HEAT output per transaction may carry the remainders of its legacy HEAT inputs.
- Transaction shape: outputs padded to 32 by splitting change. Payment plus change needs more in 23% of the uniform cases above, and none past 47 in the trials, so the second class is 48. Real amounts carry fewer nonzero digits; measure before fixing the classes. Every padding note is a future input. Rounding change into the fee would cut outputs, but the fee would then reveal the change's low digits and shrink the payment/change ambiguity, so wallets do not do it. Phase 2: two KEM slots (payment, change) for ordinary payments; batch payouts pad to 4 or 8 slots.
- Wallets randomize among valid splits and avoid streams that seal slowly.

### 5.3 Bin parameters
- Stream = (asset, denomination). CDs, LP shares and other positions are public positions, not binned (§7).
- Seal window: W = 15 blocks (2 h). The seed is the hash of the first block after the window. Bins seal k = 10 blocks after the window ends (reorg margin), when the outputs and the seed are both buried. Each stream's new outputs plus carried leftovers are shuffled, then dealt into bins of size s. No bin takes two outputs of the same transaction; outputs that cannot be placed carry forward. Outputs are spendable once their bin seals.
- Seed bias: the seed block's miner can discard it for a fresh draw and lose the block reward each time. That is one bit of bias per forfeited reward, as with RANDAO. It moves outputs between bins and never mints. Hardening, if grinding shows up on chain: pass the seed through a verifiable delay function longer than one block interval, posted with its proof. A STARK over a sequential hash chain keeps it post-quantum and reuses the Phase 2 backend.
- β: Phase 1 uses 16 (explicit-key rings; CryptoNote ring signatures cost 1 KiB per input). Phase 2 uses 64 if measured seal delays allow, else 32, never below 16. Larger β buys anonymity with pruning: see State below.
- Seal delay per stream ≈ k + W·⌈β / (r_d·W)⌉ blocks, where r_d is the number of transactions per block that create an output in the stream. Measure r_d on mainnet history before fixing β.
- Locked outputs join their stream in the window where they unlock: coinbase after its 60-block maturity, `unlock_time` outputs at their unlock. New notes may lock for at most one year, so pending state stays bounded. Every ring member must be unlocked (`Blockchain.cpp:3087`), so a locked member would freeze its whole bin. Ignoring the lock instead would let its owner spend early.
- Stuck-output guard: after 24 h a pending output seals into a bin of 16 once its stream has 16 pending, even if some share a transaction. This matters for large transfers and, from Phase 2, when β > 16. After 7 days it seals with whatever its stream holds, so no output waits forever. Such a small bin gives little privacy; wallets warn and avoid slow streams.
- Flooding: an attacker owning most of a stream owns most of each bin. Bins grow while a flood lasts, after the paper's §7: `s = min(cap, max(β, ⌊β·n_w / m_w⌋))` in integers, where `n_w` is the stream's outputs this window and `m_w` its trailing 100-day mean per window. The cap is 32 in Phase 1 (today's maximum ring, `MAX_TX_MIXIN_SIZE`) and 4β in Phase 2. Expected honest members per bin stay at β for floods up to 2× normal volume in Phase 1 and 4× in Phase 2. Monero's March 2024 flood ran about 3-4× (paper Fig. 16). Phase 1 rings grow with the bin while the flood lasts. A slow ramp lifts `m_w`, but only by paying the per-output fee floor for months. Other defences: the seed above, the fee floor, β above 16 when volume allows. Probabilistic, not absolute; the paper reaches the same conclusion.
- Targeted capture: a payer who pays a victim in a slow stream and fills the same window owns the rest of the victim's bin. Defences: the per-output fee (§9 item 4), and wallets that pay only in streams with measured volume. Payment requests name the streams the payee accepts. A payee churns a note from a suspicious bin to itself before using it. The churn hop is exposed, the hops after it are not.
- Reorg: bins rebuild deterministically from the chain. A spend of a bin that a reorg changed becomes invalid and the wallet re-proves.
- State: a bin closes only when every member is spent. If 5% of notes are lost, 44% of 16-member bins close, 19% at 32 and 4% at 64, so most bins stay open. In Phase 2 validators keep only an open bin's root and nullifiers: bins never change after sealing, so each wallet stores its own path at seal time. Phase 1 keeps member keys, as today's output index does. Either way state stays below a single pool's, which keeps every nullifier forever, and shrinks with every closed bin. Light wallets download whole bins (s × 32 bytes), so no witness server learns which leaf they want.

### 5.4 Amount privacy
An observer sees the input and output denominations. The payment is some subset of the outputs. Equal notes, randomized splits and padding raise the number of consistent splits. Still visible: the total input value (an upper bound on what the sender moved), the output multiset, and the rough magnitude. Batched multi-party transactions would hide splits among parties, but they need interactive coordination or an encrypted relay to block builders. They come after the base layer, not before.

## 6. Post-quantum construction

### 6.1 Spend relation
One proof per transaction covers all its inputs.
- Public: bin id `b` (gives asset, d and root `R_b`), nullifier `nf`, transaction digest `τ`.
- Witness: owner secret `a_sk`, note randomness `r`, leaf index `j`, Merkle path.
- Checks: `leaf_j = H_leaf(a_pk, r)` with `a_pk = PRF(a_sk, "pk")`; `leaf_j` lies under `R_b`; `nf = PRF(nk, b, j)` with `nk = PRF(a_sk, "nk")`; `τ` enters the Fiat-Shamir transcript (signature of knowledge).
- The nullifier binds the position `(b, j)`. A sender reusing `r` cannot make two notes share a nullifier (Zcash's "faerie gold" class), so outputs need no in-circuit check.
- The circuit takes `j` from the Merkle path's direction bits; a free `j` would give one note many nullifiers.
- `τ` covers the whole transaction, KEM ciphertexts and network id included.
- `PRF` is a hash over (domain, key, input) that is collision resistant in the key, so `a_pk` fixes `a_sk` and with it `nk`: one note, one nullifier.
- Nullifier uniqueness is checked per bin: at most `s(b)` entries, pruned with the bin.
- No range proofs, no conservation, no policy logic in the circuit: about log2(β) + 4 hash calls per input.

### 6.2 Outputs and delivery
- Output: 32-byte leaf plus a 1-byte denomination id; the stream gives the asset.
- One hybrid KEM ciphertext per recipient slot: [X-Wing](https://datatracker.ietf.org/doc/draft-connolly-cfrg-xwing-kem/) (X25519 + ML-KEM-768 per [FIPS 203](https://csrc.nist.gov/pubs/fips/203/final); 1,120-byte ciphertext, 1,216-byte encapsulation key). `r_i = KDF(shared secret, slot, i)`, so outputs carry no ciphertext of their own.
- The recipient finds its outputs by recomputing leaves. A 1-byte view tag from the combined shared secret skips other slots. Never derive the tag from the X25519 half alone: a quantum attacker could then test known addresses.
- The sender knows `a_pk` and `r` but not `a_sk` or `nk`, so it can neither spend the note nor compute its nullifier.
- KEM ciphertexts must not identify the recipient. Grubbs, Maram and Paterson analyse anonymity of Fujisaki-Okamoto KEMs such as Kyber (Eurocrypt 2022, [ePrint 2021/708](https://eprint.iacr.org/2021/708)). The spec must cite the analysis that covers final ML-KEM before relying on it.

### 6.3 Addresses
- A PQ address is about 1.26 KB (X-Wing key, `a_pk`, version, network, checksum). Fire Aliases resolve `@name` to it on chain (aliases open at v12). QR binary mode carries it. A 32-byte fingerprint serves out-of-band checks.
- Each unlinkable subaddress needs its own KEM key, and scanning costs one decapsulation per slot per key. Each also needs its own `a_pk = PRF(a_sk, "pk", i)`, since the address shows it. Bound it: at most 64 unlinkable subaddresses per wallet, unlimited payment labels inside one address. Unlimited unlinkable subaddresses have no standard PQ construction; do not promise them.
- Viewing keys: the full viewing key (KEM secret, `nk`, `a_pk`) finds incoming notes and recognizes their nullifiers, so a watch-only wallet sees spends too. The incoming viewing key is the KEM secret alone. Neither can spend, since the proof derives `a_pk` and `nk` from `a_sk`.

### 6.4 Seeds
- Today the mnemonic encodes the spend key itself (`SimpleWallet.cpp` restore, then `AccountBase::generateViewFromSpend`). A quantum computer reading the spend public key from an address recovers everything the mnemonic holds.
- New versioned seed: a 256-bit seed `s`; EC spend and view keys and all PQ keys derive from `s` by domain-separated hashing. In the existing 1,626-word list, 256 bits plus a checksum take 25 words, the legacy count, so add a version word. At 26 words no legacy restore path accepts it.
- This enables the Phase 3 rescue proof: knowledge of `s` that derives an EC output's key. An attacker who only knows the EC secret cannot produce it. The proof also derives the output's key image in-circuit and reveals it. Consensus then refuses to rescue an output already spent through a ring before the freeze. The key image joins the spent set and counts against its bin's `refs`, or the legacy cap for a pre-bin output. This circuit is far larger than the spend relation (Ed25519 arithmetic, Keccak, hash-to-point), but it runs once per rescued output. A rescue names its output, so that last hop has no ring privacy.

### 6.5 Proof system
- Required: transparent, hash-based, zero-knowledge (hiding), audited verifier, and no curve or pairing wrapper in the final on-chain verifier.
- Candidates: Plonky3 with `HidingFriPcs`, the recommended engineering base in [`v11-pq-shielded-stark-implementation-guide.md`](../developer/v11-pq-shielded-stark-implementation-guide.md); VOLE-in-the-head for small single-input proofs. Choose by measured proof size, prover time on Valise target phones, and verify time.
- Under bins, the proof's soundness guards ownership and anonymity only. Supply does not depend on it, so a younger proof system risks theft of unspent notes, not inflation.
- Per-block recursive aggregation (Phase 4 of the PQ plan) stays optional and later.

## 7. Protocol features under this model

| Feature | Public | Hidden | Change |
|---|---|---|---|
| XFG and HEAT transfers | Denominations, fee, shape | Sender, recipient, which note | Bins, PQ notes |
| Coinbase | Reward | The miner's later spends | Canonical outputs, rounding rule |
| HEAT mint and redeem | Burn, price, minted amount | Who | Mint rounds down |
| Hearth orders and AMM | Amounts, prices, book | Who funded and who received | Deposits spend from bins; proceeds go to fresh notes |
| CDs, LP shares, other positions | Amount, term, maturity | The owner's wallet | Owned by a leaf commitment; a claim uses the spend relation against a public one-leaf set |
| Aliases | Alias, PQ address | n/a | Alias record carries the PQ address |
| Atomic swaps | Swap legs | n/a | Fuego's escrow output is MuSig2/adaptor today, with no hash lock (`TransactionOutputSwapEscrow`, `include/CryptoNote.h:139`). Phase 2 adds a hash-locked escrow whose claim and refund are PQ spends; the PQ plan already promotes HTLC swaps. Adaptor and DLEQ paths stay classical and are labelled so |
| Checkpoints, treasury | n/a | n/a | ML-DSA, per the PQ plan. A checkpoint may skip signature checks, never bin-state updates |
| P2P, RPC | n/a | n/a | Hybrid KEM transport, per the HNDL plan |

## 8. Hard truths, each with its answer

| Truth | Answer |
|---|---|
| A quantum computer will deanonymize all elliptic-curve history: key images reveal real spends, ECDH links outputs to known addresses, amounts are already public | History cannot be fixed. Shorten the exposed era: ship PQ notes early and say so plainly in wallets and docs. The PQ bins are the privacy horizon. |
| Every unspent EC output can be stolen by a quantum computer (one-time keys are public; the mnemonic is the spend key) | New seed format now; migrate funds to PQ notes; freeze EC spends at an announced height; rescue proof for seed-format wallets. Old-format outputs not migrated before the freeze stay frozen. |
| Public amounts leak more than hidden amounts | Denominations, padding and randomized splits reduce it; batching later. The leak buys proof-free supply soundness; no design has both. |
| The anonymity set is β (16-64), not the whole chain | Partitioned sets are honest sets with no toxic decoys; today's rings are weaker than their size. Raise β as volume grows. |
| Low volume means slow sealing | Fewer streams (1-3), measured β, stuck-output guard, wallets avoid slow streams |
| A broken proof still allows theft of any unspent binned note, as under any broken signature scheme | Never inflation. Wallets watch their notes' bins, so the canary fires at the first closed bin that still holds an owner's note; suspend that proof version |
| A forger can take lost coins' slots | Bounded by bins; issued supply is never exceeded. Same exposure as any chain whose lost keys become reachable. |
| PQ data is larger: ~1.3 KB addresses, ~1.1 KB per recipient slot, proofs not yet measured | Aliases, two fixed slots, one proof per transaction, the per-output fee, later aggregation. Gate on measured numbers. |
| Flooding a stream | Bins grow with the flood (to 32 in Phase 1, 4β in Phase 2), unpredictable seed, per-output fee floor (§5.3, §9). Probabilistic: the paper finds no defence perfect against a well-funded attacker. |
| A payee who spends several notes of one payment together links them: each referenced bin holds one of that payment's notes, and the intersection points back at the payment. Today's rings leak the same way. | Fewer notes per payment: 1-3 makes 14.7 payment notes in the model, eight powers of ten 31.5. Wallets spend one payment's notes over separate transactions when time allows. Anyone who co-spends still leaks common ownership. |
| A large transfer's top notes are rare, so their bins fill slowly, and the sender's own notes would fill them | One note per transaction per bin; the stuck-output guard bounds the wait; wallets split large transfers across windows. A large transfer still gets less privacy than a small one. |
| Sealing adds latency (W + k = 25 blocks, about 3.3 h, plus fill time) | Comparable to Fuego's 60-block coinbase lock. Wallets show "spendable at". |

## 9. Phased plan

**Phase 0: rules only, no new cryptography (activates at v11, height 1,111,111; owner decision 2026-12-09, moved from v12 into the v11 package)**
1. Canonical-denomination rule for new note outputs, the remainder rules, exact wallet decomposition (fixes D1-D4). Verify: a non-canonical output is rejected; mint, coinbase, AMM and CD payouts are canonical.
2. Legacy per-index cap (§4.5). Verify: a test chain whose key images in one index exceed its ring-eligible outputs is rejected.
3. Versioned seed format (wallets only). Verify: vectors; old mnemonic restore unchanged.
4. Per-output fee floor: minimum fee = max(0.0008 XFG, 0.0001 XFG × outputs) (owner decision, 2026-12-08). Today's minimum is a flat 0.0008 XFG per transaction (`CryptoNoteConfig.h:60-62`), so a flood output in a 32-output transaction costs 0.000025 XFG. The floor makes it 0.0001 XFG, and a padded 32-output payment pays at least 0.0032 XFG. Verify: a transaction below the floor is rejected.

**Phase 1: bins with today's ring signatures (rules on existing input types)**
5. Bin state: windows, seal seed, adaptive size, assignment, `refs` counter, close and prune, reorg journal. A ring must equal its bin's member list; an input names its bin instead of listing member offsets. Verify: replay, reorg and rebuild produce identical bin state, including through the checkpoint zone, where signature checks are skipped. A spend past a bin's size is rejected both by a node that pruned the bin and by one that kept it.
6. Wallets: ring = bin, "spendable at" display, migration of legacy outputs.

**Phase 2: PQ notes in bins**
7. Spec freeze: byte layout, hash and PRF, KEM, proof statement, then independent review.
8. Proof backend chosen by measurement; circuit; verifier in consensus; per-bin nullifiers.
9. X-Wing delivery, PQ addresses, aliases carrying PQ addresses, bounded subaddresses.
10. Migration: an ordinary transaction spends an EC bin into PQ notes.

**Phase 3: sunset**
11. EC spend freeze height, announced at least 12 months ahead; rescue proofs for seed-format wallets. Optional ECDLP canary: an output whose key nobody holds, whose spend would prove a discrete-log break. A stealthy attacker can leave it alone, so it supplements the schedule and never replaces it.

## 10. Owner decisions

1. Public amounts as the permanent base layer. Hidden amounts, if ever wanted, only as an opt-in side pool with a capped public balance, never as the base.
2. β: 16 for Phase 1; 32 or 64 for Phase 2 after measurement.
3. Series: decided 2026-12-08, 1-3 with XFG up to 1000.
4. Canary response: alarm only, or automatic suspension of the affected proof version; and whether to add the daily spend cap (§4.4).
5. Freeze trigger: date, canary, or both.
6. Ship Phase 1 before Phase 2 (recommended: it needs no new cryptography and puts the supply cap in place before any PQ code exists), or merge them into one upgrade.
7. Per-output fee floor: decided 2026-12-08, 0.0001 XFG per output.

## 11. Not verified here

- The paper was read in full (ePrint PDF, 32 pages). Its security proofs are sketches (Appendices B and C). It has no post-quantum analysis beyond the accumulator remark. The supply-cap and post-quantum readings are this document's, not the paper's.
- Mainnet output rate per denomination, needed for β, W and the top denomination. No mainnet access here, and block-serving RPC hangs (AGENTS.md known issue). Measure with a chain scan first.
- Proof sizes and timings: none measured.
- No code, test or consensus change accompanies this document.
