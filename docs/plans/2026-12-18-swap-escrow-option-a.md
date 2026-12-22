# Swap escrow, option A: implementation spec (1.11.00)

Status: spec, 2026-12-18. Line references are to commit 881a67c2 of `claude/v11-pq-package`. The fee section (4), the fate of the old escrow types (5.3) and the daemon steps are replaced by [`2026-12-22-swap-fees-and-daemon-integration.md`](2026-12-22-swap-fees-and-daemon-integration.md).

Owner decision (2026-12-16): swaps live from the first
v11 block, height 1,111,112 (`UPGRADE_HEIGHT_V11 = 1111111`, src/CryptoNoteConfig.h:571). (1) escrow funded
by an ordinary wallet transaction; (2) escrow split into canonical notes, each locked to its own key derived
from the MuSig2/adaptor joint key with a note-index tweak; (3) claim and refund spend every note, one adaptor
signature per note; (4) escrow notes look like any other note. Fees go through tag 0x1D.

Notation: `G` ed25519 base, `Hp` = `hash_to_ec` (mul8), `H_s` = `hash_to_scalar` (cn_fast_hash mod l),
`||` byte concatenation, `le32/le64` little-endian. Alice = XFG receiver (claims XFG, locks CTR).
Bob = XFG funder, holds adaptor secret `t`.

---

## 0. Verdict

| Question | Answer |
|---|---|
| Can escrow notes be plain `KeyOutput`s claimed by an ordinary ring signature? | **Yes.** A two-party ring signature with an adaptor on the real member's response is a valid CryptoNote ring signature (§2.3). |
| Can the **refund** be a plain ring spend of the same notes? | **No, not under current consensus.** (B1) `KeyInput` has no timelock; (B2) a ring input names global output indices, which exist only after the funding tx is mined, so no refund can be co-signed before Bob funds. Bob funds first (he holds `t`), so without a unilateral refund he is hostage to Alice: permanent lock = CRITICAL. A refund pre-signed before funding with no timelock lets Bob refund early and still claim CTR. |
| Minimal consensus change | One new v11 input type, `TransactionInputSwapNoteRefund` (input tag 0x9), that spends a plain `KeyOutput` whose key commits to a refund branch (§2, §5). Claims and cooperative refunds use ordinary `KeyInput`s and look like any spend. Only a **unilateral** refund is visible on chain. |
| Refuse `TransactionInput/OutputSwapEscrow` from v11? | **No.** Keep them valid, stop producing them (§5.3). |

If GATE-1 approval for the new input is withheld, §8 gives fallback R2 (no consensus change, fails requirement 4).

---

## 1. Current code map

### 1.1 Funding
- `SwapDaemon::fundEscrow` src/SwapDaemon/SwapDaemon.cpp:1622-1858. Calls `newSwapRefusalFromNode` (1645-1651),
  runs wallet `optimize` to create an output of the exact amount, finds it by trying derivations over output
  indices 0..9, finds its global index by scanning `getRandomOutputs`, builds a 9-member ring, one exact input,
  **no fee, no change**, one `TransactionOutputSwapEscrow{claimKey=escrowPubKey, refundKey=Bob, adaptorPoint,
  refundTimeout}` (1801-1810). Refuses when tip < v11 (1789-1798).
- New-swap gate `SwapTxBuilder::newSwapRefusal` src/SwapDaemon/SwapTxBuilder.cpp:126-131 refuses every swap
  once `walletRulesVersion(next) ≥ 11` — i.e. **swaps are dead at v11 today** (guardian-v1 Q6 agrees).
- Fee gate only: `newSwap` src/SwapDaemon/SwapDaemon.cpp:1018-1045 requires balance ≥ amount + 1% + `MIN_FEE`;
  `initiation_fee` (1051-1056) is reported, never paid. **swapd pays no 0x1D fee anywhere.**
- Default timeout `xfgTimeoutHeight = currentHeight + 180` (1089-1090).
- Verification: `verifyEscrowFunding` 1860-1873, `resolveEscrowGlobalIndex` 1889-1910, `handleEscrowFunded` 1930+.

