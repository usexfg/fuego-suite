# Fuego Suite v1.11.00 HEATWAVE

Release body for the GitHub release of 1.11.00. Full feature notes: `docs/releasenotes/RELEASE_NOTES_V11.md`.

## Upgrade notice

**Upgrade every node.** Fuego 1.10.11 nodes carry two remote crashes. Any peer can stop a 1.10.11 daemon by gossiping a signed swap BID and a crossing ASK of the same amount: the relay order book erased past the end of its bid ladder. 1.11.00 fixes it. The second is audit finding H-1. Any P2P peer or mempool submission could send a transaction that spends the same key image twice. It passed the input check, then the connect-path rollback threw an uncaught `boost::bad_get` and the daemon terminated. 1.11.00 rejects such a transaction before it reaches the connect path, wraps the connect call in a barrier, and tracks exactly what it inserted so a failed connect rolls back cleanly.

**First start rebuilds the block cache.** The cache archive version moved from 10 (1.10.11) to 31. A node that finds another version ignores the cache and rebuilds it from the chain database. Expect the first start to take longer than later starts. Do not delete the blockchain data files.

**Testnet wipe.** The BUY maker rebate is now paid as HEAT on withdraw from v11. Testnet blocks that withdrew a BUY order without its rebate are invalid under this rule, so every testnet node must delete its testnet data and resync from genesis. The XFG fee-share rule (buy pool HEAT up to the band, mint the rest) also changes the pool state a v11 epoch close and a v11 fee settlement produce, and each block carries that state, so the same wipe covers it. The per-side atomic swap fee and the refusal of outputs paid to the vault key change v11 transaction validity as well.

**Activation.** Mainnet block version 11 activates at height 1,111,111. Upgrade before that height. Testnet runs v11 from block 30 and v12 from block 1000. The testnet was relaunched on 2026-11-19: every testnet node deletes its `testnet_*` blockchain, index, cache and pool files before starting the new binary.

## What is in v1.11.00

- HEAT flatcoin, minted by burning XFG at the Hearth pool TWAP price, with a 1% mint premium that funds both AuntPoL legs. AuntPoL pairs only when the pool spot is within 2% of both the 8-block and the epoch median price.
- Hearth exchange: per-block call auction plus constant-product AMM, limit orders, balanced LP deposits, 1% taker fee.
- Fuego Cost Index: miner basket votes are recorded; the hearthstone re-base and FCI block rewards start at v12.
- Public audit API (`/get_public_audit`) and `/heat_metrics`.
- Treasury vault drain fix (R2-1) and audit rounds 1 and 2 remediation.
- SwapXFG dynamic pair catalog.
- Aliases open at v12, not v11.

## Fixes made during release readiness (2026-12-01)

Each item has an entry in `CHANGELOG.agent.md`.

