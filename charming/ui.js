import { api, onStateChange } from 'charming:ui/app@1.0';

/* ---------- formatting helpers ---------- */

const dec = (v) => {
  const n = Number(v);
  return Number.isFinite(n) ? n : 0;
};
const has = (v) => v !== undefined && v !== null && v !== '';
const fmtXfg = (atomic) => dec(atomic) / 1e7;
const fmtHeat = (atomic) => dec(atomic) / 1e7; // HEAT uses the same COIN scale as XFG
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
      Data source: <code>fuegod</code> · <code>get_network_summary</code> single-pull aggregate
      (XFG + HΞ∆Ŧ + TVL + epoch audit).<br>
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
  const feePoolInfo = data.fee_pool_info || {};
  const audit = data.public_audit || {};
  const tvlInfo = data.tvl || {};

  const status = data.status || 'unknown';
  const height = nodeHeight.height || info.height || data.height;
  const redemption = heatRedemption(heat);
  const hearthstone = dec(price.hearthstone);
  const xfgSpotUsd = dec(price.xfg_spot_usd);
  const swapList = Array.isArray(activeSwaps.swaps) ? activeSwaps.swaps : [];
  const aliasList = Array.isArray(aliases.aliases) ? aliases.aliases : [];
  const peerList = Array.isArray(peers.peers) ? peers.peers : [];
  const auditTreasury = audit.treasury_accounts || {};
  const auditHearth = audit.hearth_pool || {};

  // HEAT/XFG both directions. The pool reserves are the source of truth and
  // keep the launch 8,000 XFG / 1,000 HΞ∆Ŧ seed at exactly 8 XFG per HΞ∆Ŧ.
  const reserveXfg = fmtXfg(amm.reserve_xfg);
  const reserveHeat = fmtHeat(amm.reserve_heat);
  const spotFromPool = reserveXfg > 0 ? reserveHeat / reserveXfg : null;
  const heatPerXfg = (() => {
    if (has(tvlInfo.heat_per_xfg) && dec(tvlInfo.heat_per_xfg) > 0) return dec(tvlInfo.heat_per_xfg);
    if (has(price.heat_per_xfg) && dec(price.heat_per_xfg) > 0) return dec(price.heat_per_xfg);
    if (dec(price.xfg_heat_ratio) > 0) return dec(price.xfg_heat_ratio);
    return spotFromPool;
  })();
  const xfgPerHeat = (() => {
    if (has(tvlInfo.xfg_per_heat) && dec(tvlInfo.xfg_per_heat) > 0) return dec(tvlInfo.xfg_per_heat);
    if (has(price.xfg_per_heat) && dec(price.xfg_per_heat) > 0) return dec(price.xfg_per_heat);
    return heatPerXfg ? 1 / heatPerXfg : null;
  })();

  // TVL: AMM reserves + locked CD HEAT, valued in XFG at the pool spot.
  // Older nodes do not carry the tvl group, so compute the same number from
  // the sub-responses instead of showing a blank card.
  const ammValueXfg = has(tvlInfo.amm_value_xfg)
    ? fmtXfg(tvlInfo.amm_value_xfg)
    : xfgPerHeat
      ? reserveXfg + reserveHeat * xfgPerHeat
      : null;
  const cdValueXfg = has(tvlInfo.cd_locked_value_xfg)
    ? fmtXfg(tvlInfo.cd_locked_value_xfg)
    : xfgPerHeat
      ? fmtHeat(feePoolInfo.total_cd_locked) * xfgPerHeat
      : null;
  const totalTvlXfg = has(tvlInfo.total_value_xfg)
    ? fmtXfg(tvlInfo.total_value_xfg)
    : ammValueXfg !== null && cdValueXfg !== null
      ? ammValueXfg + cdValueXfg
      : null;
  const totalTvlUsd = has(tvlInfo.total_value_usd)
    ? dec(tvlInfo.total_value_usd)
    : totalTvlXfg !== null && xfgSpotUsd > 0
      ? totalTvlXfg * xfgSpotUsd
      : null;

  const epochDuration = dec(feePoolInfo.epoch_duration) ||
    (String(info.network || '').toLowerCase() === 'testnet' ? 10 : 900);
  const epochBlocks = height && epochDuration > 0 ? height % epochDuration : null;
  const epochPct = epochBlocks !== null && epochDuration > 0 ? (epochBlocks / epochDuration) * 100 : null;

  const etherealAmount = ethereal.formattedAmount
    ? (/\bXFG\b/.test(ethereal.formattedAmount) ? ethereal.formattedAmount : `${ethereal.formattedAmount} XFG`)
    : `${num(fmtXfg(ethereal.ethereal_xfg), 7)} XFG`;
  const aliasAddress = (a) => (a.address ? shortHash(a.address) : 'address pending sync');

  const hero = `<section class="fuego-hero">
    <div class="fuego-hero-label">Total value locked</div>
    <div class="fuego-hero-value">${totalTvlXfg !== null ? `${num(totalTvlXfg, 2)} XFG` : dash}</div>
    <div class="fuego-hero-sub">
      ${totalTvlUsd !== null ? `≈ $${num(totalTvlUsd, 2)} · ` : ''}
      AMM ${ammValueXfg !== null ? `${num(ammValueXfg, 2)} XFG` : '—'}
      <span class="fuego-sep">·</span>
      locked CDs ${cdValueXfg !== null ? `${num(cdValueXfg, 2)} XFG` : '—'}
      <span class="fuego-sep">·</span>
      1 HΞ∆Ŧ = ${xfgPerHeat !== null ? `${fixed(xfgPerHeat, 8)} XFG` : '—'}
    </div>
    <p class="fuego-hero-note">Launch seed: 8,000 XFG / 1,000 HΞ∆Ŧ = 16,000 XFG at 8 XFG per HΞ∆Ŧ
      (HΞ∆Ŧ/XFG 1:8, XFG/HΞ∆Ŧ 8:1).</p>
  </section>`;

  const inner = `<section class="fuego-grid">
    ${hero}

    ${card('HEAT', [
      row('Supply', `${num(fmtHeat(heat.heat_supply), 2)} HΞ∆Ŧ`),
      row('On deposit', `${num(fmtHeat(heat.heat_on_deposit), 2)} HΞ∆Ŧ`),
      row('Burned', `${num(fmtXfg(heat.total_burned_xfg), 2)} XFG`),
      row('Reminted', `${num(fmtXfg(heat.reminted_xfg), 2)} XFG`),
      row('Redemption', redemption !== null ? `${num(redemption, 4)} XFG / HΞ∆Ŧ` : dash),
    ])}

    ${card('AMM POOL', [
      row('Reserve XFG', `${num(reserveXfg, 2)} XFG`),
      row('Reserve HΞ∆Ŧ', `${num(reserveHeat, 2)} HΞ∆Ŧ`),
      row('1 HΞ∆Ŧ', xfgPerHeat !== null ? `${fixed(xfgPerHeat, 8)} XFG` : dash),
      row('1 XFG', heatPerXfg !== null ? `${fixed(heatPerXfg, 8)} HΞ∆Ŧ` : dash),
      row('LP shares', num(amm.total_lp_shares, 0)),
      row('Epoch swap fees', `${num(fmtXfg(amm.epoch_swap_fees), 2)} XFG`),
      row('CD share', `${show(amm.hearth_cd_share_pct)}%`),
    ])}

    ${card('PRICE', [
      row('HEARTHSTONE', hearthstone > 0 ? `$${fixed(hearthstone, 4)}` : dash),
      row('XFG spot', xfgSpotUsd > 0 ? `$${fixed(xfgSpotUsd, 4)}` : dash),
      row('XFG / HΞ∆Ŧ', xfgPerHeat !== null ? `${fixed(xfgPerHeat, 8)} XFG` : dash),
      row('HΞ∆Ŧ / XFG', heatPerXfg !== null ? `${fixed(heatPerXfg, 8)} HΞ∆Ŧ` : dash),
    ], 'Launch ratio 1 HΞ∆Ŧ = 8 XFG (8:1). The inverse is 0.125 HΞ∆Ŧ per XFG (1:8).')}

    ${card('TREASURY', [
      row('Treasury XFG', `${num(fmtXfg(auditTreasury.pending_xfg ?? treasury.treasury_balance), 2)} XFG`),
      row('Treasury HΞ∆Ŧ', `${num(fmtHeat(auditTreasury.heat_reserve ?? treasury.treasury_heat_reserve), 2)} HΞ∆Ŧ`),
      row('Protocol LP', `${num(fmtXfg(auditHearth.protocol_lp_value_xfg), 2)} XFG`),
      row('Fee pool', `${num(fmtXfg(feePoolInfo.fee_pool_balance), 2)} XFG`),
      row('Bonus vault', `${num(fmtXfg(feePoolInfo.bonus_vault_balance), 2)} XFG`),
      row('Burned total', `${num(fmtXfg(treasury.total_burned_xfg), 2)} XFG`),
      row('Removed from circulation', `${num(fmtXfg(audit.xfg_removed_from_circulation_total), 2)} XFG`),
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

    ${card('EPOCH AUDIT', [
      row('Epoch', num(feePoolInfo.current_epoch_number, 0)),
      row('Progress', epochPct !== null
        ? `${num(epochPct, 1)}% · ${num(epochBlocks, 0)}/${num(epochDuration, 0)} blocks`
        : dash),
      row('Swap fees this epoch', `${num(fmtXfg(feePoolInfo.current_epoch_swap_fees), 2)} XFG`),
      row('CD yield pool', `${num(fmtXfg(feePoolInfo.fee_pool_balance), 2)} XFG`),
      row('Bonus vault', `${num(fmtXfg(feePoolInfo.bonus_vault_balance), 2)} XFG`),
      row('CD locked', `${num(fmtHeat(feePoolInfo.total_cd_locked), 2)} HΞ∆Ŧ`),
      row('CD share', `${show(amm.hearth_cd_share_pct)}%`),
      row('Protocol LP', `${num(fmtXfg(auditHearth.protocol_lp_value_xfg), 2)} XFG`),
    ], 'Per-epoch accounting: swap fees collected this epoch feed the CD yield pool and bonus vault; the CD share is the protocol cut paid to CD holders.')}
  </section>`;

  const updated = new Date().toLocaleTimeString();
  frame(
    inner,
    `<span class="fuego-pill fuego-pill-${esc(String(status).toLowerCase())}">${esc(status)}</span>
     at height <strong>${height ? num(height, 0) : '—'}</strong>
     <span class="fuego-sep">·</span> v${esc(show(info.version, '—'))}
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
