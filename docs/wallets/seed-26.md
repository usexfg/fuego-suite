# 26-word seed

An opt-in wallet seed for new wallets. It is a wallet feature with no consensus change. Existing wallets, wallet files and 25-word seeds are untouched.

## Support

| Wallet | Create | Restore |
|--------|--------|---------|
| fire_wallet (`--generate-new-wallet <file> --seed26`) | yes | yes, menu option M accepts 25 or 26 words |
| walletd (`--generate-container --seed26`) | yes | yes, `--generate-container --restore-seed26` reads the phrase from standard input. `--show-seed26` prints the stored seed again |
| GUI and mobile wallets | no | no |

GUI and mobile wallets cannot restore 26 words yet. Until they do, a 26-word seed can only be restored with fire_wallet or walletd.

## Format

The seed `s` is 256 bits from `Crypto::rand`, a Keccak-based generator seeded from the operating system.

The phrase has 26 words from the 1626-word English list in `src/Mnemonics/english.h`:

| Position | Content |
|----------|---------|
| 1 to 24 | The entropy words |
| 25 | The version word |
| 26 | The checksum word |

### Entropy words

`1626^24` is larger than `2^256` (log2(1626) x 24 = 256.0107), so 24 words hold any 256-bit seed. `s` is read as a big-endian unsigned integer and written as 24 base-1626 digits, most significant first. Digit `d` is the index of the word. About 0.74% of 24-word sequences encode a value of `2^256` or more. The decoder rejects them with `EntropyOutOfRange`.

### Version word

The version word is the word at list index `v`. Version 1 is index 1, the word `abducts`. Index 0 and every index above 1 are unknown versions. The decoder checks the checksum first, so a typo is reported as `BadChecksum`. A phrase whose checksum is valid and whose version word is not `abducts` is reported as `UnknownVersionWord`: it was made by a different seed format.

### Checksum word

Let `i[0..24]` be the 25 word indices of the entropy and version words, each written as 2 bytes big-endian. The checksum is:

```
h = SHA-256("fuego-seed26-checksum" || i[0] || ... || i[24])
checksum index = uint32_be(h[0..4]) mod 1626
```

The checksum word is the list word at that index. A wrong, missing or reordered word gives `BadChecksum`.

### Words that are rejected

| Error | Cause |
|-------|-------|
| `WrongWordCount` | A phrase handed to the 26-word path that does not have 26 words |
| `UnknownWord` | A word that is not in the list. Words are matched exactly, with no prefix matching |
| `UnknownVersionWord` | The checksum is valid and word 25 is not the version 1 word |
| `BadChecksum` | The checksum word does not match |
| `EntropyOutOfRange` | The 24 entropy words encode a value of `2^256` or more |

Restore routes by word count: 25 words use the unchanged legacy path, 26 words use this one. Any other count is rejected. A 26-word phrase is never truncated to 25 words.

## Key derivation

```
curve root   = first 32 bytes of SHA-512("fuego-seed26-curve-root-v1" || s)
spend secret = SHA-512("fuego-seed26-spend-v1" || curve root) read little-endian, reduced mod l
view secret  = SHA-512("fuego-seed26-view-v1"  || curve root) read little-endian, reduced mod l
```

`l = 2^252 + 27742317777372353535851937790883648493`. The two key tags differ, so the keys are independent. The view key is not a hash of the spend key. `AccountBase::generateViewFromSpend` is never used for a 26-word wallet. A zero scalar is refused. Public keys are the ed25519 base point times each secret.