### 1.2 Claim / refund
- Direct route (escrow output type): `buildDeterministicClaimTx` SwapTxBuilder.cpp:755-797 (mode 0, deterministic
  tx key "fuego-swap-claim-txkey"), `buildSignedDirectRefundTx` 97-124 (mode 1, `generate_signature` by Bob),
  daemon `broadcastEscrowClaimDirect` SwapDaemon.cpp:3602-3657, `broadcastEscrowRefundDirect` 3688-3730.
- Consensus for that route: `Blockchain::validateSwapEscrowInput` src/CryptoNoteCore/Blockchain.cpp:7909-~8010
  (claim: height < refundTimeout + `check_signature(claimKey)`; refund: height ≥ refundTimeout +
  `check_signature(refundKey)`), dispatched 3052-3060; key image shares `m_spent_keys` with `KeyInput`.
- Cooperative route (legacy `KeyOutput` escrow): `buildUnsignedEscrowSpend` SwapTxBuilder.cpp:263-406,
  `computePartialKeyImage` 410-426, `ringRound1Generate` 440-456, `ringRound1Finalize` 472-591,
  `ringRound2Sign` 595-615, `ringRound2Finalize` 617-649; daemon `escrowSpendRoute` SwapDaemon.cpp:3732-3757,
  `advanceCooperativeEscrowSpend` 3771-3805. Payout: `appendEscrowSpendOutputs` SwapTxBuilder.cpp:85-95
  returns false unless the plan has exactly one note.
- Route selection and reorg guards: `finalizeEscrowSpend` SwapDaemon.cpp:2486-2600.

### 1.3 Adaptor signatures, DLEQ
- Ed25519 side: `adaptor_generate_adaptor` src/SwapDaemon/AdaptorSwap.cpp:95-158 (t, T = tG, secp point,
  hashlock per pair, `Q = t·dleq_base` with base = escrowPubKey SwapDaemon.cpp:1428, context
  `cn_fast_hash("FuegoSwapDLEQCtx"||swapId)` `dleqContextForSwap` AdaptorSwap.cpp:85-93), `adaptor_verify_adaptor`
  175-187, MuSig2 nonce/partial/aggregate/extract helpers in the same file.
- DLEQ primitive: `generate_dleq_proof` / `check_dleq_proof` src/crypto/dleq.h:40-86 (base, A, B, secret, context).
- secp256k1 side (CTR): fuego-swapd-adaptor/src/lib.rs — not usable for the Ed25519 ring.

### 1.4 Swap state persistence
- `SwapParams` src/SwapDaemon/SwapTypes.h:206+ (`amountProtocolVersion = 2` 214, `escrowPubKey` 233,
  `adaptorDleqQ` 238, `escrowTxHash/OutputIndex` 258-259, `xfgTimeoutHeight` 266, refund/claim tx hex 289-294,
  ring fields 308-335; `ringOurRingNonceSec` encrypted).
- States `SwapState` SwapTypes.h:98-138. JSON per swap in `swaps/<id>.json` (src/SwapDaemon/SwapDatabase.cpp);
  `SwapStateMachine::serialize` SwapStateMachine.cpp:274+ (secrets encrypted 305-381), `deserialize` 489+
  (missing `amountProtocolVersion` → 1, 511-517).
- Peer messages src/SwapDaemon/SwapPeerProtocol.h:30-85, `SWAP_PEER_PROTOCOL_VERSION = 2`.

### 1.5 Fee tag 0x1D
- `TX_EXTRA_AUNTPOL_FEE 0x1D` src/CryptoNoteCore/TransactionExtra.h:60, struct 402-409, `addAuntPolFeeToExtra` 652.
- Consensus: `declaredAuntPolFee` Blockchain.cpp:309-316 (withheld from miner), `auntPolFeesInBlock` 5691,
  `buyHeatWithAuntPolFees` 5706-5745 (split by `auntPolFeeCdSharePct` src/CryptoNoteConfig.h:761-769, v11 80/20).
- Wallet paths: `planAuntPolFee` src/Wallet/WalletOperations.cpp:145-157; SimpleWallet CLI `auntpol_fee`
  SimpleWallet.cpp:3500-3520; walletd `pay_auntpol_fee` PaymentServiceJsonRpcServer.cpp:101,455 →
  `WalletGreen::payAuntPolFee` 7068-7095. simplewallet RPC `donate` (WalletRpcServer.cpp:194,1325-1345) calls
  `WalletLegacy::donateToAuntPol`, which throws from v11 (WalletLegacy.cpp:1181-1184): **dead at v11.** swapd
  talks to simplewallet RPC (`transfer` FuegoRpcClient.cpp:437, `optimize` 681), so it has no 0x1D path today.

