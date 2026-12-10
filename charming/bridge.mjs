// Fuego RPC bridge — public tunnel front door.
//
// The Charming app may only fetch a public HTTPS origin, so the node is exposed
// through a tunnel. This bridge sits between the tunnel and fuegod so the bare
// tunnel URL is useful instead of a 404:
//
//   GET /            -> human-readable status page (height, network, peers)
//   GET /status      -> same
//   POST /<rpc>      -> forwarded verbatim to the local fuegod core RPC
//
// Typical local layout (what the live app uses):
//
//   fuegod          0.0.0.0:18182
//   bridge          0.0.0.0:18180   -> http://127.0.0.1:18182
//   ngrok           tunnel :18180
//
// Run:  FUEGO_RPC_UPSTREAM=http://127.0.0.1:18182 node bridge.mjs

import http from 'node:http';

const PORT = Number(process.env.BRIDGE_PORT || 18181);
const UPSTREAM = process.env.FUEGO_RPC_UPSTREAM || 'http://127.0.0.1:18180';
const APP_URL = process.env.CHARMING_APP_URL || 'https://charm.ing/tidy-jaguar-z7gm/fuego-network-stats';

// The tunnel is public. Forward only read-only endpoints the app and the
// status page need, so the bridge cannot be used to submit transactions or
// talk to control endpoints.
const ALLOWED = new Set(['/get_network_summary', '/getheight', '/getinfo', '/peers']);

async function rpc(path, body = '{}') {
  const res = await fetch(`${UPSTREAM}${path}`, {
    method: 'POST',
    headers: { 'content-type': 'application/json', accept: 'application/json' },
    body,
  });
  const text = await res.text();
  return { status: res.status, text };
}

async function readBody(req) {
  const chunks = [];
  for await (const chunk of req) chunks.push(chunk);
  return Buffer.concat(chunks).toString('utf8') || '{}';
}

const esc = (s) =>
  String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

function statusPage(info, height, peers) {
  const ok = info && info.status === 'OK';
  return `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Fuego RPC bridge</title>
<style>
  :root { color-scheme: dark; }
  body { margin: 0; min-height: 100vh; background: #0b0f17; color: #e6e9ef;
         font-family: ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
         display: flex; align-items: center; justify-content: center; }
  .card { width: min(560px, calc(100% - 32px)); background: #121826; border: 1px solid #263044;
          border-radius: 16px; padding: 28px; box-shadow: 0 20px 50px rgba(0,0,0,.4); }
  h1 { margin: 0 0 6px; font-size: 22px; color: #fff; }
  p { margin: 0; color: #9aa4b6; font-size: 14px; line-height: 1.6; }
  .pill { display: inline-block; margin-bottom: 14px; padding: 3px 10px; border-radius: 999px;
          font-size: 11px; font-weight: 700; letter-spacing: .08em; text-transform: uppercase;
          background: ${ok ? 'rgba(52,211,153,.12)' : 'rgba(248,113,113,.12)'};
          border: 1px solid ${ok ? 'rgba(52,211,153,.4)' : 'rgba(248,113,113,.4)'};
          color: ${ok ? '#34d399' : '#f87171'}; }
  dl { display: grid; grid-template-columns: auto 1fr; gap: 8px 18px; margin: 22px 0 24px;
       font-size: 14px; }
  dt { color: #9aa4b6; }
  dd { margin: 0; font-weight: 600; font-variant-numeric: tabular-nums; }
  a { display: inline-block; background: #f59e0b; color: #1a1205; text-decoration: none;
      font-weight: 700; font-size: 14px; padding: 10px 18px; border-radius: 10px; }
  small { display: block; margin-top: 18px; color: #6b7688; font-size: 12px; line-height: 1.6; }
  code { font-family: ui-monospace, Menlo, Consolas, monospace; background: rgba(255,255,255,.06);
         padding: 1px 5px; border-radius: 5px; }
</style>
</head>
<body>
  <main class="card">
    <span class="pill">${ok ? 'RPC online' : 'RPC unavailable'}</span>
    <h1>Fuego RPC bridge</h1>
    <p>This address is the JSON-RPC data source for the Fuego Network Stats app, not a dashboard.
       Open the app to see the stats.</p>
    <dl>
      <dt>Height</dt><dd>${height ? Number(height).toLocaleString() : '—'}</dd>
      <dt>Network</dt><dd>${esc((info && info.network) || '—')}</dd>
      <dt>Version</dt><dd>${esc((info && info.version) || '—')}</dd>
      <dt>Peers</dt><dd>${peers != null ? Number(peers).toLocaleString() : '—'}</dd>
    </dl>
    <a href="${esc(APP_URL)}">Open Fuego Network Stats →</a>
    <small>RPC callers: <code>POST</code> any parameterless endpoint to this bridge, e.g.
    <code>POST /get_network_summary</code>.</small>
  </main>
</body>
</html>`;
}

const server = http.createServer(async (req, res) => {
  try {
    const path = (req.url || '/').split('?')[0];

    if (req.method === 'GET' && (path === '/' || path === '/status')) {
      let info = null;
      let height = null;
      let peers = null;
      try {
        const h = await rpc('/getinfo');
        if (h.status === 200) info = JSON.parse(h.text);
        const ht = await rpc('/getheight');
        if (ht.status === 200) height = JSON.parse(ht.text).height;
        const p = await rpc('/peers');
        if (p.status === 200) {
          const pj = JSON.parse(p.text);
          peers = Array.isArray(pj.peers) ? pj.peers.length : null;
        }
      } catch {
        /* status page renders as unavailable */
      }
      res.writeHead(200, { 'content-type': 'text/html; charset=utf-8', 'cache-control': 'no-store' });
      res.end(statusPage(info, height, peers));
      return;
    }

    if (req.method !== 'POST') {
      res.writeHead(405, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('Method not allowed. Open / for status, or POST an RPC method to this bridge.');
      return;
    }

    if (!ALLOWED.has(path)) {
      res.writeHead(403, { 'content-type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify({ status: 'ERROR', error: 'Endpoint not exposed by this bridge' }));
      return;
    }

    const body = await readBody(req);
    const upstream = await rpc(path, body);
    res.writeHead(upstream.status, { 'content-type': 'application/json; charset=utf-8', 'cache-control': 'no-store' });
    res.end(upstream.text);
  } catch (err) {
    res.writeHead(502, { 'content-type': 'application/json; charset=utf-8' });
    res.end(JSON.stringify({ status: 'ERROR', error: String(err && err.message ? err.message : err) }));
  }
});

server.listen(PORT, '0.0.0.0', () => {
  console.log(`Fuego RPC bridge on 0.0.0.0:${PORT} -> ${UPSTREAM}`);
});
