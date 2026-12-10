import { fetch } from 'charming:network/fetch@1.0';

const FUEGO_RPC_URL = 'https://seducing-battered-exclusive.ngrok-free.dev';

async function fuegoPost(path) {
  const response = await fetch(`${FUEGO_RPC_URL}${path}`, {
    method: 'POST',
    headers: { accept: 'application/json', 'content-type': 'application/json' },
    body: JSON.stringify({}),
  });
  if (!response.ok) {
    throw new Error(`Fuego RPC ${path} failed: HTTP ${response.status}`);
  }
  const body = await response.json();
  if (!body || body.status !== 'OK') {
    throw new Error(`Fuego RPC ${path} failed: ${body?.status || 'unknown error'}`);
  }
  return body;
}

export const routes = [
  {
    op: 'getNetworkSummary',
    method: 'GET',
    annotations: { readOnlyHint: true },
    outputSchema: { type: 'object' },
    handler: async () => fuegoPost('/get_network_summary'),
  },
  {
    // Cheap tip query: the UI polls this on a slow interval and re-pulls the
    // full summary only when the height advances, so a page that stays open
    // costs one small Run per minute instead of a full summary Run.
    op: 'getChainTip',
    method: 'GET',
    annotations: { readOnlyHint: true },
    outputSchema: { type: 'object' },
    handler: async () => {
      const body = await fuegoPost('/getheight');
      return { height: body.height, network: body.network, status: body.status };
    },
  },
];