### 1.6 Defects in the existing cooperative ring code that this spec must fix
| ID | Location | Defect | Sev |
|---|---|---|---|
| D1 | SwapTxBuilder.cpp:506-509, 540-543 | Decoy scalars `(c_i, r_i) = deterministicScalar(cn_fast_hash(prefixHash), 2i/2i+1)`. Seed is public, so anyone recomputes every decoy pair and finds the real member. Breaks requirement 4. | HIGH (privacy) |
| D2 | SwapTxBuilder.cpp:440-456 | Round 1 sends nonce points with no prior commitment. With N concurrent sessions per swap this is the Wagner/ROS setting. | HIGH once N>1 |
| D3 | SwapTxBuilder.cpp:85-95 | Payout refused unless one note; every v11 payout needs several (guardian p0v11 F2: all notes to one key). | blocks v11 |
| D4 | SwapDaemon.cpp fundEscrow | Output lookup by index 0..9 and global index by random-output scan. | MED (fragile) |

Labels "H1" and "L2" named in the task were not found in guardian-v1.md, guardian-v1-2.md or guardian-v1-3.md
(grep). PR 88 Qodo finding 1 text was not available; this spec relies on the task's description of it
(single joint key reused across notes).

---

## 2. Per-note key derivation and signatures

### 2.1 Keys
Existing MuSig2 KeyAgg (`adaptor_key_aggregate`): `J = a_A·X_A + a_B·X_B` (= `params.escrowPubKey`).
Write `Y_A = a_A·X_A`, `Y_B = a_B·X_B`, `y_A = a_A·x_A`, `y_B = a_B·x_B`.

```
β      = cn_fast_hash("fuego-swap-binding-v1" || swapId)
x_R    = H_s("fuego-swap-refund-key-v1" || x_B || swapId)      R_B = x_R·G   (Bob's refund key)
τ_i    = H_s("fuego-swap-note-v1" || J || R_B || le64(h) || β || le32(i) || le64(amount_i))
Q_i    = J + τ_i·G                                              (the KeyOutput key of note i)
q_i    = y_A + y_B + τ_i                                        (never held by one party)
x̂_A,i  = y_A + τ_i      x̂_B = y_B                              (Alice carries the tweak)
KI_A,i = x̂_A,i·Hp(Q_i)  KI_B,i = y_B·Hp(Q_i)   I_i = KI_A,i + KI_B,i = q_i·Hp(Q_i)
```
`h` = refund height (absolute), `amount_i` = the canonical note amount, `i` = 0..N-1.

**Distinct keys.** `τ_i ≠ τ_j` for `i ≠ j` except with a cn_fast_hash collision (i is hashed), so `Q_i ≠ Q_j`
and `I_i ≠ I_j`. This is what PR 88 finding 1 / guardian F2 lacked. Consensus already refuses equal output keys
in one v11 tx (`keyOutputsAreDistinct` Blockchain.cpp:2113, applied 3801) — that is the backstop test hook.

**Unlinkable on chain.** `Q_i` reveals neither `J` nor the swap: computing `τ_i` needs `J`, which never appears
on chain in a claim or cooperative refund. The notes are `KeyOutput`s with canonical amounts.

**Refund branch committed in the key.** `R_B` and `h` are hashed into every `Q_i`, so the unilateral refund
(§5.1) is a branch fixed at key-generation time. Alice checks `Q_i` before she locks CTR; Bob cannot change
the terms after.

**Hostage-free for both.** Bob alone lacks `x_A`; Alice alone lacks `x_B` (and, before CTR claim, `t`).

### 2.2 Why Alice carries `τ_i`
Exactly one party must add `τ_i` so the partial keys sum to `q_i`. Alice is the claimer and already finishes the
signature; giving her the tweak keeps Bob's partial key `y_B` the same for every note, so his per-note proof
(DLEQ_B,i) is against `Y_B` and `Hp(Q_i)`.

