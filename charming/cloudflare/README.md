# Fuego explorer — Cloudflare mirror

This is a static/Worker deployment of the same Fuego Network Stats page
used by the Charming app. It preserves the architecture that matters:

```text
browser
  -> same-origin Cloudflare Worker routes: /api/get_network_summary, /api/getheight, ...
  -> UPSTREAM_ORIGIN (public tunnel in front of the read-only Fuego bridge)
  -> fuegod get_network_summary (one aggregate pull)
```

The Worker is a read-only allowlist proxy. It forwards only
`get_network_summary`, `getheight`, `getinfo`, and `peers`; every other
API path returns `403`, and non-POST API calls return `405`. All other
requests are served from the static `public/` assets.

## Configure upstream

Set `UPSTREAM_ORIGIN` in `wrangler.toml` (or with Wrangler/dashboard
variables) to the public HTTPS origin of the tunnel that fronts the
local read-only bridge. Do not add a trailing slash.

```toml
[vars]
UPSTREAM_ORIGIN = "https://YOUR-TUNNEL-ORIGIN"
```

## Local development

From this directory:

```bash
npx wrangler dev --port 8788
```

Then open `http://127.0.0.1:8788/` and check the browser console. The
static app calls its own `/api/...` routes.

## Temporary proof deployment

Wrangler can create an ephemeral Cloudflare account/preview with:

```bash
npx wrangler deploy --temporary
```

A temporary deployment is useful as a proof of deployment only. Claim
or recreate it under a real Cloudflare account promptly; do not treat
the temporary URL as durable production hosting.

## Permanent deployment

Authenticate and deploy to your own Cloudflare account:

```bash
npx wrangler login
npx wrangler deploy
```

`wrangler deploy` prints the assigned `workers.dev` URL (or use a custom
domain/route configured in Cloudflare). After deployment, verify:

```bash
curl -s -X POST https://YOUR-WORKER-URL/api/getheight \
  -H 'Content-Type: application/json' -d '{}'
```

and open the URL anonymously. Confirm the page renders, the console has
no errors, and a non-allowlisted POST such as `/api/get_info` returns
`403`.

## Files

- `src/worker.js` — static asset serving plus the allowlist proxy.
- `public/index.html` — page shell.
- `public/app.js` — browser port of the Charming UI; its API shim calls
  same-origin `/api/...` instead of Charming server ops.
- `public/styles.css` — the same self-contained visual system as the
  Charming app.
