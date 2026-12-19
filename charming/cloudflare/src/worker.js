// Fuego explorer on Cloudflare Workers: static assets + read-only
// allowlist proxy. Browser calls same-origin /api/<method>; only the
// four explorer endpoints are forwarded to UPSTREAM_ORIGIN (the tunnel
// origin in front of the local read-only bridge / daemon root RPC).

const ALLOWED = new Set(['get_network_summary', 'getheight', 'getinfo', 'peers']);

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname.startsWith('/api/')) {
      const name = url.pathname.slice('/api/'.length);
      if (request.method !== 'POST') {
        return Response.json({ status: 'ERROR', error: 'Method not allowed' }, { status: 405 });
      }
      if (!ALLOWED.has(name)) {
        return Response.json(
          { status: 'ERROR', error: 'Endpoint not exposed by this bridge' },
          { status: 403 },
        );
      }
      const upstream = await fetch(`${env.UPSTREAM_ORIGIN}/${name}`, {
        method: 'POST',
        headers: { 'content-type': 'application/json', accept: 'application/json' },
        body: await request.text(),
      });
      return new Response(upstream.body, {
        status: upstream.status,
        headers: { 'content-type': 'application/json', 'cache-control': 'no-store' },
      });
    }
    return env.ASSETS.fetch(request);
  },
};