### 2.3 Claim: two-party ring signature with an adaptor, per note
CryptoNote ring check: `Σ c_j = H(prefix || {a_j, b_j})`, `a_j = r_j·G + c_j·P_j`, `b_j = r_j·Hp(P_j) + c_j·I`.
For real member `s` with key `Q_i`, nonce `k`: `a_s = k·G`, `b_s = k·Hp(Q_i)`, `r_s = k − c_s·q_i`.

Split `k = k_A + k_B + t`:
```
T'_i   = t·Hp(Q_i)               Bob sends with DLEQ_T,i: log_G(T) = log_{Hp(Q_i)}(T'_i)
K_A = k_A·G, K_A^H = k_A·Hp(Q_i);   K_B, K_B^H likewise
a_s = K_A + K_B + T              b_s = K_A^H + K_B^H + T'_i
c_s = H(prefix || all a_j, b_j) − Σ_{j≠s} c_j
s_A = k_A − c_s·x̂_A,i            s_B = k_B − c_s·y_B
r̃_s = s_A + s_B                  (pre-signature, invalid on chain)
r_s = r̃_s + t                    (valid)
```
Signing order (SE2-fix C1): Alice signs first. She sends `s_A,i` for every note; Bob verifies each with
`s_A·G + c_s·X̂_A == K_A` and `s_A·Hp(Q_i) + c_s·KI_A,i == K_A^H` and signs only after all N verify. Alice
checks Bob's partial before locking CTR:
`s_B·G + c_s·Y_B == K_B` and `s_B·Hp(Q_i) + c_s·KI_B,i == K_B^H`, plus `check_dleq_proof(G,T,Hp(Q_i),T'_i)`.
Why: a claimer who commits `K_A = kG − T`, `K_A^H = k·Hp(Q_i) − T'_i` cancels the adaptor point and could finish
the claim without t. Bob refuses that in two ways: every NONCE_REVEAL carries per note a DLEQ proof that
`(K, K^H)` share one discrete log over G and Hp(Q_i), with context `H("fuego-swap-nonce-proof-v1" || swapId ||
le32(i) || role || nonce commitment)`; and Bob's partial is released only after Alice's partial verified.
Then the pre-signature satisfies `r̃·G + c·Q_i == a_s − T` and `r̃·Hp(Q_i) + c·I_i == b_s − T'_i`.

Decoys `(c_j, r_j)`, `j ≠ s`: seed = `H_s("fuego-swap-decoy-seed-v1" || ECDH(x_A, X_B) || swapId || le32(i) ||
claim prefix hash)` — known to both parties, unknown to observers (fixes D1); the prefix hash keeps two different
claims for the same notes from sharing decoy `(c, r)`. The real position `s` is not drawn from the seed: ring
members are in ascending global-index order, so `s` is the real note's rank.

Nonces (fixes D2): each party first sends `C = cn_fast_hash("fuego-swap-nonce-commit-v1" || swapId || le32(i)
|| K || K^H)` for every note, then reveals; reveal is refused if any commitment is missing or mismatched.
Nonce secrets are persisted encrypted (existing `ringOurRingNonceSec` pattern) and marked consumed before a
partial is sent. Any rebuild (reorg, ring change, fee change) is a **new session**: fresh nonces, fresh commits.
Never re-sign with a consumed nonce.

### 2.4 What each party learns — exactly what the protocol needs
| Party / time | Learns | Cannot do |
|---|---|---|
| Alice before CTR lock | `T`, `T'_i`, DLEQs, Bob's `s_B,i` for every note | Complete any note: `r_s` needs `t` |
| Bob from CTR claim (his own action) | — (he reveals `t`) | Spend XFG: needs `x̂_A,i` |
| Alice after Bob's CTR claim | `t` (HTLC preimage) | Anything beyond the agreed claim tx: `s_B,i` binds `prefix` |
| Bob from Alice's XFG claim | `r_s,i` → `s_A,i = r_s − t − s_B` | Recover `x̂_A`: `k_A` is fresh and secret |
| Observer | Standard ring sigs, standard key images | Link notes to each other or to the swap; find the real member (D1 fixed) |

