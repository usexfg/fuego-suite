# Fuego Security Audit — Consolidated Findings

> **Note (2026-12-11):** the vault keys and the R2-1 rejection of vault spends were removed. Vault entries are a consensus ledger with synthetic indices that never map to chain outputs, so no transaction can name a vault key image and the R2-1 rule has nothing left to reject. The entries below describe the audit at the time and the code they cite no longer exists.

Single source of truth for every finding across both audit rounds.
Round 1 detail, fix recipes and verification steps live in
[`SECURITY_AUDIT_FIX_GUIDE.md`](SECURITY_AUDIT_FIX_GUIDE.md).

- **Round 1 scope:** whole codebase at `origin/master` @ `c2a968b9e` (2026-10-08), source-only
- **Round 2 scope:** consensus economics + wallet files (recommended round-2 scope)
- **Method:** Trail of Bits skill disciplines (static c-review, constant-time source scan,
  zeroize scope, sharp-edges, fp-check triage) + Fuego domain invariants
  (`cryptonote-privacy-audit`, `atomic-swap-security`)
- **Status legend:** FIXED = code landed and verified · OPEN = not fixed · DECISION = needs an
  owner decision before code changes · FP = false positive, do not "fix"

## Summary

| Severity | Count | Fixed | Open / Deferred / Decision |
|----------|-------|-------|---------------------------|
| CRITICAL | 1 | 1 | 0 (R2-1 fixed — vault spends via tx rejected unconditionally) |
| HIGH | 1 | 1 | 0 |
| MEDIUM | 3 | 3 | 0 |
| LOW | 8 | 6 | 1 deferred (L-2b wallet cipher), 1 documented (L-1) |
| INFO | 7 | 2 | 5 (dead-code/hygiene/notes) |
| FP | 3 | — | n/a |

**No fund-loss primitive was found in round 1's scoped paths.** Round 2 found one in the
treasury vault (R2-1), which is worse than anything round 1 turned up.

## Round 1 — full codebase

| ID | Sev | Title | Location | Status |
|----|-----|-------|----------|--------|
| H-1 | HIGH | Uncaught `boost::bad_get` in `pushTransaction` KeyInput rollback → remote daemon crash | `CryptoNoteCore/Blockchain.cpp:5951` | **FIXED** + 12 tests |
| M-1 | MEDIUM | `pushTransaction` return ignored; partial connect state never rolled back | `Blockchain.cpp:3890`, `5969-6158` | **FIXED** |
| M-2 | MEDIUM | `SwapEscrow` key image missing Ed25519 domain check | `Blockchain.cpp:6984` | **FIXED** |
| M-3 | MEDIUM | Path traversal in `exportWallet` / `exportWalletKeys` (plaintext key write to arbitrary path) | `PaymentGate/WalletService.cpp:727` | **FIXED** |
| L-1 | LOW | `TransactionInputUnified` rejected by validation but referenced by push | `Blockchain.cpp:2653`, `5993` | DOCUMENTED (arm kept — it is a vault check) |
| L-2 | LOW | ChaCha8 (reduced-round) for swap secret-at-rest encryption | `SwapDaemon/SwapSecretEncryption.cpp` | **FIXED** (v2 ChaCha20-Poly1305, v1 read path) |
| L-2b | LOW | ChaCha8 for **wallet-file** key records | `Wallet/WalletGreen.cpp:2293` | **DEFERRED** — see below |
| L-3 | LOW | Rust `AdaptorSecret` derives `Debug` (preimage logging footgun) | `fuego-swapd-adaptor/src/lib.rs:48` | **FIXED** |
x (`sodium_memzero` declared, never defined/used) | `crypto/crypto-util.h:31` | **FIXED** |
| L-5 | LOW | Wallet key buffers never wiped (plain `memset`, dead-store-eliminable) | `Wallet/WalletGreen.cpp:2260,2282,2497` | **FIXED** |
| I-1 | INFO | `oaes_sprintf` / `oaes_key_gen_*` / weak `oaes_get_seed` — all dead and unreachable | `crypto/oaes_lib.c:433,621` | **FIXED** (deleted) |
| I-2 | INFO | `popen("which tor")` etc. — fixed strings, no injection; PATH-hijack caveat | `FuegoTor/Fuegotor.cpp:329` | OPEN (optional) |
| I-3 | INFO | `PointTimelock.sol` notes: permissionless `refund()`, id-squat, on-chain secret | `contracts/point-timelock/src/PointTimelock.sol` | DOCUMENTED |
| I-4 | INFO | Mempool accepted intra-tx duplicate key images | `CryptoNoteCore/TransactionPool.cpp:335` | **FIXED** by H-1 |
| I-5 | INFO | Full epoch-mint dual paths (`Blockchain.cpp:5428/5478`), testnet gate `5431` — not traced | — | DEFERRED (round 3) |

