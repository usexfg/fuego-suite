import { api, onStateChange } from 'charming:ui/app@1.0';

const fmtHeat = (atomic) => Number(atomic || 0) / 1e8;
const fmtXfg = (atomic) => Number(atomic || 0) / 1e7;
const dec = (v) => {
  const n = Number(v);
  return Number.isFinite(n) ? n : 0;
};
const esc = (s) =>
  String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
const shortHash = (s) => {
  const str = String(s || '');
  return str.length > 18 ? `${str.slice(0, 10)}…${str.slice(-6)}` : str;
};
const show = (v, fallback = '—') => (v === null || v === undefined || v === '' ? fallback : v);

function heatRedemption(heat) {
  const viaPrice = dec(heat.redemption_price_num) / Math.max(1, dec(heat.redemption_price_denom));
  const viaRate = dec(heat.redemption_rate_num) / Math.max(1, dec(heat.redemption_rate_denom));
  const value = viaPrice > 0 ? viaPrice : viaRate;
  return value > 0 ? value : null;
}

function card(title, rows) {
  return `<div class="border border-gray-800 bg-gray-900 rounded-xl p-5">
    <h2 class="text-xs uppercase tracking-widest text-gray-400 mb-4">${esc(title)}</h2>
    <ul class="space-y-2 text-sm">${rows.join('')}</ul>
  </div>`;
}

function row(label, value) {
  return `<li>${esc(label)}: <span class="font-semibold">${value}</span></li>`;
}