One `t` for all notes is required: the CTR HTLC has one preimage. Per-note separation comes from distinct
`Q_i`, `Hp(Q_i)`, nonces and DLEQs; `t` only completes signatures over the prefix both agreed.

### 2.5 Cooperative refund
After Alice has abandoned the swap (CTR never locked, or CTR refunded), she signs a full partial with no adaptor
(`k = k_A + k_B`) over a refund tx paying Bob. Looks like any spend. Unilateral refund is §5.1.

---

## 3. Lifecycle

### 3.1 Message order (peer protocol v3)
```
1 KEY_EXCHANGE v3      X_A/X_B, payout address, R_B, h proposal         (existing type 1, extended)
2 ADAPTOR_EXCHANGE     T, H(t), DLEQ (existing)                          (type 2)
3 NOTE_TERMS   (new)   Bob: plan amounts[], h, β-check                   Alice recomputes Q_i
4 NOTE_KI      (new)   Alice: KI_A,i + DLEQ_A,i for every i              Bob verifies (refund needs them)
5 Bob pays 0x1D initiation fee (§4), stages funds, broadcasts F
6 ESCROW_FUNDED v3     F hash, per-note output index, fee txid           (type 5, extended)
7 RING_DESCRIPTOR (new) leader picks decoys per note (global indices)
8 NONCE_COMMIT (new) → NONCE_REVEAL (new, with a nonce proof per note), both directions; rings and payout
   must be agreed before the commit, and a ring or payout change after it is a full restart with fresh nonces,
   refused once the peer's presignatures are held
9 NOTE_PRESIG  (new)   Alice first: s_A,i for every i; Bob verifies all N
9b NOTE_PRESIG (new)   Bob second: T'_i, DLEQ_T,i, s_B,i, KI_B,i for every i
10 Alice verifies all N, then locks CTR (CTR_LOCKED type 15)
11 Bob claims CTR → Alice extracts t (existing) → Alice completes and broadcasts claim tx
```
New type numbers 20-25 (free in SwapPeerProtocol.h:30-85). `SWAP_PEER_PROTOCOL_VERSION = 3`; a v2 peer gets
ABORT before funds move.

### 3.2 Funding tx (requirement 1)
- Step 1: Bob's wallet `transfer` of `E + fee_F` to a per-swap staging address
  (`s_stage, v_stage = H_s("fuego-swap-stage-{spend,view}-v1" || x_B || swapId)`). Ordinary wallet tx: wallet
  inputs, v11 per-output floor, change as canonical notes. No swapd-specific shape.
- Step 2: swapd builds F: ring-signed `KeyInput`s spending the staging notes (Bob alone owns them), outputs =
  the N escrow notes `Q_i`, fee `fee_F = minimumFee(v11, N) = max(8000, 1000·N)` (Currency.cpp:270-277), plus the
  0x09 filler the v11 rules require (`janusBaseRequiredAtHeight` Currency.cpp:159-163). Outputs use a random tx
  key and appear in random order; F carries no 0x1D and nothing swap-specific.
- `amounts = splitIntoNotes(xfgAmount)` over `XFG_NOTE_DENOMINATIONS` (CryptoNoteConfig.h:421-425).
  `xfgAmount` must be a multiple of 1000 (smallest note); swapd refuses otherwise. Cap `N ≤ 32` (code-derived:
  bounds per-swap signing rounds and claim size; owner may move it, §7).
- Global indices: from daemon `/get_o_indexes.bin` (RpcServer.cpp:161, 854), replacing the random-output scan
  (D4). AGENTS.md reports some `.bin` endpoints hang; this one was not tested — implementer must check.
- Why two steps: Bob needs the exact output keys `Q_i`, which no wallet RPC accepts as destinations. Owner
  alternative (§7): a new wallet RPC that pays raw keys from the wallet, saving one tx and one fee.

### 3.3 Timelock and refund
- `h` is an absolute XFG height. Ordering via existing `timelockOrderingOk` (src/SwapDaemon/SwapTimelock.h:42):
  wall-clock(h) ≥ CTR timeout + `claimRunwayBlocks` margin. Alice refuses to lock CTR if violated.
- Alice must broadcast the claim before `h − claimRunwayBlocks`; after `h` both branches are valid and the
  first mined wins (shared key image).