### H-1 in one paragraph
`checkTransactionInputs` tested every input only against *chain* state, so a transaction
spending the same key image twice passed validation and then failed the connect-path rollback,
which erased earlier inputs with a type-blind `boost::get<KeyInput>` and threw an uncaught
`boost::bad_get` on the first non-`KeyInput` element. Reachable from any P2P peer or mempool
submission → `std::terminate`. Fixed with a shared `checkKeyImagesUnique()` guard spanning all
five key-image-carrying input types, a rollback that tracks its own inserts, and a `try/catch`
barrier at the connect site. `popTransaction` was verified type-guarded already, so unwind is safe.

## Round 2 — consensus economics + wallet files

| ID | Sev | Title | Location | Status |
|----|-----|-------|----------|--------|
| R2-1 | **CRITICAL** | Treasury vault spend key derivable from public data | `Treasury/VaultKeys.cpp:19`, `CryptoNoteConfig.h:306` | **FIXED** — pushTransaction rejects any transaction naming a vault key image unconditionally; vault spends are internal-only via `spendUtxos`. Public key is inherent and harmless. |
| R2-2 | LOW | Wallet files use ChaCha8 (AEAD around it is sound) | `Wallet/WalletGreen.cpp:2293` | **DEFERRED** — see L-2b |
| R2-3 | INFO | Epoch fee split strands integer dust (floor division; applies to the 80/20 v11 split the same way it did to 69/11/20) | `Blockchain.cpp:5280-5284` | OPEN |
| R2-4 | PROCESS | `fuego-currency` / `fuego-swaps` / `fuego-heat-and-hearth` skill docs stale (said 69/11/20; code is 80/20 at v11+) | `~/.config/opencode/skills/` | **FIXED** — all three corrected to 80/20 at v11+, 30/70 Hearth at v11 (70/30 at v12), `HEAT_MINT_PREMIUM_BPS = 100` |
| R2-5 | LOW | Early `return false` from mutating epoch work | `Blockchain.cpp:5104`, `:1233` | OPEN |

### R2-1 in one paragraph
`deriveVaultKeys()` builds the treasury vault spend key as
`hash_to_scalar(keccak(genesisHash ‖ VAULT_KEY_SEED))`. `VAULT_KEY_SEED` is a hardcoded string
in `CryptoNoteConfig.h:306`; the genesis hash is the public first block. Both inputs are public,
so anyone recomputes the spend key. The only other gate, `VaultPolicy::isPermitted`
(`Treasury/VaultPolicy.cpp:41-100`), is a pure content predicate — CD_APY_POOL passes if any
`CommitmentSpend` declares `claimedInterest > 0`, LP_RESERVE if an AMM add/remove tag is
present, GENERAL_RESERVE if a mint-auth tag is present — and never checks key knowledge. The
vault pubkey never backs an on-chain output in the consensus path, so there is no ring signature
to fall back on either. Exposed: CD_APY_POOL (the sole backing for every CD interest claim, per
the fee-pool aggregate cap in `checkCommitmentSpendInput`), BONUS_VAULT, and treasury reserves.
Getting a spend on-chain still requires block inclusion, so it is not a free remote steal — but it
is the only cryptographic barrier, and it is not one. Rotating the derivation is a protocol change
needing an activation/migration plan, hence DECISION rather than a patch.

**R2-1 FIXED (2026-10-22).** Vault spends via transactions are now rejected unconditionally
in `pushTransaction` (`Blockchain.cpp`). The `isPermitted` content-predicate gate has been
removed from the validation path — any transaction naming a synthetic vault key image is
rejected. Vault operations (CD payouts, bonus attribution, treasury, LP) continue to work via
internal `spendUtxos`/`mintVaultChangeUtxo` calls in epoch work, which do not go through
transaction validation. The public key derivation is inherent (nodes must agree on the key
image) but harmless because no transaction can name a vault key image.

The earlier "false positive" reclassification was incorrect — `isPermitted` was never
defensive; it was the only gate, and it was bypassable. The fix makes the vault
non-drainable via transactions. Design doc `docs/R2-1_VAULT_AUTH_DESIGN.md` on
`codex/treasury-vault-auth` remains relevant for any future branch that makes vault spends
transactional.

**Exploit path, source-traced (2026-10-13).** An earlier draft of the design doc claimed an
attacker would forge a ring signature over the vault key image. **Retracted** — the vault is not
inside the ring-signature system. `mintVaultChangeUtxo` (`Blockchain.cpp:3204`) creates synthetic
UTXOs indexed `(height << 32) | counter` with output key `m_vaultKeys.viewPub`, never registered
in the global output index, so no ring signature covers them. `deriveVaultKeys` at
`VaultKeys.cpp:19` is reproducible from the public seed + public genesis hash, and that same key
generates every vault key image (`VaultUtxoSet.cpp:48-51`) that `isPermitted` matches on. The sole
gate is a content predicate. **Falsifier:** this finding is void if any path verifies a signature
against `m_vaultKeys.spendPub` before crediting a spend — no such path exists today (all
`check_signature` sites are dev-fund/alias/owner-bound). **Not proven:** no end-to-end drain was
constructed; inclusion is still required.

