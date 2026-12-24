# Explorer frontend moved to usexfg/xfg-explorer (stats branch)

The stats explorer frontends no longer live in fuego-suite. Their
canonical home is the **`stats` branch of usexfg/xfg-explorer**:

- `charming/` — Charming app (`ui.js`, `styles.css`, `server.js`, `package.json`)
- `cloudflare/` — Cloudflare Worker mirror (orange instance identity)
- `bridge/` — read-only local bridge in front of `fuegod`

Publish/deploy from an xfg-explorer checkout (see its README). The
tunnel origin placeholders (`YOUR-TUNNEL-ORIGIN`) must be substituted
locally before publishing and not committed.

What stays in fuego-suite is only what the daemon must serve:

- `src/CryptoNoteCore/Blockchain.{h,cpp}` — `getFciSnapshot()`
- `src/Rpc/CoreRpcServerCommandsDefinitions.h` / `src/Rpc/RpcServer.cpp`
  — `get_network_summary` fields: `tvl`, `xfg_supply` (incl.
  `circulating_supply`), the `fci` group, `recent_blocks`
- `docs/api-reference/overview.mdx` and `mcp/fuego-mcp-server/` —
  RPC documentation for those fields

If a bridge process was started from the old
`fuego/charming/bridge.mjs` path, restart it from the xfg-explorer
copy (`bridge/bridge.mjs` there) at the next restart.