- Refund at height ≥ h: Bob first checks `keyImageSpentState(I_i)` (FuegoRpcClient.h:156) for every note and
  refunds only unspent ones (claim already mined ⇒ swap complete, nothing to refund).

### 3.4 Claim ordering and partial failure
- Claim = **one tx with all N ring inputs** (all-or-nothing; no note can be claimed alone by mistake).
  Outputs: Alice's payout address via standard derivation with the private deterministic tx key
  (`cooperativeEscrowTxKey` SwapTxBuilder.cpp:235-261), split into canonical notes, 0x09 filler always,
  fee via `planEscrowSpendOutputs` (70-83). `appendEscrowSpendOutputs` must pay several notes (D3), each to its
  own derived one-time key.
- If some inputs become invalid (reorg dropped F, decoy reorged out): rebuild the ring and run a new signing
  session. Before Bob's CTR claim this is safe. After `t` is public Alice needs Bob online to re-sign, so: Bob's
  swapd must stay available until the XFG claim is mined, and Alice should wait `MIN_CONF` on F and decoys before
  locking CTR (existing reorg guards SwapDaemon.cpp:2486-2600). Residual risk: deep reorg after `t` reveal with
  Bob offline → Alice can only wait; Bob refunds after `h`. State as an owner question (§7, per-note fallback
  presigs over a second ring set).
- Partial on-chain state is impossible for the claim tx (one tx). Refund may be partial (some notes spent by a
  cooperative refund); handled by the per-note spent check.

### 3.5 Crash recovery (persist before send)
New persisted fields per swap: `escrowFormat`, `stagingTxHash`, `fundingTxHash`, `refundHeight h`, `R_B`
(x_R re-derived, not stored), `noteCount`, and per note: `amount`, `index i`, `Q_i`, `outIndex`, `globalIndex`,
`I_i`, `KI_ours`, `KI_peer`, `DLEQ_peer`, `T'_i`, `DLEQ_T`, ring descriptor, `nonceCommitOurs/Peer`,
`nonceSecEncrypted`, `nonceConsumed`, `partialOurs/Peer`, `claimed/refunded`.
Rules: write nonce secret + commit before sending commit; set `nonceConsumed` before sending a partial; write
claim/refund tx hex before broadcast (existing pattern 289-294). On restart a swap with `nonceConsumed` and no
peer partial starts a new session, never re-signs.

### 3.6 Migration from the single-note format
Add `escrowFormat` to the JSON:
- missing and `amountProtocolVersion == 1` → `LEGACY_KEYOUTPUT` (cooperative route). At v11 its payout needs
  D3 fixed (multi-note payout, distinct keys).
- missing and `amountProtocolVersion ≥ 2` → `SWAP_ESCROW_OUTPUT` (direct route, unchanged; single-note guard
  stays). Only testnet can hold these (output refused before v11, Core.cpp:548-563; mainnet v11 not active).
- new swaps → `NOTE_SPLIT`.
`SwapDatabase` version check (SwapDatabase.cpp save path) bumps once. No existing record is rewritten except
the added field.

---

## 4. Fees

| Fee | Amount | Payer | Where | Enforced |
|---|---|---|---|---|
| F network fee | `max(8000, 1000·N)` | Bob | F | consensus floor |
| Staging tx fee | wallet floor | Bob | step-1 transfer | consensus floor |
| Initiation 0x1D | 1% of `xfgAmount` (`SWAP_FEE_RATE_BPS`, CryptoNoteConfig.h:207) | Bob (funder/maker) | **separate** tx, before F | Alice verifies the 0x1D tx (amount, binding) before CTR lock |
| Claim network fee | `minimumFee(v11, outputs)` | Alice, from claimed value | claim tx | consensus floor |
| Claim 0x1D | 1% of `xfgAmount` | Alice (taker/claimer) | **separate** tx after claim | **not enforceable** (§7) |

Binding: `cn_fast_hash("fuego-swap-fee-v1" || swapId || role_byte || nonce32)`. Precedent for funder pays
initiation / claimer pays claim: WalletLegacy.cpp:2152-2154, 2244-2246. Routing is unchanged consensus:
epoch close buys HEAT, 80% CD / 20% Bonus Vault (`auntPolFeeCdSharePct`, CryptoNoteConfig.h:761-769).