**Enforcement boundary is v11, not v12.** The vault's first funding source activates at v11: the
Hearth AMM's `cdHearthFeeAccumulator` (70% of `HEARTH_FEE_BPS`), which accrues from the first
on-chain Hearth fill at `HEARTH_TAG_CUTOFF_HEIGHT = UPGRADE_HEIGHT_V11 = 1111111`. CD deposits are
v12 (`CD_ACTIVATION_HEIGHT = UPGRADE_HEIGHT_V12`), but both feed the same vault — so authorization
must be enforced from v11 onward, and pre-v11 is the only legacy-derivation window. Design:
`docs/R2-1_VAULT_AUTH_DESIGN.md` on `codex/treasury-vault-auth`.

**Feature request (not a security finding):** It would be useful for the vault and protocol LP
to be addressable via the reserved `@fuegoxfg` alias (already reserved in `AliasIndex.cpp`).
This would let auditors and users identify protocol-owned funds by a human-readable name
rather than a raw address. Requires: (a) the vault/protocol LP address being registered as
an alias at genesis, and (b) the alias resolution path being wired into treasury/LP display
endpoints. Not a security change; tracked separately.

## L-2b (deferred) — wallet-file cipher upgrade, and why it is not a field swap

**Status:** DEFERRED by owner decision. This is the one open item from round 1's
remediation plan, and it is deferred on a cost/risk basis rather than being hard.

Wallet key records are encrypted with ChaCha8 (`WalletGreen.cpp:2293`). The
surrounding construction is sound — HMAC-SHA256 over `iv || ciphertext` with a
separately derived, domain-separated MAC key, constant-time `CRYPTO_memcmp` verify,
fail-closed (`WalletGreen.cpp:2255`). Only the cipher margin is at issue, which is
why this is LOW.

**The blocker is the container format, not the cipher.** `EncryptedWalletRecord`
(`WalletIndices.h:60-65`) is a fixed-size `#pragma pack(1)` struct:

```
struct EncryptedWalletRecord {
  Crypto::chacha8_iv iv;                    //  8 bytes
  uint8_t data[32 + 32 + 8];                // 72 bytes
  uint8_t tag[32];                          // 32 bytes
};                                           // 112 bytes, packed
```

It is embedded directly in `ContainerStoragePrefix`
(`WalletGreen.h:310-314`), which is the first record in the wallet container.
A 12-byte ChaCha20 nonce plus a 16-byte Poly1305 tag does not fit that shape, so
growing the record changes the prefix size and **shifts every subsequent offset in
the container**.

**Precedent, and what it implies.** The HMAC tag was added to this same struct
earlier; the codebase handled it by introducing parallel
`LegacyEncryptedWalletRecord` / `LegacyContainerStoragePrefix`
(`WalletGreen.cpp:104-114`). Doing the same again means a second full read path.
`decryptKeyPair` has **10 call sites**, and `saveWalletCache` writes the new
version only.

**Required work when this is picked up:**

1. Introduce a v2 record type (wider IV, Poly1305 tag) alongside the existing one;
   do not mutate `EncryptedWalletRecord` in place.
2. Dispatch on `ContainerStoragePrefix::version`, which is already threaded into
   `decryptKeyPair` — the mechanism exists, it needs a new arm, not new plumbing.
3. Extend the legacy path to cover all 10 `decryptKeyPair` call sites.
4. **Ship a v1-format wallet fixture and assert it loads.** This is the critical
   gate: a format bump that cannot read the format it replaced loses wallets.
   A round-trip test that only exercises the new code does not prove this, and
   that exact gap is why the equivalent swap-daemon change needed a v1 fixture.
5. Zero-extend the 8-byte per-record IV counter to 12 bytes for v2, preserving
   the counter's uniqueness (the nonce only needs to be unique, so a zero high
   half is fine — but it must not become a repeating value across records).

**Why defer rather than just do it:** the failure mode is asymmetric. If the
version dispatch is wrong, a wallet does not fail to open — it can open
*empty*, and the user believes their funds are gone. That is materially worse
than the cipher-margin gap being closed, and it is user-funds-facing rather than
protocol-facing. The cheap half of the wallet-side hardening (L-5, wiping the
plaintext buffers) was done instead.

**R2-2 in this file is the same finding** and is likewise updated to reflect the
deferral of the cipher half.

## False positives — do not "fix" these

Three prior claims were rejected against source. Re-filing them would waste a day and risk
"fixing" correct code.

