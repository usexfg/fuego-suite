# Security Policy

Fuego Suite handles private keys, wallet funds, and consensus-critical code. Treat any issue
that could lead to fund loss, double-spend, privacy deanonymization, or consensus divergence
as a security vulnerability.

## Reporting a vulnerability

Do not open a public GitHub issue for a security vulnerability.

Report privately via one of:

- Discord: https://discord.gg/5UJcJJg (DM a maintainer, do not post details in a public channel)
- Email the maintainers listed on https://usexfg.org

Include:

- A description of the vulnerability and its impact (fund loss, privacy leak, consensus split, etc.)
- Steps to reproduce, or a proof of concept
- The affected version or commit hash

## Scope

In scope: `src/CryptoNoteCore/` (consensus), `src/crypto/` (ring signatures, commitments,
adaptor signatures), `src/Wallet*/` and `src/SimpleWallet/` (key handling), `src/SwapDaemon/`
and `fuego-swapd-adaptor/` (atomic swaps), `src/Rpc/` and `src/P2p/` (network-facing surface).

Out of scope: third-party dependencies with their own upstream security process (report to
the upstream project instead).

## Response

We aim to acknowledge reports within 7 days and to coordinate a fix and disclosure timeline
with the reporter before any public write-up.