// Block watcher: one cheap tip query per minute, and the full summary is only
// re-pulled when the height actually advances. Keeps a page well inside the
// Free plan's Run allowance.
let lastHeight = null;
let watching = false;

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
  if (data.height) lastHeight = data.height;
  const heat = data.heat || {};
  const amm = data.amm || {};
  const price = data.price || {};
  const treasury = data.treasury || {};
  const info = data.get_info || {};
  const nodeHeight = data.get_height || {};
  const peers = data.peer_list || {};
  const feeAddress = data.fee_address || {};
  const ethereal = data.ethereal || {};
  const activeSwaps = data.active_swaps || {};
  const aliases = data.all_aliases || {};
  const commitmentStats = data.commitment_stats || {};
  const commitmentRoot = data.commitment_merkle_root || {};
  const releaseRoot = data.release_root || {};
  const feePoolInfo = data.fee_pool_info || {};
  const audit = data.public_audit || {};

  const height = data.height;
  const redemption = heatRedemption(heat);
  const hearthstone = dec(price.hearthstone);
  const xfgSpotUsd = dec(price.xfg_spot_usd);
  const spotPrice = Number(amm.spot_price || 0);
  const swapList = Array.isArray(activeSwaps.swaps) ? activeSwaps.swaps : [];
  const aliasList = Array.isArray(aliases.aliases) ? aliases.aliases : [];
  const peerList = Array.isArray(peers.peers) ? peers.peers : [];
  const auditTreasury = audit.treasury_accounts || {};
  const auditHearth = audit.hearth_pool || {};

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
          ${card('HEAT', [
            row('Supply', `${esc(fmtHeat(heat.heat_supply))} HΞ∆Ŧ`),
            row('Burned', `${esc(fmtXfg(heat.total_burned_xfg))} XFG`),
            row('Reminted', `${esc(fmtXfg(heat.reminted_xfg))} XFG`),
            row('Redemption', redemption !== null ? esc(`${redemption.toFixed(4)} XFG / HΞ∆Ŧ`) : '—'),
          ])}

          ${card('AMM POOL', [
            row('Reserve XFG', `${esc(fmtXfg(amm.reserve_xfg))} XFG`),
            row('Reserve HEAT', `${esc(fmtHeat(amm.reserve_heat))} HΞ∆Ŧ`),
            row('Spot', spotPrice ? esc(`${(spotPrice / 1e8).toFixed(8)} HΞ∆Ŧ / XFG`) : '—'),
            row('LP shares', esc(show(amm.total_lp_shares))),
            row('Swap fees', esc(show(amm.epoch_swap_fees))),
            amm.hearth_cd_share_pct ? row('CD share (pct)', esc(amm.hearth_cd_share_pct)) : '',
          ])}

          ${card('PRICE', [
            row('HEARTHSTONE', hearthstone > 0 ? esc(`$${hearthstone.toFixed(4)}`) : '—'),
            row('XFG spot', xfgSpotUsd > 0 ? esc(`$${xfgSpotUsd.toFixed(4)}`) : '—'),
            row('XF/GΞ∆Ŧ ratio', esc(show(price.xfg_heat_ratio))),
          ])}

          ${card('TREASURY', [
            row('Fee pool', `${esc(fmtXfg(treasury.fee_pool_balance))} XFG`),
            row('Bonus vault', `${esc(fmtXfg(treasury.bonus_vault_balance))} XFG`),
            row('Burned (aggregate)', `${esc(fmtXfg(treasury.total_burned_xfg))} XFG`),
          ])}

          ${card('NODE', [
            row('Network', esc(show(info.network, nodeHeight.network || '—'))),
            row('Version', esc(show(info.version))),
            row('Height', esc(show(nodeHeight.height || info.height))),
            row('Transactions', esc(show(info.tx_count))),
            row('Tx pool', esc(show(info.tx_pool_size))),
            row('Difficulty', esc(show(info.difficulty))),
            row('Peers', `${esc(peerList.length)} known, ${esc(show(info.outgoing_connections_count, 0))} outgoing / ${esc(show(info.incoming_connections_count, 0))} incoming`),
            row('Fee address', feeAddress.fee_address ? `<span class="font-mono">${esc(shortHash(feeAddress.fee_address))}</span>` : '—'),
            row('Ethereal', `${esc(show(ethereal.formattedAmount, fmtXfg(ethereal.ethereal_xfg)))} XFG`),
          ])}

          ${card('FEE POOL', [
            row('Yield pool', `${esc(fmtXfg(feePoolInfo.fee_pool_balance))} XFG`),
            row('Treasury', `${esc(fmtXfg(feePoolInfo.treasury_balance))} XFG`),
            row('Bonus vault', `${esc(fmtXfg(feePoolInfo.bonus_vault_balance))} XFG`),
            row('Epoch swap fees', esc(show(feePoolInfo.current_epoch_swap_fees))),
            row('Total CD locked', `${esc(fmtHeat(feePoolInfo.total_cd_locked))} HΞ∆Ŧ`),
            row('Epoch', esc(show(feePoolInfo.current_epoch_number))),
          ])}

          ${card('SWAPS', [
            row('Active swaps', esc(swapList.length)),
            ...(swapList.length
              ? swapList.slice(0, 5).map((s) =>
                  row(
                    esc(s.pair || 'pair'),
                    `${esc(s.state || 'state')} · ${esc(fmtXfg(s.xfg_amount))} XFG · ${esc(s.role || 'role')}`
                  )
                )
              : [row('No active swaps', '—')]),
          ])}

          ${card('ALIASES', [
            row('Registered', esc(show(aliases.total, aliasList.length))),
            ...(aliasList.length
              ? aliasList.slice(0, 5).map((a) =>
                  row(esc(a.alias || 'alias'), `<span class="font-mono">${esc(shortHash(a.address))}</span> · block ${esc(a.registered_block)}`)
                )
              : [row('No aliases', '—')]),
          ])}

          ${card('COMMITMENTS / RELEASES', [
            row('Total commitments', esc(show(commitmentStats.total_commitments))),
            row('HEAT commitments', esc(show(commitmentStats.heat_commitments))),
            row('Highest block', esc(show(commitmentStats.highest_block))),
            row('Commitment root', `<span class="font-mono">${esc(shortHash(commitmentRoot.merkle_root || commitmentStats.merkle_root))}</span>`),
            row('Commitment leaves', esc(show(commitmentRoot.total_leaves))),
            row('Release root', `<span class="font-mono">${esc(shortHash(releaseRoot.merkle_root))}</span>`),
            row('Releases', esc(show(releaseRoot.count))),
          ])}

          ${card('PUBLIC AUDIT', [
            row('Snapshot height', esc(show(audit.snapshot_height))),
            row('XFG removed from circulation', `${esc(audit.xfg_removed_from_circulation_total || '—')} XFG`),
            row('Eternal Flame burned', `${esc(audit.eternal_flame_burn_total_xfg || '—')} XFG`),
            row('SWF retired', `${esc(audit.swf_xfg_permanently_retired_total || '—')} XFG`),
            row('Protocol LP shares', esc(show(auditHearth.protocol_lp_shares))),
            row('Protocol LP value', `${esc(auditHearth.protocol_lp_value_xfg || '—')} XFG`),
            row('Treasury heat reserve', `${esc(auditTreasury.heat_reserve || '—')} HΞ∆Ŧ`),
          ])}
        </section>

        <p class="mt-6 text-xs text-gray-500">
          Auto-refreshes when a new block arrives — the chain tip is checked once a minute
          (one lightweight call; the full summary is re-pulled only on a height change).
        </p>
      </div>
    </main>`;
}

async function checkTip() {
  if (document.hidden) return;
  try {
    const tip = await api.getChainTip();
    if (tip && tip.height && tip.height !== lastHeight) {
      lastHeight = tip.height;
      await refresh();
    }
  } catch (err) {
    // Keep the last good render; the next tick retries.
  }
}

function startBlockWatch() {
  if (watching) return;
  watching = true;
  setInterval(checkTip, 60000);
  document.addEventListener('visibilitychange', () => {
    if (!document.hidden) checkTip();
  });
}

const root = document.getElementById('app');

refresh();
startBlockWatch();
onStateChange(() => {
  refresh();
});
