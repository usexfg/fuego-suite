import { api, onStateChange } from 'charming:ui/app@1.0';

/* ---------- formatting helpers ---------- */

const dec = (v) => {
  const n = Number(v);
  return Number.isFinite(n) ? n : 0;
};
const fmtXfg = (atomic) => dec(atomic) / 1e7;
const fmtHeat = (atomic) => dec(atomic) / 1e7;
const esc = (s) =>
  String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
const num = (v, max = 4) => {
  const n = Number(v);
  if (!Number.isFinite(n)) return '—';
  return n.toLocaleString(undefined, { maximumFractionDigits: max });
};
const fixed = (v, digits) => {
  const n = Number(v);
  return Number.isFinite(n) ? n.toFixed(digits) : null;
};
const show = (v, fallback = '—') => (v === null || v === undefined || v === '' ? fallback : String(v));
const shortHash = (s) => {
  const str = String(s || '');
  return str.length > 20 ? `${str.slice(0, 12)}…${str.slice(-8)}` : str || '—';
};
const heatRedemption = (heat) => {
  const viaPrice = dec(heat.redemption_price_num) / Math.max(1, dec(heat.redemption_price_denom));
  const viaRate = dec(heat.redemption_rate_num) / Math.max(1, dec(heat.redemption_rate_denom));
  const value = viaPrice > 0 ? viaPrice : viaRate;
  return value > 0 ? value : null;
};

/* ---------- tiny view helpers ---------- */

function row(label, value, title) {
  return `<div class="fuego-row"${title ? ` title="${esc(title)}"` : ''}>
    <span class="fuego-label">${esc(label)}</span>
    <span class="fuego-value">${value}</span>
  </div>`;
}

function card(title, rows, note) {
  return `<section class="fuego-card">
    <h2 class="fuego-card-title">${esc(title)}</h2>
    <div class="fuego-rows">${rows.filter(Boolean).join('')}</div>
    ${note ? `<p class="fuego-note">${note}</p>` : ''}
  </section>`;
}

const dash = '<span class="fuego-dim">—</span>';

/* ---------- rendering ---------- */

let lastHeight = null;
let watching = false;

function frame(inner, meta) {
  const root = document.getElementById('app');
  root.innerHTML = `<main class="fuego">
    <header class="fuego-head">
      <div>
        <h1 class="fuego-title">Fuego Network Stats</h1>
        <p class="fuego-sub">${meta}</p>
      </div>
    </header>
    ${inner}
    <footer class="fuego-foot">
      Data source: <code>fuegod</code> · <code>get_network_summary</code> single-pull aggregate.<br>
      Auto-refreshes when a new block arrives — the chain tip is checked once a minute and the full
      summary is re-pulled only when the height advances.
    </footer>
  </main>`;
}

function renderError(message) {
  frame(
    `<section class="fuego-card fuego-error">
      <h2 class="fuego-card-title">Node unreachable</h2>
      <p class="fuego-error-text">${esc(message)}</p>
      <p class="fuego-note">The app could not read the Fuego RPC summary. The node or its tunnel may be down.</p>
    </section>`,
    'No data from the Fuego node'
  );
}

