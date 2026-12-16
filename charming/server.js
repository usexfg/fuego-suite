const FUEGO_RPC_URL = process.env.FUEGO_RPC_URL || 'http://127.0.0.1:18180';

export const routes = [
  {
    op: 'getNetworkSummary',
    method: 'POST',
    annotations: { readOnlyHint: true },
    outputSchema: { type: 'object' },
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
    handler: async () => {
      const response = await fetch(`${FUEGO_RPC_URL}/get_network_summary`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({}),
      });
      const body = await response.json();
      if (!body || body.status !== 'OK') {
        throw new Error(
          `Fuego RPC ${FUEGO_RPC_URL}/get_network_summary failed: ${body?.status || response.status}`
        );
      }
      return body;
    },
  },
];
