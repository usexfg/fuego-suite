// ── Theme boot ────────────────────────────────────────────────────────────────
// Resolve the theme (and, in the quiet register, the typeface) before first
// paint so the surface never flashes the default. Loaded as a blocking script
// in <head>; the dashboard's CSP refuses inline scripts, which is why this
// lives in its own file.
(function () {
  var t;
  try { t = localStorage.getItem('xfg.theme'); } catch (e) {}
  var theme = (t === 'maison' || t === 'fulltrade' || t === 'reference') ? t : 'reference';
  document.documentElement.setAttribute('data-theme', theme);

  if (theme === 'maison') {
    var f, ok = false;
    try { f = localStorage.getItem('xfg.maisonTypeface'); } catch (e) {}
    ok = (f === 'cormorant' || f === 'bitter' || f === 'sourceserif' || f === 'plex');
    if (ok) document.documentElement.setAttribute('data-typeface', f);
  }
})();
