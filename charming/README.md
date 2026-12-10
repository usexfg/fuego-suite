# Fuego Network Stats (Charming app)

A single-page stats dashboard for the Fuego network, backed by the daemon's
`get_network_summary` aggregate RPC (XFG + HEAT + node groups in one pull).

| File | Purpose |
|------|---------|
| `package.json` | Charming app manifest; declares the public HTTPS origin the server may fetch |
| `server.js` | Two read-only ops: `getNetworkSummary` (full pull) and `getChainTip` (cheap `/getheight`) |
| `ui.js` | Renders the summary; checks the tip once a minute and re-pulls only when the height advances |
| `styles.css` | Self-contained theme (the host shell's utility classes are not relied on) |
| `bridge.mjs` | Optional local helper: serves a status page on `GET /` and proxies `POST /<rpc>` to the daemon |

## Data path

```
Charming server op ──HTTPS──> tunnel ──> bridge :18180 ──> fuegod core RPC :18182
```

Charming requires a **public HTTPS origin** for outbound fetch. A tunnel on the
node works; the origin must match `charming.permissions.server.fetch` in
`package.json` exactly (scheme + host, no path).

## Local bridge

```sh
# daemon on a private port, bridge on the tunnel-facing one
./fuegod --rpc-bind-ip 0.0.0.0 --rpc-bind-port 18182
FUEGO_RPC_UPSTREAM=http://127.0.0.1:18182 BRIDGE_PORT=18180 node bridge.mjs
```

Why the extra hop: the bare tunnel URL is what people click. Without the bridge
it answers `Requested url is not found` (fuegod has no `/` route). With it, `/`
is a live status page and every RPC path still works.

The tunnel is public, so the bridge forwards **only** read-only endpoints:
`/get_network_summary`, `/getheight`, `/getinfo`, `/peers`. Everything else is
refused with 403.

## Republish

```sh
PUT https://charm.ing/app/{id}   # If-Match: W/"<revision>", Idempotency-Key: <unique>
```

then poll `GET https://charm.ing/api/v1/app-builds/{buildId}` until `published`.