0x1D must not appear in F or the claim tx: it would mark the escrow notes. A separate 0x1D tx reveals ~1% of
the swap size but does not link to the notes (binding is a hash over swapId).

Required plumbing: simplewallet RPC `auntpol_fee {amount, binding}` using `planAuntPolFee`
(WalletOperations.cpp:145-157); `FuegoRpcClient::payAuntPolFee`. The dead `donate` RPC is left alone.

---

## 5. Consensus changes

### 5.1 New input `TransactionInputSwapNoteRefund` (tag 0x9 in the input variant)
Input tags today (CryptoNoteSerialization.cpp:62-77): 0xff, 0x2, 0x3, 0x4, 0x5, 0x6, 0x8. 0x9 is free for inputs.
```
struct TransactionInputSwapNoteRefund {
  uint64_t amount; Crypto::Hash fundingTxId; uint32_t outputIndex;
  Crypto::PublicKey Y_A, Y_B, R_B; uint32_t refundHeight; uint32_t noteIndex; Crypto::Hash binding;
  Crypto::KeyImage keyImage, kiA, kiB; DLEQProof dleqA, dleqB;
};
```
`validateSwapNoteRefundInput` (new, beside `validateSwapEscrowInput` Blockchain.cpp:7909), all must hold:
1. block major version ≥ 11;
2. `L·keyImage`, `L·kiA`, `L·kiB` are identity (same subgroup check as `KeyInput`, Blockchain.cpp:3269);
3. funding tx found; `outputs[outputIndex]` is a `KeyOutput` with `amount == amount`; funding tx unlock time only (`is_tx_spendtime_unlocked`, same as KeyInput; no extra spendable-age rule);
4. `J = Y_A + Y_B`; `τ` recomputed from (J, R_B, refundHeight, binding, noteIndex, amount); `key == J + τ·G`;
5. block height ≥ refundHeight;
6. `keyImage == kiA + kiB`;
7. `check_dleq_proof(G, Y_A + τG, Hp(key), kiA, ctx_A)` and `(G, Y_B, Hp(key), kiB, ctx_B)`,
   `ctx_X = cn_fast_hash("fuego-swap-note-ki-v1" || binding || le32(noteIndex) || role)`;
8. `keyImage` not in `m_spent_keys`; insert on push, erase on pop (same set as `KeyInput`, so claim and refund
   of one note are mutually exclusive);
9. one signature, `check_signature(prefixHash, R_B, sig)`.

(7) makes `keyImage` the true `q·Hp(key)`; without it Bob could refund with a fresh image after Alice claimed.
Mempool: same checks, plus pool key-image conflict.

### 5.2 Gates and v10 parity
- Refused for `blockMajorVersion < 11` in Core.cpp next to 548-563 and in the block path (both keptByBlock and
  not). Pre-v11: 1.10.x fails to parse tag 0x9 (unknown variant), 1.11 parses then refuses — same verdict, no
  fork. Needs a differential test in the `HeatwaveRefusalDifferentialTest` style covering the keptByBlock path.
- No change to `KeyInput`, `KeyOutput`, fee, ring or 0x1D rules. Blocks below 1,111,112 replay unchanged.
- swapd gate: replace `newSwapRefusal` (SwapTxBuilder.cpp:126-131) with: `NOTE_SPLIT` swaps start only when
  `blockMajorVersionAtHeight(next) ≥ 11`. Pre-fork pause length is an owner question.

### 5.3 Old `TransactionInput/OutputSwapEscrow`: keep valid at v11
None exist on mainnet (refused before v11, Core.cpp:548-563). Refusing them at v11 is a consensus change with no
safety gain, could invalidate testnet v11 history (height 30+), and matches the owner's stance against needless
v11 refusals. swapd stops producing them.

---

## 6. Tests

Amounts (COIN = 1e7 atomic): N=1 → 10 XFG = [1e8]; N=2 → 13 XFG = [1e8, 3e7]; N=7 → 1444 XFG
= [1e10, 3e9, 1e9, 3e8, 1e8, 3e7, 1e7] atomic. Each mutation must make its test fail; restore and re-run.