The curve root exists so that it can be published alone (see [Rescue](#rescue)). Whoever knows it has both curve keys, and nothing about `s`. This holds only while every other secret of the wallet, hash-based vault keys included, is derived from `s` under a tag of its own. No secret may be derived from the curve root, the spend key or the view key unless it is meant to become public with them.

Builds of the v11 development branches from before the curve root hashed both keys straight from `s`. The same 26 words give different keys and a different address in those builds. No release contained that derivation. A wallet file from such a build still opens here with its own keys, but its stored words no longer match them and are discarded on load, as described under Wallet files. Move the coins of such a test wallet with the build that made it.

## Rescue

A rescue lets an owner take their notes back after the network has stopped accepting curve signatures, because someone may be able to compute curve secret keys. `src/CryptoNoteCore/RescueClaim.h` holds the checks. No block or pool rule calls them yet, so no ticket can be filed and no claim can be made.

1. While curve signatures are still safe, the owner files a 32-byte ticket. It names a hash-based vault key and shows neither the secret nor the key.
2. After the cutoff, the owner publishes the rescue secret. A node checks the ticket, recomputes the key of each claimed note and compares it with the key on the chain.
3. The earliest ticket filed for that secret decides which vault key receives the coins.

| Wallet | Kind | Rescue secret |
|--------|------|---------------|
| 25 words | 1 | The spend secret. The view secret must be `generateViewFromSpend` of it |
| 26 words | 2 | The curve root |

```
ticket = Keccak-256("fuego-rescue-ticket-v1" || network id || kind || secret || vault public key)
```

The network id is 8 bytes little-endian, the kind 1 byte, the secret and the vault public key 32 bytes each.

Limits:

- A 25-word spend secret can be computed from the wallet's address by whoever breaks the curve. A thief can then file a ticket too, and only the earlier ticket counts. The curve root of a 26-word wallet is a hash input and cannot be computed that way.
- A claim on a 25-word wallet publishes its spend secret. Its vault key, and any position key, must therefore not be derived from that spend secret.
- Publishing a rescue secret links every note of that wallet, spent or not, for everyone. A claim needs no ring and gives none.
- An address whose spend key was drawn at random cannot be rescued by the seed. In walletd, that is every address after the container's first. The same holds for a wallet with an imported view key that is not derived from its spend key.
- Subaddresses of both forms are covered. The claim names the form and the two indices.

What a block rule still has to add before it can rely on these checks:

- Tickets show nothing about the secret behind them, so a node learns that an earlier ticket exists only when its owner publishes the vault key. A claim must wait a fixed number of blocks in which an earlier ticket for the same secret can be shown.
- No ticket filed after the cutoff may count. Otherwise a miner who sees a secret in a waiting claim could hold that claim back and file a ticket of their own.
- The claim must be signed by the vault key and must fail if the note's key image is already spent.
- The note's transaction key, output index and output key must be read from the chain, never from the claim.

## Wallet files

| Wallet | Version | Seed storage |
|--------|---------|--------------|
| WalletGreen (walletd) | 11 for seed wallets, 10 for all others | Encrypted and authenticated with the container, after the `extra` field |
| WalletLegacy (fire_wallet) | 3 for seed wallets, 2 for all others | Encrypted trailing section after the AFK lock section, behind a tombstone keys record |

Only a wallet created from a seed is written in the new format. A legacy file is never converted. Loading and saving it keeps version 10 (or 2). On load, a stored seed whose derived view key differs from the wallet's view key is discarded and logged.

A WalletGreen build that does not know version 11 refuses the file with "Unsupported wallet version".

WalletLegacy builds from before this change never checked the file version. A version 3 file therefore starts its encrypted payload with a tombstone keys record: creation timestamp 0, spend public key, spend secret key and view secret key all zero, view public key all `0xFF`. The real keys follow. An old build reads the tombstone first, finds that the view public key does not match the view secret key, and stops with "The password is wrong". It writes nothing, so the file and the seed are untouched. A seed wallet therefore shows that message in a build without seed support. The message is misleading, but the file is intact. A build with seed support requires the tombstone to match byte for byte, then reads the real keys.

A restored seed wallet records creation timestamp 0 so that it scans the whole chain. A new seed wallet records the current time.

## Test vectors

`tests/seed26_reference.py` is an independent implementation in Python. It reads the word list from `english.h` and writes `tests/data/seed26_vectors.txt` (seed, phrase, spend and view keys, curve root), `tests/data/seed26_rejects.txt`, `tests/data/legacy25_vectors.txt` and `tests/data/rescue_ticket_vectors.txt` (network id, kind, secret, vault key, ticket). The C++ tests `seed26_tests` and `rescue_claim_tests` check the production code against these files.

```
python3 -I tests/seed26_reference.py
```