- **HEAT mint pricing.** A mint is priced by its declared burn only. Before the fix, a re-mint burn or CD creation fee withheld from the mint could be counted as extra burn, so the mint was priced above its declared burn. Regression tests added; reverting the fix fails them.
- **Dev fund address and v10 alias fee.** The 1.10.11 dev fund address and the 1.10.11 alias fee rule (any key output of at least 1 XFG) are restored for blocks before v11, so a 1.11 node replays mainnet v10 aliases exactly as 1.10.11 does. The placeholder address and the view secret in `CryptoNoteConfig.h` are removed.
- **Re-mint burns inactive until v12.** Every node refuses a transaction carrying a re-mint burn, the quarterly re-mint coinbase output does not exist, and `dev_donate` refuses in SimpleWallet, walletd and WalletGreen. Mainnet alias registration waits for a v12 payout rule that needs no view secret.
- **The atomic swap fee comes from the block, not from an RPC call.** Each side pays 1% of the escrow amount x: consensus withholds `floor(x / 100)` from the funding transaction's surplus and again from the claim's surplus, and withholds nothing at a refund. The claim pays the claimer exactly x minus that fee, and the miner gets the 0.0008 XFG minimum fee out of it. For a 100 XFG swap the funder pays 100 + 1 + the funding network fee. On a claim the claimer receives 99; the protocol keeps 0.9992 at the claim (1.9992 in total) and the miner gets 0.0008. On a refund the funder gets 100 minus the network fee and the protocol keeps 1 in total. A v11 escrow below 900,100 atoms is refused. The fee is enforced on v11 direct swap escrow outputs only. A legacy MuSig `KeyOutput` escrow is spent as an ordinary ring spend that consensus cannot tell from any other, so escrows funded by 1.10.x pay no protocol fee at v11, and a modified client that funds a legacy `KeyOutput` escrow instead of a v11 direct escrow pays none either. `/addswapfee` is retired, and the treasury outputs that 1.10.x swaps created on mainnet are publicly spendable (the first one) or frozen (the rest); `fuego-chainscan` counts them.
- **The XFG fee share buys HEAT up to a price band, then mints the rest.** The XFG CD share of Hearth fees and of atomic swap fees waits as pending XFG. At the epoch close it buys pool HEAT on the curve while the pool prices HEAT within 3.33% of the dearest oracle median, the remainder is burned 50/50 (Eternal Flame and SWF) and HEAT is minted for it at the lower of the oracle price and the pool spot. `/get_public_audit` and `/heat_metrics` report `cd_fee_xfg_pending`, `cd_fee_xfg_bought_heat_total`, `cd_fee_heat_bought_total`, `cd_fee_xfg_burned_minted_total` and `cd_fee_heat_minted_total`; the burned part is inside `xfg_removed_from_circulation_total`. The settlement record is undone on a reorg and cached; tests cover pop and re-push, restart then pop and rebuild.
- **walletd authentication.** walletd refuses to start with an empty `--rpc-password` on a non-loopback bind address. Basic-auth, swap-control and SwapDaemon secret comparisons are constant time.
- **WalletGreen.** HEAT, deposit and order entry points are serialised, so two concurrent calls on one wallet cannot select the same input. A second withdraw for one limit order is refused. Plain XFG sends no longer return a garbage `firstDepositId`.
- **WalletLegacy.** Funds received on a funsa subaddress stay in the balance after the wallet is closed and reopened. `add_liq` with too little unlocked HEAT reports the error instead of terminating the wallet.
- **SwapXFG.** The relay order book accepts executable pairs only. A full fill of the best bid no longer erases `end()` (a crash reachable from a gossiped order). The XFG refund deadline uses the fastest plausible block interval. The accept path applies the minimum counterparty window.
- **SwapXFG direct swaps (v11).** Each party checks every on-chain escrow term (amount, claim key, refund key, adaptor point, refund timeout) before it commits anything, and Alice locks the counterparty coin only after the XFG escrow has 6 confirmations. Before this, a counterparty could fund an escrow with a refund timeout one block away, refund it and still claim. The timelock margin scales with each chain's confirmations. Funding draws on several wallet outputs, pays the network fee and returns change; the signed funding transaction is saved before broadcast, and inputs reserved by one swap are never selected by another. Claims and refunds pay the owner's normal wallet address. The minimum swap is 0.1 XFG and amounts must be multiples of 0.01 XFG, so no payout leaves dust. Swap protocol version 5: peers on older versions are refused. Sol, TON and SIA lock checks refuse a lock with missing fields.
- **Block cache and swap escrows.** The block cache now stores the swap escrow index, and a cache rebuild clears it first. Before this, a node that restarted, or rebuilt its cache after a block with a swap escrow, rejected valid blocks spending that escrow.
- **Console wallet.** Prompts exit on end of input instead of looping.
- **MCP server.** `npm audit fix` took the dependency tree from 10 advisories to 2: esbuild (low, `npm run dev` only) and zod (high, not reachable from `src/`, fix needs a major version bump).

## Known limits

- Feature to scenario gaps are listed in `RELEASE_NOTES_V11.md`: FCI, AuntPoL, the Hearth fee split and the audit API have no end-to-end scenario, and the 80/20 atomic swap split has no test found by name.

## Verify your download

Every archive and the AppImage carry a signed build provenance attestation created by the release workflow. Verify with the GitHub CLI:

```
gh attestation verify <file> --repo usexfg/fuego-suite
```

For a Docker image:

```
gh attestation verify oci://ghcr.io/usexfg/fuego-suite:1.11.00 --repo usexfg/fuego-suite
```

`SHA256SUMS` lists the SHA-256 of every archive. It proves integrity only. The attestation proves which workflow built the file.

## Platforms

| Platform | Asset |
|---|---|
| macOS Apple silicon | `xfg-macos-apple-1.11.00.zip` |
| macOS Intel | `xfg-macos-intel-1.11.00.zip` |
| Linux amd64 | `xfg-linux-amd64-1.11.00.tar.gz` |
| Linux arm64 (Raspberry Pi) | `xfg-linux-arm64-1.11.00.tar.gz` |
| Linux AppImage (amd64) | `xfg-linux-appimage-1.11.00.AppImage` |
| Windows x64 | `xfg-win64-1.11.00.zip` |
| Docker amd64 and arm64 | `fuego/fuego:1.11.00`, `ghcr.io/usexfg/fuego-suite:1.11.00` |

Each archive holds the daemons, `fuego-tui` and `swapxfg`.

## Checksums

Paste the `SHA256SUMS` content here when the assets are attached.
