# Contributing to Fuego Suite

Fuego Suite is the C++/Go/Rust node suite for the Fuego (XFG) privacy blockchain
banking network: the daemon, CLI wallet, TUI, swap daemon, and MCP server.

## Reporting issues

- Search existing issues before opening a new one.
- Include your OS, compiler/toolchain versions, and the exact build command that failed.
- For a consensus or wallet bug, include the block height or transaction hash involved.

## Proposing changes

1. Fork the repository and create a feature branch.
2. Build locally with `make -j$(nproc)` (CMake 3.16+, Boost 1.86+, OpenSSL 3.x/4.x) before opening a PR.
3. Keep changes scoped: one feature or fix per PR.
4. Any change touching `src/CryptoNoteCore/`, `src/crypto/`, `contracts/`, or `fuego-swapd-adaptor/`
   (consensus, cryptographic primitives, or on-chain economics) needs extra scrutiny — explain the
   consensus or economic impact in the PR description.
5. Add or update `CHANGELOG.agent.md` for source changes, per this repo's `AGENTS.md`.

## Code style

- C++17, C99 for C files. Match existing naming conventions (see `AGENTS.md`).
- No speculative abstractions; keep diffs surgical and traceable to the stated change.

## Security

Do not open a public issue for a security vulnerability. See `SECURITY.md`.
