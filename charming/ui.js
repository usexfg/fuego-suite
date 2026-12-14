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
const mintRateOf = (heat) => {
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

// Fuego emblem: a faceted gold G inside a hexagonal frame on a dark plate.
// Inline SVG so the app stays self-contained (no external asset fetch).
const logoSvg = `<svg class="fuego-logo" viewBox="0 0 64 64" role="img" aria-label="Fuego emblem">
  <defs>
    <linearGradient id="fuegoGold" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="#fff0b3"/>
      <stop offset="0.35" stop-color="#f3cf6b"/>
      <stop offset="0.7" stop-color="#c9972f"/>
      <stop offset="1" stop-color="#7a5313"/>
    </linearGradient>
  </defs>
  <rect x="2" y="2" width="60" height="60" rx="12" fill="#050505"/>
  <g fill="none" stroke="#3a2606" stroke-width="7.4" stroke-linejoin="miter" stroke-miterlimit="8">
    <path d="M51.5 27.5 V20 L32 8.75 L12.5 20 V44 L32 55.25 L51.5 44 V39.4"/>
    <path d="M25.5 33.5 H43.5 V44.5"/>
  </g>
  <g fill="none" stroke="url(#fuegoGold)" stroke-width="6" stroke-linejoin="miter" stroke-miterlimit="8">
    <path d="M51.5 27.5 V20 L32 8.75 L12.5 20 V44 L32 55.25 L51.5 44 V39.4"/>
    <path d="M25.5 33.5 H43.5 V44.5"/>
  </g>
  <g fill="none" stroke="rgba(255,248,220,0.55)" stroke-width="1.2" stroke-linejoin="miter" stroke-miterlimit="8">
    <path d="M50.6 26.8 V20.35 L32 9.65 L13.35 20.35 V43.65"/>
    <path d="M26.3 32.6 H42.6"/>
  </g>
  <g fill="none" stroke="rgba(60,35,5,0.5)" stroke-width="1.2" stroke-linejoin="miter" stroke-miterlimit="8">
    <path d="M13.35 44.35 L32 54.35 L50.6 44.35"/>
    <path d="M42.6 34.4 V43.6"/>
  </g>
</svg>`;

// Epoch progress: a bar, warn-toned near the boundary so the next
// distribution is not a surprise.
function progressBar(pct) {
  const p = Math.max(0, Math.min(100, dec(pct)));
  const tone = p >= 95 ? 'warn' : 'ok';
  return `<div class="fuego-progress fuego-progress-${tone}" role="progressbar"
    aria-valuemin="0" aria-valuemax="100" aria-valuenow="${p.toFixed(1)}">
    <div class="fuego-progress-fill" style="width:${p.toFixed(1)}%"></div>
  </div>`;
}

function barRow(label, pct, text) {
  return `<div class="fuego-row">
      <span class="fuego-label">${esc(label)}</span>
      <span class="fuego-value">${text}</span>
    </div>${pct === null || pct === undefined ? '' : progressBar(pct)}`;
}

/* ---------- rendering ---------- */

let lastHeight = null;
let watching = false;

function frame(inner, meta) {
  const root = document.getElementById('app');
  root.innerHTML = `<main class="fuego">
    <header class="fuego-head">
      <div class="fuego-brand">
        ${logoSvg}
        <div>
          <h1 class="fuego-title">Fuego Network Stats</h1>
          <p class="fuego-sub">${meta}</p>
        </div>
      </div>
    </header>
    ${inner}
    <footer class="fuego-foot">
      Data source: <code>fuegod</code> · <code>get_network_summary</code> single-pull aggregate
      (HΞ∆Ŧ nominal values, TVL and epoch audit).<br>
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
  const aliases = data.all_aliases || {};
  const feePoolInfo = data.fee_pool_info || {};
  const audit = data.public_audit || {};
  const tvlInfo = data.tvl || {};

  const status = data.status || 'unknown';
  const height = nodeHeight.height || info.height || data.height;
  const mintRate = mintRateOf(heat);
  const hearthstone = dec(price.hearthstone);
  const xfgSpotUsd = dec(price.xfg_spot_usd);
  const aliasList = Array.isArray(aliases.aliases) ? aliases.aliases : [];
  const peerList = Array.isArray(peers.peers) ? peers.peers : [];
  const auditTreasury = audit.treasury_accounts || {};
  const auditHearth = audit.hearth_pool || {};
  const pwr = audit.swf_accounts || {};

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

  // Value nominal: HΞ∆Ŧ. An XFG amount is valued at the pool spot and shown
  // with the underlying XFG in a dim reference so nothing is lost.
  const heatCell = (xfgAtomic) => {
    if (!heatPerXfg) return dash;
    const heat = fmtXfg(xfgAtomic) * heatPerXfg;
    const xfg = fmtXfg(xfgAtomic);
    return xfg === 0
      ? `${num(heat, 2)} HΞ∆Ŧ`
      : `${num(heat, 2)} HΞ∆Ŧ <span class="fuego-ref">${num(xfg, 2)} XFG</span>`;
  };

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

  // The hero reads in HΞ∆Ŧ nominal: TVL in USD divided by the HEARTHSTONE
  // reference. This is a purchasing-power unit of account, not HEAT supply.
  const tvlHeat =
    totalTvlUsd !== null && hearthstone > 0
      ? totalTvlUsd / hearthstone
      : totalTvlXfg !== null && heatPerXfg
        ? totalTvlXfg * heatPerXfg
        : null;
  const ammHeat = ammValueXfg !== null && heatPerXfg ? ammValueXfg * heatPerXfg : null;
  const cdHeat = cdValueXfg !== null && heatPerXfg ? cdValueXfg * heatPerXfg : null;

  const epochDuration = dec(feePoolInfo.epoch_duration) ||
    (String(info.network || '').toLowerCase() === 'testnet' ? 10 : 900);
  const epochBlocks = height && epochDuration > 0 ? height % epochDuration : null;
  const epochPct = epochBlocks !== null && epochDuration > 0 ? (epochBlocks / epochDuration) * 100 : null;

  const etherealAmount = ethereal.formattedAmount
    ? (/\bXFG\b/.test(ethereal.formattedAmount) ? ethereal.formattedAmount : `${ethereal.formattedAmount} XFG`)
    : `${num(fmtXfg(ethereal.ethereal_xfg), 7)} XFG`;
  const aliasAddress = (a) => (a.address ? shortHash(a.address) : 'address pending sync');

  const hero = `<section class="fuego-hero">
    <div class="fuego-hero-label">Total value locked · HΞ∆Ŧ nominal</div>
    <div class="fuego-hero-value">${tvlHeat !== null ? `${num(tvlHeat, 2)} HΞ∆Ŧ` : dash}</div>
    <div class="fuego-hero-sub">
      ${totalTvlUsd !== null ? `≈ $${num(totalTvlUsd, 2)}${hearthstone > 0 ? ` at HEARTHSTONE $${fixed(hearthstone, 4)}` : ''} · ` : ''}
      AMM ${ammHeat !== null ? `${num(ammHeat, 2)} HΞ∆Ŧ` : '—'}
      <span class="fuego-sep">·</span>
      locked CDs ${cdHeat !== null ? `${num(cdHeat, 2)} HΞ∆Ŧ` : '—'}
      <span class="fuego-sep">·</span>
      1 HΞ∆Ŧ = ${xfgPerHeat !== null ? `${fixed(xfgPerHeat, 8)} XFG` : '—'}
    </div>
    <p class="fuego-caveat">*HΞ∆Ŧ is used here only as a purchasing-power unit of account:
      TVL in USD ÷ HEARTHSTONE. It is a display reference and should not be conflated
      with, nor read as indicative of, actual HΞ∆Ŧ supply.*</p>
  </section>`;

  const inner = `<section class="fuego-grid">
    ${hero}

    ${card('HEAT', [
      row('Supply', `${num(fmtHeat(heat.heat_supply), 2)} HΞ∆Ŧ`),
      row('On deposit', `${num(fmtHeat(heat.heat_on_deposit), 2)} HΞ∆Ŧ`),
      row('Burned', heatCell(heat.total_burned_xfg)),
      row('Reminted', heatCell(heat.reminted_xfg)),
      row('Mint Rate', mintRate !== null ? `${num(mintRate, 4)} XFG / HΞ∆Ŧ` : dash),
    ])}

    ${card('HEARTH FLOOR', [
      row('XFG reserve', `${num(reserveXfg, 2)} XFG`),
      row('HΞ∆Ŧ reserve', `${num(reserveHeat, 2)} HΞ∆Ŧ`),
      row('1 HΞ∆Ŧ', xfgPerHeat !== null ? `${fixed(xfgPerHeat, 8)} XFG` : dash),
      row('1 XFG', heatPerXfg !== null ? `${fixed(heatPerXfg, 8)} HΞ∆Ŧ` : dash),
      row('LP shares', num(amm.total_lp_shares, 0)),
      row('Epoch swap fees', heatCell(amm.epoch_swap_fees)),
      row('CD share', `${show(amm.hearth_cd_share_pct)}%`),
    ])}

    ${card('PRICE', [
      row('HEARTHSTONE', hearthstone > 0 ? `$${fixed(hearthstone, 4)}` : dash),
      row('XFG spot', xfgSpotUsd > 0 ? `$${fixed(xfgSpotUsd, 4)}` : dash),
      row('XFG / HΞ∆Ŧ', xfgPerHeat !== null ? `${fixed(xfgPerHeat, 8)} XFG` : dash),
      row('HΞ∆Ŧ / XFG', heatPerXfg !== null ? `${fixed(heatPerXfg, 8)} HΞ∆Ŧ` : dash),
    ], 'Launch ratio 1 HΞ∆Ŧ = 8 XFG (8:1). The inverse is 0.125 HΞ∆Ŧ per XFG (1:8).')}

    ${card('AUNT POL', [
      row('AuntPoL', `${num(fmtHeat(auditHearth.protocol_lp_value_heat), 2)} HΞ∆Ŧ`, 'Protocol-owned liquidity in the Hearth pool'),
      row('AuntPoL_Hearth', `${num(fmtHeat(auditTreasury.heat_reserve ?? treasury.treasury_heat_reserve), 2)} HΞ∆Ŧ`, 'Protocol-owned HΞ∆Ŧ position'),
      row('AuntPoL XFG', heatCell(auditTreasury.pending_xfg ?? treasury.treasury_balance)),
      row('PWR HΞ∆Ŧ', `${num(fmtHeat(pwr.vault_swf_heat), 2)} HΞ∆Ŧ`, 'Private Wealth Reserve'),
      row('PWR XFG', heatCell(pwr.vault_swf_xfg), 'Private Wealth Reserve'),
      row('PWR collateral', heatCell(pwr.collateral_pending_xfg), 'Private Wealth Reserve pending collateral'),
      row('PWR retired', heatCell(audit.swf_xfg_permanently_retired_total), 'Permanently retired by the Private Wealth Reserve'),
      row('Burned total', heatCell(treasury.total_burned_xfg)),
      row('Removed from circulation', heatCell(audit.xfg_removed_from_circulation_total)),
    ])}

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
      barRow('Progress', epochPct, epochPct !== null
        ? `${num(epochPct, 1)}% · ${num(epochBlocks, 0)}/${num(epochDuration, 0)} blocks`
        : dash),
      row('Swap fees this epoch', heatCell(feePoolInfo.current_epoch_swap_fees)),
      row('CD yield pool', heatCell(feePoolInfo.fee_pool_balance)),
      row('Bonus vault', heatCell(feePoolInfo.bonus_vault_balance)),
      row('Rollover vault', heatCell(feePoolInfo.rollover_vault_balance)),
      row('CD locked', `${num(fmtHeat(feePoolInfo.total_cd_locked), 2)} HΞ∆Ŧ`),
      row('CD share', `${show(amm.hearth_cd_share_pct)}%`),
      row('AuntPoL', `${num(fmtHeat(auditHearth.protocol_lp_value_heat), 2)} HΞ∆Ŧ`),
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