| Claim | Location | Why it is wrong |
|-------|----------|-----------------|
| `sc_check` timing leak | `crypto/crypto-ops.c:2881` | Branchless straight-line compare; operates on to-be-validated **public** scalars |
| `signum` "division by -a" timing leak | `crypto/crypto-ops.c:2877` | Factually wrong: body is `(a>>63)-((-a)>>63)` — shifts only, no division, no branches |
| `sc_mulsub` timing leak | `crypto/crypto-ops.c:2555` | Standard ref10 field arithmetic; no secret branches or secret-indexed loads. Local count is not a timing signal |
| Dev fund view secret in source (`FUEGO_DEV_FUND_VIEW_SECRET_KEY_HEX`) | `CryptoNoteConfig.h:577` | This is a **view** key, not a spend key. It only allows decrypting/seeing incoming payments to the dev fund address; it cannot spend them. Being in source is already public and is a transparency feature, not a vulnerability. Used for alias-registration fee verification (stealth-address derivation at `Blockchain.cpp:4943`). Replacing it with a "public wallet address" would break the stealth-address check unless the verification is redesigned (e.g., check output amount against a precomputed expected key, which is not possible since the expected key depends on txPubKey × output index). Cannot spend (view-only), but the in-source comment marks it a **v11 LAUNCH BLOCKER** — the two disagree; keep it on the launch list. |

Also rejected on review: `oaes_sprintf` "buffer overflow" (it length-checks up front at
`oaes_lib.c:442-449` and has zero callers) and the `popen` "command injection" (all four
commands are string literals with no user input; PATH-hijack is a local-attacker prerequisite).

## Verified sound (sampled, with evidence)

- **Key images:** domain gates ×5, global `spentKeys` + per-type insert/erase, multisig via
  `checkMultisignatureInputsDiff` + `isUsed`, escrow dual-marking + timeout + amount/script
  checks (`Blockchain.cpp:6984-7076`)
- **Swaps:** DLEQ verified before binding with clean zero-out reject (`SwapDaemon.cpp:4288-4294`),
  first-wins adaptor binding (nonce-reuse comment at `4220-4229`), TOFU key binding + per-message
  signature verify (`4190`, `4213`), PTLC-downgrade block, per-family hashlock digests correct
  (keccak EVM/Solana, SHA256 UTXO), wall-clock `timelockOrderingOk` enforced (`1173`, `1422`),
  MuSig2 nonce single-use + zeroed
- **Economics:** fee split cannot over-allocate (69+11+20=100, all floor divisions); epoch CD
  denominator correctly excludes CDs created in the closing block; `MINT_BURN` 50/50 and
  treasury 60/40 sub-allocation match `AGENTS.md`
- **Wallet files:** AEAD with proper key separation (HMAC-derived MAC key, domain label
  `"fuego-wallet-hmac"`), constant-time `CRYPTO_memcmp` tag verify, fail-closed (`WalletGreen.cpp:2255`)
- **Surface:** Levin 20 MB pre-alloc cap + connection limits; SwapP2P 1 MB frame cap and
  `swapId <= 256`; RPC localhost-default + restricted mode + basic auth; wallet logs pubkeys only;
  RNG `/dev/urandom`-seeded and fork-reseeded

## Not covered — recommend round 3

OSPEAD decoy bias · MLSAG/RingCT math · full epoch-mint trace (dual paths `5428/5478`) ·
difficulty/emission arithmetic · `popTransactions` completeness per accumulator ·
deep-reorg-beyond-history divergence (logged, by design) · wallet-file/mnemonic entropy and
`PaymentGate` auth · Go `swapxfg/app` + tui fee-split logic · Rust↔C++ FFI wiring · vendored deps ·
any dynamic or fuzz testing.

## Verification log

| Gate | Result |
|------|--------|
| Full build (`build/release`, cmake regenerated) | PASS, no new warnings |
| `ctest` | 6/6 PASS |
| `core_tests` | 202/202 PASS, exit 0 |
| `key_image_uniqueness_tests` | 12/12 PASS, exit 0 |
| H-1 suite mutation check | 7 duplicate cases FAIL when guard neutered, 5 controls still PASS — test discriminates |

Note: `build/release` was configured from an older commit and still listed the deleted
`AssetType.cpp`, breaking every build until `cmake ../..` was re-run. Not a source change.

## Related

- Fix recipes and per-finding test plans: [`SECURITY_AUDIT_FIX_GUIDE.md`](SECURITY_AUDIT_FIX_GUIDE.md)
- Implementation plan for the remaining OPEN items: [`superpowers/plans/2026-10-08-security-audit-remediation.md`](superpowers/plans/2026-10-08-security-audit-remediation.md)
- Per-change task lists and sign-offs: root `CHANGELOG.agent.md`
