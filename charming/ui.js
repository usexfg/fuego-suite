import { api, onStateChange } from 'charming:ui/app@1.0';

const fmtHeat = (atomic) => Number(atomic || 0) / 1e8;
const fmtXfg = (atomic) => Number(atomic || 0) / 1e7;
const dec = (v) => {
  const n = Number(v);
  return Number.isFinite(n) ? n : 0;
};
const esc = (s) =>
  String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

function heatRedemption(heat) {
  const viaPrice = dec(heat.redemption_price_num) / Math.max(1, dec(heat.redemption_price_denom));
  const viaRate = dec(heat.redemption_rate_num) / Math.max(1, dec(heat.redemption_rate_denom));
  const value = viaPrice > 0 ? viaPrice : viaRate;
  return value > 0 ? value : null;
}

async function refresh() {
  const root = document.getElementById('app');
  let summary = null;
  try {
    summary = await api.getNetworkSummary();
  } catch (err) {
    root.innerHTML = `
      <main class="min-h-screen">
        <div class="max-w-6xl mx-auto p-6">
          <h1 class="text-2xl font-bold mb-6">Fuego Network Stats</h1>
          <div class="border border-gray-700 bg-gray-900 rounded-xl p-6 text-gray-300">
            Unavailable — the Fuego RPC summary could not be reached. Check that the
            fuegod daemon is running and that the app route is reachable.
          </div>
        </div>
      </main>`;
    return;
  }

  const data = summary || {};
  const heat = data.heat || {};
  const amm = data.amm || {};
  const price = data.price || {};
  const treasury = data.treasury || {};

  const height = data.height;
  const heatSupply = heat.heat_supply;
  const burned = heat.total_burned_xfg ?? heat.burned_xfg;
  const reminted = heat.reminted_xfg;
  const redemption = heatRedemption(heat);
  const reserveXfg = amm.reserve_xfg;
  const reserveHeat = amm.reserve_heat;
  const spotPrice = amm.spot_price;
  const lpShares = amm.total_lp_shares;
  const swapFees = amm.epoch_swap_fees;
  const cdSharePct = amm.hearth_cd_share_pct;
  const hearthstone = dec(price.hearthstone);
  const xfgSpotUsd = dec(price.xfg_spot_usd);
  const xfgHeatRatio = price.xfg_heat_ratio;
  const feePool = treasury.fee_pool_balance;
  const bonusVault = treasury.bonus_vault_balance;
  const treasuryBurned = treasury.total_burned_xfg;

  const status = data.status;

  root.innerHTML = `
    <main class="min-h-screen">
      <div class="max-w-6xl mx-auto p-6">
        <header class="mb-8">
          <h1 class="text-3xl font-bold tracking-tight">Fuego Network Stats</h1>
          <p class="mt-2 text-sm text-gray-400">
            Whole-ops summary in a single pull from the Fuego node —
            <span class="font-mono">${esc(status || 'unknown')}</span>
            ${height ? `at height <span class="font-mono">${esc(height)}</span>` : ''}
          </p>
        </header>

        <section class="grid grid-cols-1 md:grid-cols-2 gap-4">
          <div class="border border-gray-800 bg-gray-900 rounded-xl p-5">
            <h2 class="text-xs uppercase tracking-widest text-gray-400 mb-4">HEAT</h2>
            <ul class="space-y-2 text-sm">
              <li>Supply: <span class="font-semibold">${esc(fmtHeat(heatSupply)) + ' HΞ∆Ŧ'}</span></li>
              <li>Burned: <span class="font-semibold">${esc(fmtXfg(burned)) + ' XFG'}</span></li>
              <li>Reminted: <span class="font-semibold">${esc(fmtXfg(reminted)) + ' XFG'}</span></li>
              <li>Redemption: <span class="font-semibold">${redemption !== null ? esc(redemption.toFixed(4) + ' XFG / HΞ∆Ŧ') : '—'}</span></li>
            </ul>
          </div>

          <div class="border border-gray-800 bg-gray-900 rounded-xl p-5">
            <h2 class="text-xs uppercase tracking-widest text-gray-400 mb-4">AMM POOL</h2>
            <ul class="space-y-2 text-sm">
              <li>Reserve XFG: <span class="font-semibold">${esc(fmtXfg(reserveXfg)) + ' XFG'}</span></li>
              <li>Reserve HEAT: <span class="font-semibold">${esc(fmtHeat(reserveHeat)) + ' HΞ∆Ŧ'}</span></li>
              <li>Spot: <span class="font-semibold">${spotPrice ? esc((spotPrice / 1e8).toFixed(8) + ' HΞ∆Ŧ / XFG') : '—'}</span></li>
              <li>LP shares: <span class="font-semibold">${esc(lpShares)}</span></li>
              <li>Swap fees: <span class="font-semibold">${esc(swapFees)}</span></li>
              ${cdSharePct ? `<li>CD share (pct): <span class="font-semibold">${esc(cdSharePct)}</span></li>` : ''}
            </ul>
          </div>

          <div class="border border-gray-800 bg-gray-900 rounded-xl p-5">
            <h2 class="text-xs uppercase tracking-widest text-gray-400 mb-4">PRICE</h2>
            <ul class="space-y-2 text-sm">
              <li>HEARTHSTONE: <span class="font-semibold">${hearthstone > 0 ? esc('$' + hearthstone.toFixed(4)) : '—'}</span></li>
              <li>XFG spot: <span class="font-semibold">${xfgSpotUsd > 0 ? esc('$' + xfgSpotUsd.toFixed(4)) : '—'}</span></li>
              <li>XF/GΞ∆Ŧ ratio: <span class="font-semibold">${esc(xfgHeatRatio || '—')}</span></li>
            </ul>
          </div>

          <div class="border border-gray-800 bg-gray-900 rounded-xl p-5">
            <h2 class="text-xs uppercase tracking-widest text-gray-400 mb-4">TREASURY</h2>
            <ul class="space-y-2 text-sm">
              <li>Fee pool: <span class="font-semibold">${esc(fmtXfg(feePool)) + ' XFG'}</span></li>
              <li>Bonus vault: <span class="font-semibold">${esc(fmtXfg(bonusVault)) + ' XFG'}</span></li>
              <li>Burned (aggregate): <span class="font-semibold">${esc(fmtXfg(treasuryBurned)) + ' XFG'}</span></li>
            </ul>
          </div>
        </section>
      </div>
    </main>`;

  void height;
}

const root = document.getElementById('app');

refresh();
onStateChange(() => {
  refresh();
});