function renderSummary(summary) {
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

  const status = data.status || 'unknown';
  const height = nodeHeight.height || info.height || data.height;
  const redemption = heatRedemption(heat);
  const hearthstone = dec(price.hearthstone);
  const xfgSpotUsd = dec(price.xfg_spot_usd);
  const spotPrice = dec(amm.spot_price);
  const swapList = Array.isArray(activeSwaps.swaps) ? activeSwaps.swaps : [];
  const aliasList = Array.isArray(aliases.aliases) ? aliases.aliases : [];
  const peerList = Array.isArray(peers.peers) ? peers.peers : [];
  const auditTreasury = audit.treasury_accounts || {};
  const auditHearth = audit.hearth_pool || {};
  const etherealAmount = ethereal.formattedAmount
    ? (/\bXFG\b/.test(ethereal.formattedAmount) ? ethereal.formattedAmount : `${ethereal.formattedAmount} XFG`)
    : `${num(fmtXfg(ethereal.ethereal_xfg), 7)} XFG`;
  const aliasAddress = (a) => (a.address ? shortHash(a.address) : 'address pending sync');

  const inner = `<section class="fuego-grid">
    ${card('HEAT', [
      row('Supply', `${num(fmtHeat(heat.heat_supply), 2)} HΞ∆Ŧ`),
      row('Burned', `${num(fmtXfg(heat.total_burned_xfg), 2)} XFG`),
      row('Reminted', `${num(fmtXfg(heat.reminted_xfg), 2)} XFG`),
      row('Redemption', redemption !== null ? `${num(redemption, 4)} XFG / HΞ∆Ŧ` : dash),
    ])}

    ${card('AMM POOL', [
      row('Reserve XFG', `${num(fmtXfg(amm.reserve_xfg), 2)} XFG`),
      row('Reserve HEAT', `${num(fmtHeat(amm.reserve_heat), 2)} HΞ∆Ŧ`),
      row('Spot', spotPrice > 0 ? `${fixed(spotPrice / 1e7, 8)} HΞ∆Ŧ / XFG` : dash),
      row('LP shares', num(amm.total_lp_shares)),
      row('Epoch swap fees', num(amm.epoch_swap_fees)),
      row('CD share', `${show(amm.hearth_cd_share_pct)}%`),
    ])}

    ${card('PRICE', [
      row('HEARTHSTONE', hearthstone > 0 ? `$${fixed(hearthstone, 4)}` : dash),
      row('XFG spot', xfgSpotUsd > 0 ? `$${fixed(xfgSpotUsd, 4)}` : dash),
      row('XFG / HEAT', show(price.xfg_heat_ratio)),
    ])}

    ${card('TREASURY', [
      row('Fee pool', `${num(fmtXfg(treasury.fee_pool_balance), 2)} XFG`),
      row('Bonus vault', `${num(fmtXfg(treasury.bonus_vault_balance), 2)} XFG`),
      row('Burned (aggregate)', `${num(fmtXfg(treasury.total_burned_xfg), 2)} XFG`),
    ])}

    ${card('NODE', [
      row('Network', show(info.network, nodeHeight.network || '—')),
      row('Version', show(info.version)),
      row('Height', height ? num(height, 0) : dash),
      row('Transactions', num(info.tx_count, 0)),
      row('Tx pool', num(info.tx_pool_size, 0)),
      row('Difficulty', num(info.difficulty, 0)),
      row('Peers', `${peerList.length} known · ${num(info.outgoing_connections_count, 0)} out / ${num(info.incoming_connections_count, 0)} in`),
      row('Fee address', feeAddress.fee_address ? `<code>${esc(shortHash(feeAddress.fee_address))}</code>` : dash),
      row('Ethereal', esc(etherealAmount)),
    ])}

    ${card('FEE POOL', [
      row('Yield pool', `${num(fmtXfg(feePoolInfo.fee_pool_balance), 2)} XFG`),
      row('Treasury', `${num(fmtXfg(feePoolInfo.treasury_balance), 2)} XFG`),
      row('Bonus vault', `${num(fmtXfg(feePoolInfo.bonus_vault_balance), 2)} XFG`),
      row('Epoch swap fees', num(feePoolInfo.current_epoch_swap_fees)),
      row('Total CD locked', `${num(fmtHeat(feePoolInfo.total_cd_locked), 2)} HΞ∆Ŧ`),
      row('Epoch', num(feePoolInfo.current_epoch_number, 0)),
    ])}

    ${card('SWAPS', swapList.length
      ? swapList.slice(0, 5).map((s) =>
          row(
            show(s.pair, 'pair'),
            `${esc(show(s.state, 'state'))} · ${num(fmtXfg(s.xfg_amount), 2)} XFG · ${esc(show(s.role, 'role'))}`
          )
        )
      : [row('Active swaps', '0')])}

    ${card('ALIASES', [
      row('Registered', num(aliases.total ?? aliasList.length, 0)),
      ...(aliasList.length
        ? aliasList.slice(0, 5).map((a) =>
            row(show(a.alias, 'alias'), `<code>${esc(aliasAddress(a))}</code> · block ${num(a.registered_block, 0)}`)
          )
        : [row('No aliases', dash)]),
    ])}

    ${card('COMMITMENTS / RELEASES', [
      row('Total commitments', num(commitmentStats.total_commitments, 0)),
      row('HEAT commitments', num(commitmentStats.heat_commitments, 0)),
      row('Highest block', num(commitmentStats.highest_block, 0)),
      row('Commitment root', `<code>${esc(shortHash(commitmentRoot.merkle_root || commitmentStats.merkle_root))}</code>`),
      row('Commitment leaves', num(commitmentRoot.total_leaves, 0)),
      row('Release root', `<code>${esc(shortHash(releaseRoot.merkle_root))}</code>`),
      row('Releases', num(releaseRoot.count, 0)),
    ])}

    ${card('PUBLIC AUDIT', [
      row('Snapshot height', num(audit.snapshot_height, 0)),
      row('XFG removed from circulation', `${num(audit.xfg_removed_from_circulation_total, 2)} XFG`),
      row('Eternal Flame burned', `${num(audit.eternal_flame_burn_total_xfg, 2)} XFG`),
      row('SWF retired', `${num(audit.swf_xfg_permanently_retired_total, 2)} XFG`),
      row('Protocol LP shares', num(auditHearth.protocol_lp_shares, 0)),
      row('Protocol LP value', `${num(auditHearth.protocol_lp_value_xfg, 2)} XFG`),
      row('Treasury HEAT reserve', `${num(auditTreasury.heat_reserve, 2)} HΞ∆Ŧ`),
    ])}
  </section>`;

  const updated = new Date().toLocaleTimeString();
  frame(
    inner,
    `<span class="fuego-pill fuego-pill-${esc(String(status).toLowerCase())}">${esc(status)}</span>
     at height <strong>${height ? num(height, 0) : '—'}</strong>
     <span class="fuego-sep">·</span> updated ${esc(updated)}
     <span class="fuego-sep">·</span> ${peerList.length} peers · ${num(info.tx_count, 0)} txs`
  );
}

async function refresh() {
  try {
    const summary = await api.getNetworkSummary();
    renderSummary(summary);
  } catch (err) {
    renderError(err && err.message ? err.message : String(err));
  }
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
    /* keep the last good render; the next tick retries */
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
root.innerHTML = '<main class="fuego"><section class="fuego-card"><p class="fuego-note">Loading Fuego network summary…</p></section></main>';

refresh();
startBlockWatch();
onStateChange(() => {
  refresh();
});
