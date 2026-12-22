# DESIGN.md — Fuego UI rules

These rules come from owner corrections during dashboard work. Copy, glyph
and colour rules are project-wide (all Fuego UI). Layout rules are
dashboard-scoped. A rule here beats a generic skill default when they clash.

## Copy

- **Visible UI copy uses plain trading terms — buy/sell, limit order/market
  order, preview. Never mansion vocabulary (salon, atelier, maison, caliber,
  vault, meridian, manner, acquire/release), and never the word "house"
  anywhere in visible UI.**
  Why: the owner found the butler language hid what controls actually do.
  <!-- 2026-12-22: "cant make everything butler language. and never put 'house' anywhere in a UI" -->
- **Visible asset text always uses HΞ∆Ŧ. Plain "HEAT" appears only in
  identifiers, comments and RPC field names.**
  Why: owner's hard rule.
  <!-- 2026-12-22: "no all heat is to remain HΞ∆Ŧ" -->
- **The pool redemption stat is labelled "Mint Ratio" — never "Pool Mid" or
  "Pool Price". Its value is XFG per HΞ∆Ŧ (what 1 HΞ∆Ŧ costs in XFG at mint);
  the bench shows the inverse spot (HΞ∆Ŧ per XFG).**
  Why: "Mid" was unexplained jargon; the owner named the concept Mint Ratio
  and confirmed the XFG-price-in-HΞ∆Ŧ meaning.
  <!-- 2026-12-22: "not pool price- use mint ratio. thats aka XFG price really, just in heat" -->
- **The HΞ∆Ŧ purchasing-power reference is labelled "Hearthstone" — never
  "HΞ∆Ŧ Reference". Pool reserve amounts (Pool XFG, Pool HΞ∆Ŧ) are major
  stats: visually larger than every other mantel/telemetry figure.**
  Why: owner named the reference Hearthstone; pool reserves are the numbers
  trading decisions key off.
  <!-- 2026-12-22: "change 'heat reference' to Hearthstone" / "XFG pool and HEAT pool amounts should be major stats" -->

## Color

- **The Terminal register's accent and rising-direction colour is emerald
  teal phosphor (`#17c98f` family). Red survives only in the `--bad` error
  token. Directional meaning never changes between registers.**
  Why: owner's directive — emerald replaces hazard red in the brutalist theme.
  <!-- 2026-12-22: "replace the red with emerald teal green" -->
- **Every text token clears 4.5:1 on every surface it renders on, in every
  register. Measure with the contrast audit before shipping a palette change.**
  Why: dim labels were failing (3.26:1) while looking fine to the eye.
  <!-- 2026-12-19: audit found --ink-30 at 3.26:1 on Terminal active surface -->

## Spacing & layout (dashboard)

- **Hearth page structure, top to bottom: mantel stats; then bids flank,
  chart, asks flank in one row; the buy/sell ticket below the chart, reached
  by scrolling. The chart runs to the bottom of the screen.**
  Why: *inferred, owner-approved* — the chart is the primary surface; the
  ticket is secondary and must not crowd it.
  <!-- 2026-12-22: "orders/liquidity on each side, charts in middle, and overall stats above like the mantle" + "chart go fully to the bottom of screen- so user has to scroll down to access the buy sell box" -->
- **Bid/ask flanks end exactly at the chart's bottom edge — never lower —
  and their ladders scroll internally (`overflow-y: auto`,
  `overscroll-behavior: contain`), never stretching the page.**
  Why: owner directive after flanks overran the chart.
  <!-- 2026-12-22: "stop the orderbook any lower than the charts and make sure they are scrollable" -->
- **Above the chart sits one bench row: timeframe selectors left, centred
  HΞ∆Ŧ price, pool status right.**
  Why: owner's layout directive.
  <!-- 2026-12-22: "put the time selectors and HEAT price at top above chart with HEAT price in center" -->

## Charts & data

- **Keep klinecharts (Hearth) and lightweight-charts (DeXFG); do not replace
  the chart libraries. Simplify surrounding UI before adding features —
  deletion first.**
  Why: owner — charts were the one good part; surrounding UI was overcomplicated.
  <!-- 2026-12-19: "the one thing that is good with dashboard right now are the charts" -->
- **Chain logos render at a fixed size inside ordergraph markers (clipped to
  the marker circle) and in every ordergraph axis cell. A logo that cannot
  be seen is a bug, not a style choice.**
  Why: owner could not see any logos in the ordergraph.
  <!-- 2026-12-19: "ordergraph is a mess now too cant see any logos" -->

## Checks

- `harness/smoke.js` `checkVisibleCopy` fails if visible page text or JS
  string literals contain plain `HEAT` or banned vocabulary
  (house/salon/atelier/caliber/meridian/manner), or if the Hearth DOM order
  mantel → bench → chart → ticket changes. Theme ids in attributes are not
  visible text and are excluded.