### 6.1 Unit (src/SwapDaemon/tests, src/crypto tests)
| Test | Asserts | Mutation it must catch |
|---|---|---|
| tweak_distinct | `Q_i` pairwise distinct, N=32 | drop `i` from τ |
| tweak_binds_terms | changing h, R_B, amount, β changes Q_i | drop any field from τ |
| partial_ki_sum | `KI_A,i + KI_B,i == q_i·Hp(Q_i)` | Alice omits τ_i |
| presig_equations | r̃ satisfies both shifted equations; r̃+t passes `check_ring_signature` | use Hp(J) instead of Hp(Q_i) |
| presig_needs_t | r̃ alone fails `check_ring_signature` | adaptor dropped (k without t) |
| dleq_T_per_note | DLEQ(G,T;Hp(Q_i),T'_i) verifies; T'_j for j≠i fails | check DLEQ against wrong base |
| bob_partial_verify | forged s_B rejected | skip partial check |
| decoy_seed_private | decoy (c,r) not reproducible from prefix alone | revert to `cn_fast_hash(prefixHash)` seed |
| nonce_commit | reveal ≠ commit rejected; missing commit rejected | skip commit compare |
| nonce_single_use | second sign with consumed nonce refused after reload | clear `nonceConsumed` on load |
| split_notes | amounts canonical, sum exact, N≤32, non-multiple of 1000 refused | allow remainder |

### 6.2 Integration (CoreTests harness, like tests/CoreTests/AuntPolCoreTests.cpp:4428)
For N ∈ {1, 2, 7}: fund F with ordinary inputs → (a) cooperative adaptor claim mined, key images spent;
(b) unilateral refund (0x9) at h mined; (c) cooperative refund mined. Assert output count, fee floor, 0x09
filler, no 0x1D in F/claim, payout keys distinct.

### 6.3 Adversarial
| Case | Expected | Mutation |
|---|---|---|
| Wrong per-note secret (Bob's T'_i uses t' ≠ t, or forged DLEQ) | Alice refuses before CTR lock | skip DLEQ_T check |
| Partial claim (tx with N−1 notes) | swapd never builds; Bob refuses to sign a prefix not spending all N | drop input-count check in Bob's sign path |
| Reused key (τ without i) | F refused by `keyOutputsAreDistinct` | remove v11 distinct check (3801) |
| Refund before h | refused | drop height check (5.1 #5) |
| Refund after claim | refused, key image spent | drop `m_spent_keys` lookup (5.1 #8) |
| Claim after refund | refused | same |
| Refund with fake keyImage | refused | drop `keyImage == kiA + kiB` or DLEQ checks (#6, #7) |
| Torsioned kiA | refused | drop subgroup check (#2) |
| Q mismatch (wrong R_B/h in input) | refused | drop #4 |
| Refund input pre-v11, keptByBlock and pool | refused; 1.10 and 1.11 agree | drop v11 gate |
| Prefix changed after Bob's partial | completed sig fails | Bob signs hash of different prefix |
| Reorg of F after t reveal | Alice re-runs session with Bob; no nonce reuse | reuse nonce on rebuild |

---

## 7. Owner questions (cannot be derived from code)
1. **GATE-1:** approve the new consensus input 0x9 (R1) — or take fallback R2 (§8), which leaves escrow notes
   visibly typed.
2. Claim fee: accept unenforced separate 0x1D by Alice, or put 0x1D in the claim tx (enforced by Bob's
   co-signature, but marks the claim), or have Bob pay both 1% fees and price it into the rate.
3. Staging tx (extra tx and fee per swap) vs a new wallet RPC that pays raw one-time keys.
4. Pause for new swaps before the fork (today ~179 blocks) or none.
5. Testnet: keep or reset existing `SwapEscrow` history.
6. N cap (spec: 32).
7. Bob-offline-after-reveal reorg risk: accept, or require a second presigned ring set per note.
8. Unilateral refund is visible (0x9). Accept, given cooperative refund and claim are not.

## 8. Fallback R2 (no consensus change)
Note-split `TransactionOutputSwapEscrow` outputs funded by an ordinary-input F, per-note `claimKey = Q_i`,
MuSig2 adaptor per note, existing `validateSwapEscrowInput`. Needs: multi-note planning in fundEscrow, D3 fix,
per-note claim signatures. Fails requirement 4 (every escrow note is a typed output).
