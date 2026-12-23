// The Home tab (hosted by src/slic3r/GUI/HomePanel.cpp).
//
// The page only draws. It asks the slicer for everything with window.wx.postMessage(JSON) and the
// slicer answers through window.HomeApp.receive({type, ...}):
//   init    {strings, section, models}     translated strings, the section to open, whether Models is offered
//   models  {enabled}                      Preferences > "Model browser (beta)" changed
//   recent  {items: [{path, name, folder, exists, time, image}]}
//   history {enabled, items: [card]}       cards as HomeTabLogic.cpp history_card() builds them
//   thumbs  {images: {id: dataUri}}        Print History thumbnails, asked for as cards scroll in
//   library {folders: [{path, recursive, category, vendor, scanned, online, files}],
//            items: [item], hidden, scanning, files_seen, scanned_at}
//                                          items as LibraryIndex.cpp page_item() builds them (no paths
//                                          of files: the page acts on ids)
//   library_progress {scanning, files}     a scan is running
//   library_thumbs {images: {id: dataUri}} Library covers, asked for as cards scroll in
//   library_plates {id, plates: [{index, name, image}]}  a 3MF's plates, for its detail view
// The Vaults section is the user's own storage: for now the Library's folders (local or a mounted NAS
// share) as one card, the user's WebDAV / Azure Blob / S3 vaults (HomeVaults.cpp) and their files, and an
// Add vault chooser (tests/design_vaults_home_tab.md). Vendors stay vendors:
//   vaults {vaults: [...], files: [{key, vault, name, folder, size, mtime, type}], builtins, downloads_default}
//                                          HomeVaults.cpp send_state(): specs without secrets, opaque keys
//   vault_notice {text, error} / vault_saved {id} / vault_invalid {error} / vault_dir {path}
//   vendors {connectors: [...], items: [...]}  HomeVendors.cpp send_state(): connector specs (never
//                                          a secret), and items keyed by opaque keys
//   vendor_thumbs {images: {key: dataUri}} vendor thumbnails (PNG, JPEG, GIF or WebP)
//   vendor_notice {text, error}            a result to show for a moment
//   vendor_saved {id} / vendor_invalid {error}  the connector editor's save went through or not
//   plugins {items: [card], loading, error, catalog:false}
//                                          HomePlugins.cpp / HomePluginsLogic.cpp: display fields
//                                          and opaque plugin_keys only (no entry_path / plugin_root).
//                                          catalog is a Phase 11 slot (always false here).
//   plugin_notice {text, error}            a result to show for a moment
// Text from files and printers is only ever set with textContent, never parsed as HTML.
(function () {
  'use strict';

  const state = {
    strings: {},
    section: 'recent',
    recent: null,
    history: null,
    historyEnabled: true,
    thumbs: {},
    asked: new Set(),
    printer: '',
    search: '',
    sort: { recent: 'newest', library: 'newest', history: 'newest', vendors: 'newest', vaults: 'newest', plugins: 'name' },
    pluginsEnabled: false,
    plug: null,         // the last 'plugins' message
    plugReview: false,  // Plugins: only those that run without the sandbox (the line's Review button)
    lib: null,          // the last 'library' message
    libThumbs: {},
    libAsked: new Set(),
    libFilter: { category: new Set(), vendor: new Set(), license: new Set(), designer: new Set(), type: new Set(), folder: new Set(), added: new Set() },
    libExpanded: new Set(), // filter groups showing all their values
    libMoreFilters: false,  // show the groups past the first three
    libShown: [],
    libRendered: 0,
    libSeen: 0,
    ven: null,          // the last 'vendors' message
    venThumbs: {},
    venAsked: new Set(),
    venFilter: { connector: new Set(), tag: new Set(), license: new Set() },
    venShown: [],
    venRendered: 0,
    vlt: null,          // the last 'vaults' message
    vltFilter: { vault: new Set(), type: new Set() },
    vltShown: [],
    vltRendered: 0,
  };
  const BASE_SECTIONS = ['recent', 'library', 'history', 'vendors', 'vaults'];
  function sections() { return state.pluginsEnabled ? BASE_SECTIONS.concat(['plugins']) : BASE_SECTIONS; }
  const SORTS = {
    recent: ['newest', 'oldest', 'name'],
    library: ['newest', 'oldest', 'added', 'name', 'size'],
    history: ['newest', 'oldest', 'name'],
    vendors: ['newest', 'oldest', 'name'],
    vaults: ['newest', 'oldest', 'name'],
    plugins: ['name', 'newest', 'oldest'],
  };
  const SORT_LABELS = { newest: ['sort_newest', 'Newest first'], oldest: ['sort_oldest', 'Oldest first'],
    added: ['sort_added', 'Recently added'], name: ['sort_name', 'Name'], size: ['sort_size', 'Largest first'] };
  const LIB_PAGE = 120; // cards added at a time as the grid scrolls

  const $ = (id) => document.getElementById(id);
  const t = (key, fallback) => state.strings[key] || fallback || key;

  function post(command, extra) {
    const msg = Object.assign({ command: command }, extra || {});
    if (window.wx && typeof window.wx.postMessage === 'function')
      window.wx.postMessage(JSON.stringify(msg));
  }

  function el(tag, cls, text) {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }

  function svg(path) {
    const ns = 'http://www.w3.org/2000/svg';
    const s = document.createElementNS(ns, 'svg');
    s.setAttribute('viewBox', '0 0 24 24');
    s.setAttribute('aria-hidden', 'true');
    const p = document.createElementNS(ns, 'path');
    p.setAttribute('d', path);
    s.appendChild(p);
    return s;
  }
  const ICON_CUBE = 'M12 2 3 7v10l9 5 9-5V7zm0 2.3 6.7 3.7L12 11.7 5.3 8zM5 9.7l6 3.3v6.7l-6-3.3zm8 10v-6.7l6-3.3v6.7z';
  const ICON_MORE = 'M12 8a2 2 0 1 0 0-4 2 2 0 0 0 0 4zm0 2a2 2 0 1 0 0 4 2 2 0 0 0 0-4zm0 6a2 2 0 1 0 0 4 2 2 0 0 0 0-4z';

  // ---- formatting ----
  function fmtDate(seconds) {
    if (!seconds) return '';
    const d = new Date(seconds * 1000);
    const now = new Date();
    const time = d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
    if (d.toDateString() === now.toDateString()) return time;
    const opts = { month: 'short', day: 'numeric' };
    if (d.getFullYear() !== now.getFullYear()) opts.year = 'numeric';
    return d.toLocaleDateString([], opts) + ' ' + time;
  }
  function fmtDuration(s) {
    if (!s || s <= 0) return '';
    const h = Math.floor(s / 3600), m = Math.round((s % 3600) / 60);
    return h > 0 ? h + 'h ' + m + 'm' : m + 'm';
  }
  function fmtSize(b) {
    if (!b || b <= 0) return '';
    if (b < 1024 * 1024) return Math.max(1, Math.round(b / 1024)) + ' KB';
    if (b < 1024 * 1024 * 1024) return (b / 1024 / 1024).toFixed(b < 10 * 1024 * 1024 ? 1 : 0) + ' MB';
    return (b / 1024 / 1024 / 1024).toFixed(1) + ' GB';
  }
  function leaf(path) {
    const parts = String(path || '').split(/[\\/]/).filter(Boolean);
    return parts.length ? parts[parts.length - 1] : String(path || '');
  }
  function stem(name) {
    return String(name || '').replace(/(\.gcode)?\.(3mf|stl|step|stp|obj|amf)$/i, '');
  }
  function fmtWeight(g) {
    if (!g || g <= 0) return '';
    return g >= 1000 ? (g / 1000).toFixed(2) + ' kg' : (g < 10 ? g.toFixed(1) : Math.round(g)) + ' g';
  }

  // ---- menu ----
  let menuFor = null;
  function closeMenu() {
    $('menu').hidden = true;
    menuFor = null;
  }
  function openMenu(anchor, entries) {
    const menu = $('menu');
    menu.textContent = '';
    for (const e of entries) {
      if (e === '-') { menu.appendChild(el('hr')); continue; }
      const b = el('button', e.danger ? 'danger' : '', e.label);
      if (e.title) b.title = e.title;
      b.type = 'button';
      b.setAttribute('role', 'menuitem');
      b.addEventListener('click', (ev) => { ev.stopPropagation(); closeMenu(); e.run(); });
      menu.appendChild(b);
    }
    menu.hidden = false;
    const r = anchor.getBoundingClientRect();
    const w = menu.offsetWidth, h = menu.offsetHeight;
    menu.style.left = Math.max(4, Math.min(r.right - w, window.innerWidth - w - 4)) + 'px';
    menu.style.top = (r.bottom + h + 4 > window.innerHeight ? Math.max(4, r.top - h - 4) : r.bottom + 4) + 'px';
    menuFor = anchor;
    const first = menu.querySelector('button');
    if (first) first.focus();
  }
  document.addEventListener('click', (e) => { if (menuFor && !$('menu').contains(e.target)) closeMenu(); });
  document.addEventListener('keydown', (e) => { if (e.key === 'Escape') closeMenu(); });
  window.addEventListener('resize', closeMenu);
  document.addEventListener('scroll', closeMenu, true);

  function card(opts) {
    const c = el('div', 'card' + (opts.missing ? ' missing' : ''));
    c.tabIndex = 0;
    c.setAttribute('role', 'button');
    const thumb = el('div', 'thumb');
    if (opts.image) {
      const img = el('img');
      img.alt = '';
      img.src = opts.image;
      thumb.appendChild(img);
    } else {
      thumb.appendChild(svg(ICON_CUBE));
    }
    c.appendChild(thumb);
    if (opts.badges && opts.badges.length) {
      const b = el('div', 'badges');
      for (const x of opts.badges) b.appendChild(el('span', 'badge' + (x.cls ? ' ' + x.cls : ''), x.text));
      c.appendChild(b);
    }
    const info = el('div', 'info');
    const name = el('div', 'name', opts.name);
    name.title = opts.name;
    info.appendChild(name);
    for (const line of opts.lines || []) {
      if (!line) continue;
      const s = el('div', 'sub', line);
      s.title = line;
      info.appendChild(s);
    }
    if (opts.meta) info.appendChild(opts.meta);
    c.appendChild(info);
    if (opts.menu && opts.menu.length) {
      const more = el('button', 'more');
      more.type = 'button';
      more.setAttribute('aria-label', 'More');
      more.appendChild(svg(ICON_MORE));
      more.addEventListener('click', (e) => {
        e.stopPropagation();
        if (menuFor === more) closeMenu(); else openMenu(more, opts.menu);
      });
      c.appendChild(more);
    }
    const activate = () => { if (opts.onOpen) opts.onOpen(); };
    c.addEventListener('click', activate);
    c.addEventListener('keydown', (e) => { if ((e.key === 'Enter' || e.key === ' ') && e.target === c) { e.preventDefault(); activate(); } });
    c.addEventListener('contextmenu', (e) => {
      if (!opts.menu || !opts.menu.length) return;
      e.preventDefault();
      openMenu(c.querySelector('.more') || c, opts.menu);
    });
    return c;
  }

  function matches(fields, query) {
    if (!query) return true;
    const q = query.toLowerCase();
    return fields.some((f) => f && String(f).toLowerCase().indexOf(q) >= 0);
  }

  function sortBy(items, mode, nameOf, timeOf, extra) {
    const out = items.slice();
    if (extra && extra[mode]) out.sort(extra[mode]);
    else if (mode === 'name') out.sort((a, b) => nameOf(a).localeCompare(nameOf(b), undefined, { numeric: true, sensitivity: 'base' }));
    else if (mode === 'oldest') out.sort((a, b) => timeOf(a) - timeOf(b));
    else out.sort((a, b) => timeOf(b) - timeOf(a));
    return out;
  }

  // ---- Recent ----
  function renderRecent() {
    const grid = $('recent-grid'), empty = $('recent-empty');
    grid.textContent = '';
    if (state.recent === null) { empty.textContent = t('loading', 'Loading...'); empty.hidden = false; return; }
    const shown = sortBy(state.recent.filter((r) => matches([r.name, r.folder], state.search)),
      state.sort.recent, (r) => r.name || '', (r) => r.time || 0);
    for (const r of shown) {
      grid.appendChild(card({
        name: r.name,
        image: r.exists ? r.image : '',
        missing: !r.exists,
        badges: r.exists ? [] : [{ text: t('missing', 'File is missing'), cls: 'warn' }],
        lines: [r.folder, r.exists ? fmtDate(r.time) : ''],
        onOpen: () => post('recent_open', { path: r.path }),
        menu: [
          { label: t('open', 'Open'), run: () => post('recent_open', { path: r.path }) },
          { label: t('show_in_folder', 'Show in folder'), run: () => post('recent_reveal', { path: r.path }) },
          '-',
          { label: t('remove_from_list', 'Remove from list'), run: () => post('recent_forget', { path: r.path }) },
        ],
      }));
    }
    empty.hidden = shown.length > 0;
    empty.textContent = state.recent.length ? t('no_match', 'Nothing matches your search.') : t('recent_empty', 'Projects you open or save will show up here.');
  }

  // ---- Print History ----
  // Thumbnails are asked for in batches as their cards come near the screen.
  function thumbAsker(command, have, asked, field) {
    let timer = 0;
    const queue = [];
    return function (id) {
      if (have()[id] || asked().has(id)) return;
      asked().add(id);
      queue.push(id);
      if (!timer) timer = setTimeout(() => {
        timer = 0;
        while (queue.length) post(command, { [field || 'ids']: queue.splice(0, 40) });
      }, 30);
    };
  }
  let thumbObserver = null;
  const askThumb = thumbAsker('history_thumbs', () => state.thumbs, () => state.asked);

  function historyMatches(h) {
    return (!state.printer || h.printer === state.printer) &&
      matches([h.title, h.plate_name, h.printer, h.model, h.file], state.search);
  }

  function renderPrinterChips() {
    const box = $('printer-chips');
    box.textContent = '';
    if (!state.history || !state.history.length) return;
    const counts = new Map();
    for (const h of state.history) if (h.printer) counts.set(h.printer, (counts.get(h.printer) || 0) + 1);
    if (counts.size < 2) { state.printer = ''; return; }
    if (state.printer && !counts.has(state.printer)) state.printer = '';
    const chip = (label, value, count) => {
      const c = el('button', 'chip' + (state.printer === value ? ' active' : ''), label);
      c.type = 'button';
      if (count !== undefined) c.appendChild(el('span', 'count', count));
      c.addEventListener('click', () => { state.printer = value; renderHistory(); });
      box.appendChild(c);
    };
    chip(t('all_printers', 'All printers'), '', state.history.length);
    for (const [name, n] of [...counts.entries()].sort((a, b) => b[1] - a[1])) chip(name, name, n);
  }

  function historyMeta(h) {
    const meta = el('div', 'meta');
    if (h.print_time_s) meta.appendChild(el('span', '', fmtDuration(h.print_time_s)));
    if (h.weight_g) meta.appendChild(el('span', '', fmtWeight(h.weight_g)));
    const colours = (h.filaments || []).filter((f) => f.colour);
    if (colours.length) {
      const sw = el('span', 'swatches');
      for (const f of colours.slice(0, 8)) {
        const s = el('span', 'swatch');
        s.style.background = f.colour;
        s.title = [f.type, fmtWeight(f.grams)].filter(Boolean).join(' ');
        sw.appendChild(s);
      }
      meta.appendChild(sw);
    }
    return meta;
  }

  function renderHistory() {
    renderPrinterChips();
    const grid = $('history-grid'), empty = $('history-empty');
    $('history-off').hidden = state.historyEnabled;
    grid.textContent = '';
    if (thumbObserver) thumbObserver.disconnect();
    if (state.history === null) { empty.textContent = t('loading', 'Loading...'); empty.hidden = false; return; }
    const shown = sortBy(state.history.filter(historyMatches), state.sort.history,
      (h) => h.title || '', (h) => h.time || 0);
    if ('IntersectionObserver' in window) {
      thumbObserver = new IntersectionObserver((entries) => {
        for (const e of entries) if (e.isIntersecting) { askThumb(e.target.dataset.id); thumbObserver.unobserve(e.target); }
      }, { root: $('history'), rootMargin: '400px' });
    }
    for (const h of shown) {
      const plate = h.plate ? t('plate', 'Plate') + ' ' + h.plate + (h.plate_name ? ' · ' + h.plate_name : '') : h.plate_name;
      const badges = [];
      badges.push(h.mode === 'print' ? { text: t('printed', 'Printed'), cls: 'accent' } : { text: t('uploaded', 'Uploaded') });
      if (h.source === 'phone') badges.push({ text: t('from_phone', 'from phone') });
      if (h.reprints > 0) badges.push({ text: t('reprinted', 'Reprinted') + ' ' + h.reprints + '×' });
      if (!h.file_present) badges.push({ text: t('file_gone', 'The archived file is gone'), cls: 'warn' });
      const menu = [];
      if (h.can_open) menu.push({ label: t('open_preview', 'Open in preview'), run: () => post('history_open', { id: h.id }) });
      if (h.project_present) menu.push({ label: t('open_source', 'Open source project'), run: () => post('history_project', { id: h.id }) });
      menu.push({ label: t('show_in_folder', 'Show in folder'), run: () => post('history_reveal', { id: h.id }) });
      menu.push('-');
      menu.push({ label: t('delete', 'Delete'), danger: true, run: () => post('history_delete', { id: h.id }) });
      const c = card({
        name: h.title || h.file,
        image: state.thumbs[h.id] || '',
        missing: !h.can_open && !h.project_present,
        badges: badges,
        lines: [plate, [h.printer, fmtDate(h.time)].filter(Boolean).join(' · ')],
        meta: historyMeta(h),
        onOpen: () => {
          if (h.can_open) post('history_open', { id: h.id });
          else if (h.project_present) post('history_project', { id: h.id });
        },
        menu: menu,
      });
      c.dataset.id = h.id;
      if (h.has_thumbnail && !state.thumbs[h.id]) {
        if (thumbObserver) thumbObserver.observe(c); else askThumb(h.id);
      }
      grid.appendChild(c);
    }
    empty.hidden = shown.length > 0;
    empty.textContent = state.history.length ? t('no_match', 'Nothing matches your search.') : t('history_empty', 'Files you send to a printer will show up here.');
  }

  function applyThumbs(images, store, grid) {
    for (const id of Object.keys(images)) {
      if (typeof images[id] !== 'string' || images[id].indexOf('data:image/png;base64,') !== 0) continue;
      store[id] = images[id];
      const c = document.querySelector('#' + grid + ' .card[data-id="' + CSS.escape(id) + '"] .thumb');
      if (!c) continue;
      c.textContent = '';
      const img = el('img');
      img.alt = '';
      img.src = images[id];
      c.appendChild(img);
    }
  }

  // ---- sections ----
  function render() {
    if (state.section === 'history') renderHistory();
    else if (state.section === 'library') renderLibrary();
    else if (state.section === 'vendors') renderVendors();
    else if (state.section === 'vaults') renderVaults();
    else if (state.section === 'plugins') renderPlugins();
    else renderRecent();
  }

  function fillSort(section) {
    const sel = $('sort');
    sel.textContent = '';
    for (const mode of SORTS[section]) {
      const o = el('option', '', t(SORT_LABELS[mode][0], SORT_LABELS[mode][1]));
      o.value = mode;
      sel.appendChild(o);
    }
    sel.value = state.sort[section];
  }

  function showSection(section, persist) {
    if (sections().indexOf(section) < 0) section = 'recent';
    state.section = section;
    for (const b of document.querySelectorAll('.rail-item')) {
      const on = b.dataset.section === section;
      b.classList.toggle('active', on);
      b.setAttribute('aria-current', on ? 'page' : 'false');
    }
    for (const id of BASE_SECTIONS.concat(['plugins'])) {
      const node = $(id);
      if (node) node.hidden = section !== id;
    }
    $('title').textContent = t(section, { recent: 'Recent', library: 'Library', history: 'Print History', vendors: 'Vendors', vaults: 'Vaults', plugins: 'Plugins' }[section]);
    fillSort(section);
    $('refresh').classList.toggle('spin', section === 'library' && !!state.lib && state.lib.scanning);
    closeMenu();
    render();
    if (persist) post('home_section', { section: section });
  }

  // The slicer's UI theme (docs/themes.md): CSS variables over the light or dark ones. Only the
  // page's own variables, only #RRGGBB values.
  function applyTheme(theme) {
    if (!theme || typeof theme !== 'object') return;
    const root = document.documentElement;
    for (const [name, value] of Object.entries(theme)) {
      if (/^--[a-z-]+$/.test(name) && typeof value === 'string' && /^#[0-9a-fA-F]{6}$/.test(value))
        root.style.setProperty(name, value);
    }
    accentForText(theme);
  }

  // WCAG AA (4.5:1) for accent-coloured text. A theme's accent is meant for borders and fills, so
  // unless the theme names them, --accent-strong (under --accent-fg) and --accent-text (on
  // --accent-soft and --bg) are the accent shaded towards black or white just far enough.
  function accentForText(theme) {
    const root = document.documentElement, css = getComputedStyle(root);
    const rgb = name => {
      const m = /^#([0-9a-f]{6})$/i.exec(css.getPropertyValue(name).trim());
      return m ? [0, 2, 4].map(i => parseInt(m[1].substr(i, 2), 16)) : null;
    };
    const lum = c => {
      const f = v => { v /= 255; return v <= 0.03928 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4); };
      return 0.2126 * f(c[0]) + 0.7152 * f(c[1]) + 0.0722 * f(c[2]);
    };
    const ratio = (a, b) => { const x = lum(a), y = lum(b); return (Math.max(x, y) + 0.05) / (Math.min(x, y) + 0.05); };
    const hex = c => '#' + c.map(v => Math.round(v).toString(16).padStart(2, '0')).join('');
    // The least mix of accent towards black or white that clears 4.5:1 against every background.
    const shade = (accent, backs) => {
      let best = null;
      for (const to of [[0, 0, 0], [255, 255, 255]]) {
        for (let t = 0; t <= 1.0001; t += 0.02) {
          const c = accent.map((v, i) => v + (to[i] - v) * t);
          if (backs.every(b => ratio(c, b) >= 4.5)) { if (!best || t < best.t) best = { t, c }; break; }
        }
      }
      return best ? hex(best.c) : null;
    };
    const accent = rgb('--accent');
    if (!accent || !('--accent' in theme || '--accent-fg' in theme || '--accent-soft' in theme || '--bg' in theme)) return;
    const fg = rgb('--accent-fg'), soft = rgb('--accent-soft'), bg = rgb('--bg');
    if (!('--accent-strong' in theme) && fg) {
      const c = shade(accent, [fg]);
      if (c) root.style.setProperty('--accent-strong', c);
    }
    if (!('--accent-text' in theme) && soft && bg) {
      const c = shade(accent, [soft, bg]);
      if (c) root.style.setProperty('--accent-text', c);
    }
  }

  function applyStrings() {
    for (const e of document.querySelectorAll('[data-i18n]')) {
      const s = state.strings[e.dataset.i18n];
      if (s) e.textContent = s;
    }
    for (const b of document.querySelectorAll('.rail-item')) b.title = t(b.dataset.section || b.dataset.action);
    $('search').placeholder = t('search', 'Search');
    $('refresh').title = t('refresh', 'Refresh');
    $('refresh').setAttribute('aria-label', t('refresh', 'Refresh'));
    $('history-off-text').textContent = t('history_off', 'The G-code archive is off.');
  }

  function stopSpin() { $('refresh').classList.remove('spin'); }

  // ---- Library ----
  const TYPE_LABELS = { '3mf': '3MF', stl: 'STL', step: 'STEP', obj: 'OBJ', amf: 'AMF' };
  let libThumbObserver = null;
  let libMoreObserver = null;
  const askLibThumb = thumbAsker('library_thumbs', () => state.libThumbs, () => state.libAsked);

  function receiveLibrary(msg) {
    const lib = {
      folders: Array.isArray(msg.folders) ? msg.folders : [],
      items: Array.isArray(msg.items) ? msg.items : [],
      hidden: Number(msg.hidden) || 0,
      scanning: !!msg.scanning,
      scanned_at: Number(msg.scanned_at) || 0,
    };
    state.libSeen = Number(msg.files_seen) || 0;
    // A cover that failed to arrive, or changed with its file, is asked for again.
    const keep = {};
    const prev = state.lib ? new Map(state.lib.items.map((i) => [i.id, i])) : new Map();
    for (const i of lib.items) {
      const p = prev.get(i.id);
      if (state.libThumbs[i.id] && p && p.mtime === i.mtime && p.size === i.size) keep[i.id] = state.libThumbs[i.id];
    }
    state.libThumbs = keep;
    state.libAsked = new Set(Object.keys(keep));
    const keepScroll = state.lib !== null;
    state.lib = lib;
    if (state.section === 'library') {
      renderLibrary(keepScroll);
      if (!lib.scanning) stopSpin();
    }
    if (state.section === 'vaults') renderVaults(); // its folders card
    if (!$('folders').hidden) renderFolders();
  }

  function folderLabel(i) {
    return leaf(i.root) + (i.rel_dir ? '/' + i.rel_dir : '');
  }

  // When a file was added to the Library, in buckets for the Added filter.
  const ADDED_BUCKETS = [['week', 7], ['month', 30], ['year', 365]];
  function addedBucket(i) {
    const days = (Date.now() / 1000 - (i.added || 0)) / 86400;
    for (const [key, n] of ADDED_BUCKETS) if (days < n) return key;
    return 'older';
  }
  // The Library's filter groups, in the order they show: `value` gives a file's value in the group.
  function libGroups() {
    const none = (v) => v || t('none', 'None');
    const ADDED = { week: t('added_week', 'Last 7 days'), month: t('added_month', 'Last 30 days'),
      year: t('added_year', 'Last 12 months'), older: t('added_older', 'Older') };
    return [
      { key: 'category', label: t('category', 'Category'), value: (i) => i.category || '', name: none },
      { key: 'vendor', label: t('vendor', 'Vendor'), value: (i) => i.vendor || '', name: none },
      { key: 'license', label: t('license', 'License'), value: (i) => i.license || '', name: (v) => v || t('license_not_set', 'Not set') },
      { key: 'designer', label: t('designer', 'Designer'), value: (i) => i.designer || '', name: (v) => v || t('unknown', 'Unknown') },
      { key: 'type', label: t('type', 'Type'), value: (i) => i.type, name: (v) => TYPE_LABELS[v] || v },
      { key: 'folder', label: t('folder', 'Folder'), value: (i) => i.root || '', name: (v) => leaf(v) || v, title: (v) => v },
      { key: 'added', label: t('added', 'Added'), value: addedBucket, name: (v) => ADDED[v] || v, order: ['week', 'month', 'year', 'older'] },
    ];
  }
  let LIB_GROUPS = null;

  function libMatchesExcept(i, skip) {
    const f = state.libFilter;
    if (!LIB_GROUPS) LIB_GROUPS = libGroups();
    for (const g of LIB_GROUPS) if (skip !== g.key && f[g.key].size && !f[g.key].has(g.value(i))) return false;
    return matches([i.name, i.title, i.designer, i.category, i.vendor, i.license, folderLabel(i)].concat(i.plate_names || []), state.search);
  }

  function renderLibraryStatus() {
    const box = $('lib-status');
    box.textContent = '';
    const lib = state.lib;
    if (!lib) return;
    const parts = [];
    if (lib.scanning) parts.push(t('scanning', 'Scanning...') + (state.libSeen ? ' ' + state.libSeen + ' ' + t('files', 'files') : ''));
    else if (lib.scanned_at) parts.push(lib.items.length + ' ' + t('files', 'files') + ' · ' + t('scanned', 'Scanned') + ' ' + fmtDate(lib.scanned_at));
    box.appendChild(el('span', '', parts.join('')));
    if (lib.hidden > 0) {
      box.appendChild(el('span', '', ' · ' + lib.hidden + ' ' + t('hidden', 'hidden')));
      const b = el('button', 'link', t('show_hidden', 'Show them again'));
      b.type = 'button';
      b.addEventListener('click', () => post('library_unhide_all'));
      box.appendChild(b);
    }
    $('refresh').classList.toggle('spin', lib.scanning);

    const off = $('lib-offline');
    off.textContent = '';
    for (const f of lib.folders) if (f.scanned && !f.online) {
      const d = el('div', '', f.path + ': ' + t('offline', 'Not reachable, showing the files from the last scan'));
      d.title = f.path;
      off.appendChild(d);
    }
    off.hidden = !off.childNodes.length;
  }

  function renderLibraryFilters() {
    const box = $('lib-filters');
    box.textContent = '';
    const items = state.lib ? state.lib.items : [];
    LIB_GROUPS = libGroups();
    let any = false, shownRows = 0, folded = 0;
    for (const g of LIB_GROUPS) {
      const all = new Set(items.map(g.value));
      const sel = state.libFilter[g.key];
      for (const v of [...sel]) if (!all.has(v)) sel.delete(v);
      // A group is worth showing when it can tell files apart.
      if (all.size < 2) continue;
      // Past the first three, a group waits behind "More filters" unless something in it is picked.
      if (shownRows >= 3 && !state.libMoreFilters && !sel.size) { ++folded; continue; }
      ++shownRows;
      const counts = new Map();
      for (const i of items) if (libMatchesExcept(i, g.key)) counts.set(g.value(i), (counts.get(g.value(i)) || 0) + 1);
      const row = el('div', 'filter-row');
      row.appendChild(el('span', 'label', g.label));
      const values = g.order ? g.order.filter((v) => all.has(v))
        : [...all].sort((a, b) => (a === '') - (b === '') || String(g.name(a)).localeCompare(String(g.name(b)), undefined, { sensitivity: 'base' }));
      // A long group shows its first values (and any picked) until "more" is pressed.
      const MAX_CHIPS = 12;
      const open = state.libExpanded.has(g.key) || values.length <= MAX_CHIPS + 2;
      const shown = open ? values : values.filter((v, k) => k < MAX_CHIPS || sel.has(v));
      for (const v of shown) {
        const c = el('button', 'chip' + (sel.has(v) ? ' active' : ''), g.name(v));
        c.type = 'button';
        if (g.title) c.title = g.title(v);
        c.setAttribute('aria-pressed', sel.has(v) ? 'true' : 'false');
        c.appendChild(el('span', 'count', counts.get(v) || 0));
        c.addEventListener('click', () => {
          if (sel.has(v)) sel.delete(v); else sel.add(v);
          renderLibrary();
        });
        row.appendChild(c);
      }
      if (values.length > MAX_CHIPS + 2) {
        const m = el('button', 'chip clear', open ? t('fewer', 'Fewer') : '+' + (values.length - shown.length) + ' ' + t('more', 'more'));
        m.type = 'button';
        m.addEventListener('click', () => {
          if (open) state.libExpanded.delete(g.key); else state.libExpanded.add(g.key);
          renderLibraryFilters();
        });
        row.appendChild(m);
      }
      box.appendChild(row);
      any = true;
    }
    const active = Object.values(state.libFilter).some((f) => f.size);
    if (any && (active || folded || state.libMoreFilters)) {
      const row = el('div', 'filter-row');
      row.appendChild(el('span', 'label', ''));
      if (folded || state.libMoreFilters) {
        const m = el('button', 'chip clear', folded ? t('more_filters', 'More filters') : t('fewer_filters', 'Fewer filters'));
        m.type = 'button';
        m.addEventListener('click', () => { state.libMoreFilters = !!folded; renderLibraryFilters(); });
        row.appendChild(m);
      }
      if (active) {
        const c = el('button', 'chip clear', t('clear_filters', 'Clear filters'));
        c.type = 'button';
        c.addEventListener('click', () => { for (const f of Object.values(state.libFilter)) f.clear(); renderLibrary(); });
        row.appendChild(c);
      }
      box.appendChild(row);
    }
  }

  function libraryCard(i) {
    const badges = [{ text: TYPE_LABELS[i.type] || i.type }];
    if (i.sliced) badges.push({ text: t('sliced', 'Sliced'), cls: 'accent' });
    if (i.plates > 1) badges.push({ text: i.plates + ' ' + t('plates', 'plates') });
    const menu = [{ label: t('details', 'Details'), run: () => openLibDetail(i) }];
    for (const m of libActions(i)) menu.push(m);
    menu.push('-');
    menu.push({ label: t('hide', 'Hide from Library'), run: () => post('library_hide', { id: i.id }) });
    const meta = el('div', 'meta');
    for (const x of [fmtDate(i.mtime), fmtSize(i.size)]) if (x) meta.appendChild(el('span', '', x));
    const tags = [i.category, i.vendor, i.license].filter(Boolean).join(' · ');
    const c = card({
      name: i.title || stem(i.name),
      image: state.libThumbs[i.id] || '',
      badges: badges,
      lines: [i.designer ? t('by', 'by') + ' ' + i.designer : '', folderLabel(i), tags],
      meta: meta,
      onOpen: () => post('library_open', { id: i.id }),
      menu: menu,
    });
    c.dataset.id = i.id;
    c.title = i.name;
    if (i.has_thumbnail && !state.libThumbs[i.id]) {
      if (libThumbObserver) libThumbObserver.observe(c); else askLibThumb(i.id);
    }
    return c;
  }

  function renderMoreLibrary() {
    const grid = $('library-grid');
    const end = Math.min(state.libShown.length, state.libRendered + LIB_PAGE);
    const frag = document.createDocumentFragment();
    for (let k = state.libRendered; k < end; ++k) frag.appendChild(libraryCard(state.libShown[k]));
    grid.appendChild(frag);
    state.libRendered = end;
  }

  function renderLibrary(keepScroll) {
    const section = $('library');
    const scroll = keepScroll ? section.scrollTop : 0;
    renderLibraryStatus();
    renderLibraryFilters();
    const grid = $('library-grid'), empty = $('library-empty'), emptyText = $('library-empty-text');
    grid.textContent = '';
    if (libThumbObserver) libThumbObserver.disconnect();
    if (libMoreObserver) libMoreObserver.disconnect();
    state.libShown = [];
    state.libRendered = 0;
    $('lib-empty-add').hidden = true;
    if (state.lib === null) { emptyText.textContent = t('loading', 'Loading...'); empty.hidden = false; return; }
    const lib = state.lib;
    const byName = (a, b) => (a.title || stem(a.name)).localeCompare(b.title || stem(b.name), undefined, { numeric: true, sensitivity: 'base' });
    state.libShown = sortBy(lib.items.filter((i) => libMatchesExcept(i, '')), state.sort.library,
      (i) => i.title || stem(i.name), (i) => i.mtime || 0,
      { added: (a, b) => (b.added || 0) - (a.added || 0) || byName(a, b), size: (a, b) => (b.size || 0) - (a.size || 0) });
    if ('IntersectionObserver' in window) {
      libThumbObserver = new IntersectionObserver((entries) => {
        for (const e of entries) if (e.isIntersecting) { askLibThumb(e.target.dataset.id); libThumbObserver.unobserve(e.target); }
      }, { root: section, rootMargin: '400px' });
      libMoreObserver = new IntersectionObserver((entries) => {
        if (entries.some((e) => e.isIntersecting) && state.libRendered < state.libShown.length) renderMoreLibrary();
      }, { root: section, rootMargin: '800px' });
    }
    renderMoreLibrary();
    // Put the reader back where they were, rendering as far as that needs.
    while (keepScroll && state.libRendered < state.libShown.length && grid.scrollHeight < scroll + section.clientHeight) renderMoreLibrary();
    if (keepScroll) section.scrollTop = scroll;
    if (libMoreObserver) libMoreObserver.observe($('lib-more'));
    else while (state.libRendered < state.libShown.length) renderMoreLibrary();

    empty.hidden = state.libShown.length > 0;
    if (!lib.folders.length) {
      emptyText.textContent = t('library_no_folders', 'Add the folders where you keep your models to browse them here.');
      $('lib-empty-add').hidden = false;
    } else if (!lib.items.length) {
      emptyText.textContent = lib.scanning ? t('scanning', 'Scanning...') : t('library_empty', 'No model files in your Library folders yet.');
    } else {
      emptyText.textContent = t('no_match', 'Nothing matches your search.');
    }
  }

  function libActions(i) {
    const a = [];
    if (i.type === '3mf') a.push({ label: t('open', 'Open'), run: () => post('library_open', { id: i.id }) });
    a.push({ label: t('add_to_plate', 'Add to current project'), run: () => post('library_import', { id: i.id }) });
    a.push({ label: t('show_in_folder', 'Show in folder'), run: () => post('library_reveal', { id: i.id }) });
    return a;
  }

  // ---- Library detail, with the plate strip ----
  let libDetailId = '';
  let libDetailCover = ''; // the cover, shown again when the picked plate is picked a second time
  function setLibDetailThumb(uri) {
    const box = $('lib-detail-thumb');
    box.textContent = '';
    if (uri) { const img = el('img'); img.alt = ''; img.src = uri; box.appendChild(img); } else box.appendChild(svg(ICON_CUBE_BIG));
  }
  function openLibDetail(i) {
    closeMenu();
    libDetailId = i.id;
    libDetailCover = state.libThumbs[i.id] || '';
    setLibDetailThumb(libDetailCover);
    if (i.has_thumbnail && !libDetailCover) askLibThumb(i.id);
    $('lib-detail-name').textContent = i.title || stem(i.name);
    $('lib-detail-sub').textContent = [i.designer ? t('by', 'by') + ' ' + i.designer : '', TYPE_LABELS[i.type] || i.type,
      fmtSize(i.size), fmtDate(i.mtime), i.sliced ? t('sliced', 'Sliced') : ''].filter(Boolean).join(' · ');
    const where = $('lib-detail-where');
    where.textContent = [i.name, folderLabel(i), i.category, i.vendor, i.license ? t('license', 'License') + ': ' + i.license : ''].filter(Boolean).join(' · ');
    where.title = i.root + (i.rel_dir ? '/' + i.rel_dir : '');
    const actions = $('lib-detail-actions');
    actions.textContent = '';
    libActions(i).forEach((m, k) => {
      const b = el('button', 'btn' + (k === 0 ? ' primary' : ''), m.label);
      b.type = 'button';
      b.addEventListener('click', () => { closeLibDetail(); m.run(); });
      actions.appendChild(b);
    });
    const strip = $('lib-detail-plates');
    strip.textContent = '';
    $('lib-detail-plates-wrap').hidden = !(i.type === '3mf' && i.plates > 0);
    if (i.type === '3mf' && i.plates > 0) {
      strip.appendChild(el('div', 'hint', t('loading', 'Loading...')));
      post('library_plates', { id: i.id });
    }
    $('lib-detail').hidden = false;
  }
  function closeLibDetail() { $('lib-detail').hidden = true; libDetailId = ''; }
  function receiveLibPlates(msg) {
    if (msg.id !== libDetailId || $('lib-detail').hidden) return;
    const strip = $('lib-detail-plates');
    strip.textContent = '';
    const plates = Array.isArray(msg.plates) ? msg.plates : [];
    if (!plates.length) { $('lib-detail-plates-wrap').hidden = true; return; }
    for (const p of plates) {
      const img = typeof p.image === 'string' && p.image.indexOf('data:image/png;base64,') === 0 ? p.image : '';
      const b = el('button', 'plate');
      b.type = 'button';
      const th = el('div', 'pthumb');
      if (img) { const im = el('img'); im.alt = ''; im.src = img; th.appendChild(im); } else th.appendChild(svg(ICON_CUBE));
      b.appendChild(th);
      const nm = el('div', 'pname');
      nm.appendChild(el('b', '', t('plate', 'Plate') + ' ' + (Number(p.index) || '')));
      if (p.name) nm.appendChild(document.createTextNode(' · ' + p.name));
      b.title = nm.textContent;
      b.appendChild(nm);
      b.addEventListener('click', () => {
        const on = !b.classList.contains('active');
        for (const x of strip.querySelectorAll('.plate.active')) x.classList.remove('active');
        b.classList.toggle('active', on);
        setLibDetailThumb(on && img ? img : libDetailCover);
      });
      strip.appendChild(b);
    }
  }

  // ---- toast ----
  let toastTimer = 0;
  function toast(text, error) {
    const box = $('toast');
    box.textContent = text;
    box.classList.toggle('error', !!error);
    box.hidden = !text;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { box.hidden = true; }, error ? 9000 : 5000);
  }

  // ---- Vendors ----
  let venThumbObserver = null;
  let venMoreObserver = null;
  const askVenThumb = thumbAsker('vendor_thumbs', () => state.venThumbs, () => state.venAsked, 'keys');
  const ICON_CUBE_BIG = ICON_CUBE;

  function isoSeconds(s) {
    const n = Date.parse(s || '');
    return isNaN(n) ? 0 : Math.floor(n / 1000);
  }
  function connectorOf(id) {
    return state.ven ? state.ven.connectors.find((c) => c.id === id) : null;
  }

  function receiveVendors(msg) {
    const ven = {
      connectors: Array.isArray(msg.connectors) ? msg.connectors : [],
      items: Array.isArray(msg.items) ? msg.items : [],
    };
    const keys = new Set(ven.items.map((i) => i.key));
    for (const k of Object.keys(state.venThumbs)) if (!keys.has(k)) delete state.venThumbs[k];
    state.venAsked = new Set(Object.keys(state.venThumbs));
    const keepScroll = state.ven !== null;
    state.ven = ven;
    if (state.section === 'vendors') renderVendors(keepScroll);
    if (!$('ven-editor').hidden && editor.id) renderEditorSlots();
    if (!$('ven-detail').hidden && detailKey) {
      const item = ven.items.find((i) => i.key === detailKey);
      if (item) openDetail(item); else closeDetail();
    }
  }

  function applyVendorThumbs(images) {
    for (const key of Object.keys(images)) {
      const uri = images[key];
      if (typeof uri !== 'string' || !/^data:image\/(png|jpeg|gif|webp);base64,/.test(uri)) continue;
      state.venThumbs[key] = uri;
      const c = document.querySelector('#vendors-grid .card[data-id="' + CSS.escape(key) + '"] .thumb');
      if (c) { c.textContent = ''; const img = el('img'); img.alt = ''; img.src = uri; c.appendChild(img); }
      if (detailKey === key) setDetailThumb(uri);
    }
  }

  function venMatchesExcept(i, skip) {
    const f = state.venFilter;
    if (skip !== 'connector' && f.connector.size && !f.connector.has(i.connector)) return false;
    if (skip !== 'tag' && f.tag.size && !(i.tags || []).some((x) => f.tag.has(x))) return false;
    if (skip !== 'license' && f.license.size && !f.license.has(i.license || '')) return false;
    const c = connectorOf(i.connector);
    return matches([i.name, i.designer, i.description, i.license, c && c.name, c && c.vendor].concat(i.tags || [])
      .concat((i.subs || []).map((s) => s.name + ' ' + s.variant)), state.search);
  }

  function connectorCard(c) {
    const box = el('div', 'conn');
    const top = el('div', 'top');
    const title = el('div', 'title', c.name);
    title.title = c.name + (c.vendor ? ' · ' + c.vendor : '');
    top.appendChild(title);
    if (c.vendor && c.vendor !== c.name) top.appendChild(el('span', 'badge', c.vendor));
    const more = el('button', 'more');
    more.type = 'button';
    more.setAttribute('aria-label', 'More');
    more.appendChild(svg(ICON_MORE));
    const menu = [
      { label: t('full_sync', 'Full Refresh'), title: t('full_sync_tip', 'Re-read every model (after changing settings)'), run: () => post('vendor_sync', { id: c.id, full: true }) },
      { label: t('test', 'Test connection'), run: () => post('vendor_test', { id: c.id }) },
      { label: t('edit', 'Edit'), run: () => openEditor(c) },
      { label: t('export', 'Export'), run: () => post('vendor_export_spec', { id: c.id }) },
      { label: t('copy_json', 'Copy JSON'), run: () => post('vendor_copy_spec', { id: c.id }) },
    ];
    if ((c.slots || []).some((s) => s.set)) menu.push({ label: t('forget', 'Forget credentials'), run: () => post('vendor_forget', { id: c.id }) });
    menu.push('-');
    menu.push({ label: t('delete_connector', 'Remove connector'), danger: true, run: () => post('vendor_delete', { id: c.id }) });
    more.addEventListener('click', (e) => { e.stopPropagation(); if (menuFor === more) closeMenu(); else openMenu(more, menu); });
    top.appendChild(more);
    box.appendChild(top);

    const lines = [];
    if (c.syncing) lines.push(t('syncing', 'Fetching...'));
    else if (c.synced_at) lines.push(c.count + ' ' + t('models', 'models') + ' · ' + t('synced', 'Fetched') + ' ' + fmtDate(c.synced_at));
    else lines.push(t('never_synced', 'Not fetched yet'));
    for (const l of lines) box.appendChild(el('div', 'line', l));
    const q = c.quota || {};
    if (q.limit) box.appendChild(el('div', 'line' + (Number(q.used) >= Number(q.limit) ? ' warn' : ''),
      t('api_calls', 'API calls') + ' ' + (q.used || '?') + ' / ' + q.limit + (q.resets ? ' · ' + t('resets', 'resets') + ' ' + fmtDate(isoSeconds(q.resets) || 0) || q.resets : '')));
    if (c.downloads_limited) box.appendChild(el('div', 'line', t('limited_downloads', 'Downloads count against a limit')));
    const missing = (c.slots || []).filter((s) => !s.set);
    if (missing.length) box.appendChild(el('div', 'line warn', t('credentials', 'Credentials') + ': ' + missing.map((s) => s.label).join(', ') + ' ' + t('not_set', 'not set')));
    if (c.full_next) box.appendChild(el('div', 'line warn', t('settings_changed', 'Settings changed: the next Fetch Changes reads every model again.')));
    if (c.template_warning) { const w = el('div', 'line warn', c.template_warning); w.style.whiteSpace = 'normal'; box.appendChild(w); }
    if (c.last_error) { const e = el('div', 'line err', c.last_error); box.appendChild(e); }

    const row = el('div', 'row');
    const sync = el('button', 'btn primary', c.syncing ? t('syncing', 'Fetching...') : t('sync', 'Fetch Changes'));
    sync.title = t('sync_tip', 'New and changed models since the last fetch');
    sync.type = 'button';
    sync.disabled = !!c.syncing;
    sync.addEventListener('click', () => post('vendor_sync', { id: c.id }));
    row.appendChild(sync);
    for (const slot of c.slots || []) {
      const b = el('button', 'btn', (slot.set ? t('change', 'Change') : t('set', 'Set')) + ' ' + slot.label);
      b.type = 'button';
      b.addEventListener('click', () => post('vendor_secret', { id: c.id, slot: slot.key }));
      row.appendChild(b);
    }
    box.appendChild(row);
    return box;
  }

  function renderVendorFilters() {
    const box = $('ven-filters');
    box.textContent = '';
    const ven = state.ven;
    if (!ven) return;
    const groups = [
      { key: 'connector', label: t('connector', 'Connector'), values: (i) => [i.connector], name: (v) => (connectorOf(v) || { name: v }).name },
      { key: 'tag', label: t('category', 'Category'), values: (i) => i.tags || [], name: (v) => v },
      { key: 'license', label: t('license', 'License'), values: (i) => [i.license || ''], name: (v) => v || t('license_not_set', 'Not set') },
    ];
    let any = false;
    for (const g of groups) {
      const all = new Map();
      for (const i of ven.items) for (const v of g.values(i)) all.set(v, 0);
      const sel = state.venFilter[g.key];
      for (const v of [...sel]) if (!all.has(v)) sel.delete(v);
      if (all.size < 2) continue;
      for (const i of ven.items) if (venMatchesExcept(i, g.key)) for (const v of g.values(i)) all.set(v, all.get(v) + 1);
      const row = el('div', 'filter-row');
      row.appendChild(el('span', 'label', g.label));
      const values = [...all.entries()].sort((a, b) => b[1] - a[1] || String(g.name(a[0])).localeCompare(String(g.name(b[0])))).slice(0, 40);
      for (const [v, n] of values) {
        const c = el('button', 'chip' + (sel.has(v) ? ' active' : ''), g.name(v));
        c.type = 'button';
        c.setAttribute('aria-pressed', sel.has(v) ? 'true' : 'false');
        c.appendChild(el('span', 'count', n));
        c.addEventListener('click', () => { if (sel.has(v)) sel.delete(v); else sel.add(v); renderVendors(); });
        row.appendChild(c);
      }
      box.appendChild(row);
      any = true;
    }
    if (any && Object.values(state.venFilter).some((f) => f.size)) {
      const row = el('div', 'filter-row');
      row.appendChild(el('span', 'label', ''));
      const c = el('button', 'chip clear', t('clear_filters', 'Clear filters'));
      c.type = 'button';
      c.addEventListener('click', () => { for (const f of Object.values(state.venFilter)) f.clear(); renderVendors(); });
      row.appendChild(c);
      box.appendChild(row);
    }
  }

  function itemMenu(i) {
    const menu = [];
    if (i.has_page) {
      menu.push({ label: t('open_page', 'Open vendor page'), run: () => post('vendor_open', { key: i.key }) });
      menu.push({ label: t('copy_link', 'Copy link'), run: () => post('vendor_copy', { key: i.key }) });
    }
    const subs = (i.subs || []).filter((s) => s.can_download);
    // Download & Open asks where to save, like Download, then opens the saved file in the slicer.
    if (i.can_download) {
      menu.push({ label: t('download', 'Download'), download: true, run: () => post('vendor_download', { key: i.key }) });
      menu.push({ label: t('download_open', 'Download & Open'), download: true, run: () => post('vendor_download', { key: i.key, open: true }) });
    } else if (subs.length === 1) {
      menu.push({ label: t('download', 'Download'), download: true, run: () => post('vendor_download', { key: i.key, sub: subs[0].id }) });
      menu.push({ label: t('download_open', 'Download & Open'), download: true, run: () => post('vendor_download', { key: i.key, sub: subs[0].id, open: true }) });
    }
    return menu;
  }

  function vendorCard(i) {
    const c0 = connectorOf(i.connector);
    const badges = [];
    if ((i.subs || []).length > 1) badges.push({ text: i.subs.length + ' ' + t('files', 'files') });
    const meta = el('div', 'meta');
    const upd = fmtDate(isoSeconds(i.updated));
    if (upd) meta.appendChild(el('span', '', upd));
    const c = card({
      name: i.name,
      image: state.venThumbs[i.key] || '',
      badges: badges,
      lines: [i.designer ? t('by', 'by') + ' ' + i.designer : '', [c0 && c0.name].concat((i.tags || []).slice(0, 3)).filter(Boolean).join(' · '), i.license || ''],
      meta: meta,
      onOpen: () => openDetail(i),
      menu: itemMenu(i),
    });
    c.dataset.id = i.key;
    if (i.has_thumb && !state.venThumbs[i.key]) {
      if (venThumbObserver) venThumbObserver.observe(c); else askVenThumb(i.key);
    }
    return c;
  }

  function renderMoreVendors() {
    const end = Math.min(state.venShown.length, state.venRendered + LIB_PAGE);
    const frag = document.createDocumentFragment();
    for (let k = state.venRendered; k < end; ++k) frag.appendChild(vendorCard(state.venShown[k]));
    $('vendors-grid').appendChild(frag);
    state.venRendered = end;
  }

  // ---- CSV export: the options behind the gear ----
  // Remembered per viewer: the last choice, and the choice made while exporting one connector alone.
  const CSV_MAX_KEY = 'ven-csv-max';
  function loadCsvMax() {
    try {
      const v = JSON.parse(localStorage.getItem(CSV_MAX_KEY) || '{}');
      const obj = (x) => (x && typeof x === 'object' ? x : {});
      return { last: v && v.last !== undefined ? v.last : null, byId: obj(v && v.byId),
               rowsLast: v && v.rowsLast ? v.rowsLast : null, rowsById: obj(v && v.rowsById) };
    } catch (e) { return { last: null, byId: {}, rowsLast: null, rowsById: {} }; }
  }
  function saveCsvChoice(st) {
    try { localStorage.setItem(CSV_MAX_KEY, JSON.stringify(st)); } catch (e) { /* private window: not remembered */ }
  }
  function csvScope() {
    const ids = [];
    for (const i of state.venShown) if (ids.indexOf(i.connector) < 0) ids.push(i.connector);
    return ids.map((id) => {
      const c = connectorOf(id);
      const csv = c && c.spec && c.spec.csv;
      return { id: id, limit: csv ? CsvMax.clean(csv.max_records) : 0, rows: csv ? CsvMax.cleanRows(csv.rows) : '' };
    });
  }
  // What the next "Export CSV" click uses (see csvmax.js for where the starting values come from).
  let csvOpts = { rows: 'model', max: 0 };
  function rememberCsvOpts(o) {
    const st = loadCsvMax();
    st.last = o.max;
    st.rowsLast = o.rows;
    const scope = csvScope();
    if (scope.length === 1) { st.byId[scope[0].id] = o.max; st.rowsById[scope[0].id] = o.rows; }
    saveCsvChoice(st);
  }
  function csvSummary() {
    return CsvMax.summarize(csvOpts.rows, csvOpts.max, {
      model: t('csv_sum_model', 'Per model'), file: t('csv_sum_file', 'Per file'),
      all: t('csv_sum_all', 'all in one file'), per: t('csv_sum_per', 'per file') });
  }
  // The current settings stay visible without opening the dialog: in the buttons' tooltips.
  function updateCsvButtons() {
    const sum = csvSummary(), name = t('csv_options', 'Export options');
    $('ven-csv').title = t('export_csv', 'Export CSV') + ': ' + sum;
    $('ven-csv-gear').title = name + ': ' + sum;
    $('ven-csv-gear').setAttribute('aria-label', name);
  }
  function resetCsvOpts() {
    const stored = loadCsvMax(), scope = csvScope();
    csvOpts = { rows: CsvMax.defaultRows(scope, stored), max: CsvMax.defaultMax(scope, stored) };
    updateCsvButtons();
  }

  // The Export options dialog is a list of sections. To add another group of settings (an export
  // template, column mappings...), push one more entry onto EXPORT_SECTIONS:
  //   { id, title(), build(box, focusables) -> { validate() -> '' or an error text, commit() } }
  // build() fills `box` with the section's controls; OK calls every handle's validate(), and only when
  // all pass, every commit(). Nothing else in the dialog needs to change.
  const EXPORT_SECTIONS = [];
  let exportHandles = [];
  let exportOptsReturn = null;

  EXPORT_SECTIONS.push({
    id: 'csv',
    title: () => t('csv_section', 'CSV'),
    build(box) {
      let rows = csvOpts.rows, max = csvOpts.max;
      const group = el('div', 'opt-field');
      group.setAttribute('role', 'radiogroup');
      const gl = el('span', 'opt-label', t('csv_rows', 'Rows'));
      gl.id = 'opt-csv-rows-label';
      group.setAttribute('aria-labelledby', gl.id);
      group.appendChild(gl);
      const radios = [];
      for (const [value, key, fallback] of [['model', 'csv_rows_model', 'One row per model'], ['file', 'csv_rows_file', 'One row per file']]) {
        const lab = el('label', 'opt-radio');
        const r = el('input');
        r.type = 'radio';
        r.name = 'opt-csv-rows';
        r.value = value;
        r.checked = rows === value;
        r.addEventListener('change', () => { if (r.checked) rows = value; });
        lab.appendChild(r);
        lab.appendChild(el('span', '', t(key, fallback)));
        group.appendChild(lab);
        radios.push(r);
      }
      group.appendChild(el('p', 'opt-hint', t('csv_rows_tip', 'One row per model: file names and sizes are folded into file_count, file_names and total_size_bytes. One row per file: a row for each file of a model.')));
      box.appendChild(group);

      const mf = el('div', 'opt-field');
      const ml = el('label', 'opt-label', t('csv_max', 'Max records per file'));
      ml.htmlFor = 'opt-csv-max';
      mf.appendChild(ml);
      const row = el('div', 'opt-row');
      const sel = el('select');
      sel.id = 'opt-csv-max';
      for (const n of CsvMax.PRESETS) {
        const o = el('option', '', n ? String(n) : t('all', 'All'));
        o.value = String(n);
        sel.appendChild(o);
      }
      const oc = el('option', '', t('csv_custom', 'Custom...'));
      oc.value = 'custom';
      sel.appendChild(oc);
      const custom = el('input');
      custom.type = 'number';
      custom.min = '1';
      custom.max = String(CsvMax.CAP);
      custom.step = '1';
      custom.id = 'opt-csv-custom';
      custom.setAttribute('aria-label', t('csv_max', 'Max records per file'));
      if (CsvMax.PRESETS.indexOf(max) >= 0) sel.value = String(max);
      else { sel.value = 'custom'; custom.value = String(max); }
      custom.hidden = sel.value !== 'custom';
      const err = el('p', 'opt-error');
      err.setAttribute('role', 'alert');
      err.hidden = true;
      sel.addEventListener('change', () => {
        custom.hidden = sel.value !== 'custom';
        err.hidden = true;
        if (sel.value === 'custom') custom.focus();
      });
      custom.addEventListener('input', () => { err.hidden = true; });
      row.appendChild(sel);
      row.appendChild(custom);
      mf.appendChild(row);
      mf.appendChild(err);
      mf.appendChild(el('p', 'opt-hint', t('csv_max_tip', 'More records than this are written as numbered files (name_1.csv, name_2.csv...)')));
      box.appendChild(mf);

      const value = () => (sel.value === 'custom' ? CsvMax.clean(custom.value) : Number(sel.value) || 0);
      return {
        validate() {
          if (sel.value === 'custom' && !value()) {
            err.textContent = t('csv_bad_max', 'Enter a whole number of 1 or more.');
            err.hidden = false;
            custom.focus();
            return err.textContent;
          }
          return '';
        },
        commit() {
          csvOpts = { rows: rows, max: value() };
          rememberCsvOpts(csvOpts);
          updateCsvButtons();
        },
      };
    },
  });

  function openExportOpts() {
    const body = $('ven-export-opts-body');
    body.textContent = '';
    exportHandles = [];
    for (const sec of EXPORT_SECTIONS) {
      const fs = el('fieldset', 'opt-section');
      fs.dataset.section = sec.id;
      fs.appendChild(el('legend', '', sec.title()));
      exportHandles.push(sec.build(fs));
      body.appendChild(fs);
    }
    exportOptsReturn = document.activeElement;
    $('ven-export-opts').hidden = false;
    const first = $('ven-export-opts').querySelector('input:checked') || $('ven-export-opts').querySelector('select, input, button');
    if (first) first.focus();
  }
  function closeExportOpts() {
    $('ven-export-opts').hidden = true;
    exportHandles = [];
    const back = exportOptsReturn && document.body.contains(exportOptsReturn) ? exportOptsReturn : $('ven-csv-gear');
    exportOptsReturn = null;
    back.focus();
  }
  function commitExportOpts() {
    for (const h of exportHandles) if (h.validate()) return;
    for (const h of exportHandles) h.commit();
    closeExportOpts();
  }
  // Tab stays inside the dialog; Enter is OK (a button keeps its own meaning); Esc cancels.
  function exportOptsKey(e) {
    const dlg = $('ven-export-opts');
    if (dlg.hidden) return;
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); closeExportOpts(); return; }
    if (e.key === 'Enter' && e.target.tagName !== 'BUTTON') { e.preventDefault(); commitExportOpts(); return; }
    if (e.key !== 'Tab') return;
    const items = Array.from(dlg.querySelectorAll('input, select, button')).filter((x) => !x.disabled && x.offsetParent !== null);
    if (!items.length) return;
    const first = items[0], last = items[items.length - 1];
    if (!dlg.contains(document.activeElement)) { e.preventDefault(); first.focus(); }
    else if (e.shiftKey && document.activeElement === first) { e.preventDefault(); last.focus(); }
    else if (!e.shiftKey && document.activeElement === last) { e.preventDefault(); first.focus(); }
  }

  // The settings start over from the remembered/default values only when the set of connectors
  // listed changes, so a choice the user just made is not reset by a re-render (a sync, a search).
  let csvShownScope = null;
  function csvScopeKey() { return csvScope().map((c) => c.id + ':' + c.limit + ':' + c.rows).join('|'); }

  function renderVendors(keepScroll) {
    const section = $('vendors');
    const scroll = keepScroll ? section.scrollTop : 0;
    const grid = $('vendors-grid'), empty = $('vendors-empty'), emptyText = $('vendors-empty-text');
    grid.textContent = '';
    $('ven-connectors').textContent = '';
    if (venThumbObserver) venThumbObserver.disconnect();
    if (venMoreObserver) venMoreObserver.disconnect();
    state.venShown = [];
    state.venRendered = 0;
    if (state.ven === null) { emptyText.textContent = t('loading', 'Loading...'); empty.hidden = false; return; }
    const ven = state.ven;
    for (const c of ven.connectors) $('ven-connectors').appendChild(connectorCard(c));
    renderVendorFilters();
    $('ven-status').textContent = ven.connectors.length ? ven.items.length + ' ' + t('models', 'models') : '';
    $('ven-csv').disabled = !ven.items.length;
    state.venShown = sortBy(ven.items.filter((i) => venMatchesExcept(i, '')), state.sort.vendors,
      (i) => i.name || '', (i) => isoSeconds(i.updated));
    if (csvShownScope === null || csvScopeKey() !== csvShownScope) resetCsvOpts();
    csvShownScope = csvScopeKey();
    if ('IntersectionObserver' in window) {
      venThumbObserver = new IntersectionObserver((entries) => {
        for (const e of entries) if (e.isIntersecting) { askVenThumb(e.target.dataset.id); venThumbObserver.unobserve(e.target); }
      }, { root: section, rootMargin: '400px' });
      venMoreObserver = new IntersectionObserver((entries) => {
        if (entries.some((e) => e.isIntersecting) && state.venRendered < state.venShown.length) renderMoreVendors();
      }, { root: section, rootMargin: '800px' });
    }
    renderMoreVendors();
    while (keepScroll && state.venRendered < state.venShown.length && grid.scrollHeight < scroll + section.clientHeight) renderMoreVendors();
    if (keepScroll) section.scrollTop = scroll;
    if (venMoreObserver) venMoreObserver.observe($('ven-more'));
    else while (state.venRendered < state.venShown.length) renderMoreVendors();
    empty.hidden = state.venShown.length > 0;
    emptyText.textContent = !ven.connectors.length ? t('vendors_empty', 'Connect a vendor\'s API to browse the models you have access to.')
      : !ven.items.length ? t('vendor_no_items', 'Nothing fetched yet. Set the credentials, then Fetch Changes.')
        : t('no_match', 'Nothing matches your search.');
  }

  // ---- Vaults ----
  // A source's card: a vault, or the Library's folders (and, if Vendors and Vaults are ever merged, a
  // vendor connector: it has the same look, .conn). opts: {title, cls, kind, badge, lines: [{text,
  // cls, title}], buttons: [{label, primary, title, disabled, run}], menu: [entries for openMenu]}.
  function sourceCard(opts) {
    const box = el('div', 'conn' + (opts.cls ? ' ' + opts.cls : ''));
    box.setAttribute('role', 'listitem');
    const top = el('div', 'top');
    const title = el('div', 'title', opts.title);
    title.title = opts.title;
    top.appendChild(title);
    if (opts.badge) top.appendChild(el('span', 'badge', opts.badge));
    if (opts.menu && opts.menu.length) {
      const more = el('button', 'more');
      more.type = 'button';
      more.setAttribute('aria-label', t('more_actions', 'More actions') + ': ' + opts.title);
      more.appendChild(svg(ICON_MORE));
      more.addEventListener('click', (e) => { e.stopPropagation(); if (menuFor === more) closeMenu(); else openMenu(more, opts.menu); });
      top.appendChild(more);
    }
    box.appendChild(top);
    if (opts.kind) box.appendChild(el('div', 'kind', opts.kind));
    for (const l of opts.lines || []) {
      if (!l || !l.text) continue;
      const d = el('div', 'line' + (l.cls ? ' ' + l.cls : ''), l.text);
      d.title = l.title || l.text;
      box.appendChild(d);
    }
    if (opts.buttons && opts.buttons.length) {
      const row = el('div', 'row');
      for (const b of opts.buttons) {
        const btn = el('button', 'btn' + (b.primary ? ' primary' : ''), b.label);
        btn.type = 'button';
        if (b.title) btn.title = b.title;
        btn.disabled = !!b.disabled;
        btn.addEventListener('click', b.run);
        row.appendChild(btn);
      }
      box.appendChild(row);
    }
    return box;
  }

  // The Library's folders, local or a mounted NAS share, as one vault card: they are managed in the Library.
  function foldersCard(lib) {
    const lines = [{ text: lib.folders.length + ' ' + t('folders_count', 'folders') + ' · ' + lib.items.length + ' ' + t('files', 'files') }];
    for (const f of lib.folders) if (f.scanned && !f.online)
      lines.push({ text: leaf(f.path) + ': ' + t('offline', 'Not reachable, showing the files from the last scan'), cls: 'warn', title: f.path });
    return sourceCard({
      title: t('vault_folders', 'Folders and network shares'), cls: 'folders', kind: t('library', 'Library'), lines: lines,
      buttons: [{ label: t('show_in_library', 'Show in Library'), primary: true, run: () => showSection('library', true) },
                { label: t('manage_folders', 'Manage folders'), run: openFolders }],
    });
  }

  // ---- vault cards and files ----
  function vaultOf(id) { return state.vlt ? state.vlt.vaults.find((v) => v.id === id) : null; }
  function vaultKindLabel(v) {
    if (v.builtin === 'synology') return t('kind_synology', 'Synology NAS');
    return t('kind_' + v.kind, { webdav: 'WebDAV', azure_blob: 'Azure Blob', s3: 'S3-compatible' }[v.kind] || v.kind);
  }

  function vaultCard(v) {
    const lines = [];
    lines.push({ text: v.address + (v.bucket ? ' · ' + v.bucket : '') + (v.prefix ? ' · ' + v.prefix : '') });
    if (v.syncing) lines.push({ text: t('fetching', 'Fetching...') });
    else if (v.synced_at) lines.push({ text: v.count + ' ' + t('files', 'files') + ' · ' + t('fetched', 'Fetched') + ' ' + fmtDate(v.synced_at) });
    else lines.push({ text: t('not_fetched', 'Not fetched yet') });
    if (v.partial) lines.push({ text: t('listing_partial', 'The listing stopped early: not every file is shown.'), cls: 'warn' });
    const missing = (v.slots || []).filter((s) => !s.set);
    if (missing.length) lines.push({ text: t('credentials', 'Credentials') + ': ' + missing.map((s) => s.label).join(', ') + ' ' + t('not_set', 'not set'), cls: 'warn' });
    else if ((v.slots || []).length)
      lines.push({ text: t('credentials', 'Credentials') + ': ' + (v.secure ? t('saved_secure', 'saved in your system\'s credential store') : t('saved_session', 'kept until EdgeSlicer closes')) });
    if (v.http) lines.push(v.http_ok ? { text: t('vault_http_ok', 'Unencrypted (http) on your local network; warning turned off'), cls: 'warn' }
      : { text: t('vault_http', 'Unencrypted (http) on your local network'), cls: 'warn' });
    if (v.sas_expires) {
      const soon = v.sas_expires - Date.now() / 1000 < 7 * 86400;
      lines.push({ text: t('sas_expires', 'SAS link expires') + ' ' + fmtDate(v.sas_expires), cls: soon ? 'warn' : '' });
    }
    lines.push({ text: t('downloads_to', 'Downloads to') + ' ' + leaf(v.downloads), title: v.downloads });
    if (v.last_error) lines.push({ text: v.last_error, cls: 'err' });
    const buttons = [{ label: v.syncing ? t('fetching', 'Fetching...') : t('fetch_files', 'Fetch files'), primary: true, disabled: v.syncing,
      run: () => post('vault_sync', { id: v.id }) }];
    for (const s of v.slots || [])
      buttons.push({ label: (s.set ? t('change', 'Change') : t('set', 'Set')) + ' ' + s.label, run: () => post('vault_secret', { id: v.id, slot: s.key }) });
    const menu = [
      { label: t('test', 'Test connection'), run: () => post('vault_test', { id: v.id }) },
      { label: t('edit', 'Edit'), run: () => openVaultEditor(v, null) },
      { label: t('open_downloads', 'Open downloads folder'), run: () => post('vault_open_folder', { id: v.id }) },
    ];
    if ((v.slots || []).some((s) => s.set)) menu.push({ label: t('forget', 'Forget credentials'), run: () => post('vault_forget', { id: v.id }) });
    menu.push('-');
    menu.push({ label: t('remove_vault', 'Remove vault'), danger: true, run: () => post('vault_delete', { id: v.id }) });
    const box = sourceCard({ title: v.name, cls: 'vault', kind: vaultKindLabel(v), lines: lines, buttons: buttons, menu: menu });
    box.dataset.vault = v.id;
    return box;
  }

  const VAULT_TYPES = { '3mf': '3MF', stl: 'STL', step: 'STEP', stp: 'STEP', obj: 'OBJ', zip: 'ZIP' };
  function vaultFileMatches(f, skip) {
    const fl = state.vltFilter;
    if (skip !== 'vault' && fl.vault.size && !fl.vault.has(f.vault)) return false;
    if (skip !== 'type' && fl.type.size && !fl.type.has(VAULT_TYPES[f.type] || f.type)) return false;
    const v = vaultOf(f.vault);
    return matches([f.name, f.folder, v && v.name], state.search);
  }

  function vaultFileCard(f) {
    const v = vaultOf(f.vault);
    const meta = el('div', 'meta');
    for (const x of [fmtDate(f.mtime), fmtSize(f.size)]) if (x) meta.appendChild(el('span', '', x));
    const open = () => post('vault_download', { key: f.key, open: true });
    const c = card({
      name: stem(f.name) || f.name,
      badges: [{ text: VAULT_TYPES[f.type] || f.type.toUpperCase() }],
      lines: [[v && v.name, f.folder].filter(Boolean).join(' · ')],
      meta: meta,
      onOpen: open,
      menu: [
        { label: t('download_open', 'Download & Open'), run: open },
        { label: t('download', 'Download'), run: () => post('vault_download', { key: f.key }) },
      ],
    });
    c.dataset.id = f.key;
    c.title = f.name;
    return c;
  }

  function renderVaultFilters(files) {
    const box = $('vault-filters');
    box.textContent = '';
    const groups = [
      { key: 'vault', label: t('vaults', 'Vaults'), value: (f) => f.vault, name: (id) => (vaultOf(id) || { name: id }).name },
      { key: 'type', label: t('type', 'Type'), value: (f) => VAULT_TYPES[f.type] || f.type, name: (x) => x },
    ];
    let any = false;
    for (const g of groups) {
      const all = new Map();
      for (const f of files) all.set(g.value(f), 0);
      const sel = state.vltFilter[g.key];
      for (const x of [...sel]) if (!all.has(x)) sel.delete(x);
      if (all.size < 2) continue;
      for (const f of files) if (vaultFileMatches(f, g.key)) all.set(g.value(f), all.get(g.value(f)) + 1);
      const row = el('div', 'filter-row');
      row.appendChild(el('span', 'label', g.label));
      for (const [x, n] of [...all.entries()].sort((a, b) => String(g.name(a[0])).localeCompare(String(g.name(b[0]))))) {
        const c = el('button', 'chip' + (sel.has(x) ? ' active' : ''), g.name(x));
        c.type = 'button';
        c.setAttribute('aria-pressed', sel.has(x) ? 'true' : 'false');
        c.appendChild(el('span', 'count', n));
        c.addEventListener('click', () => { if (sel.has(x)) sel.delete(x); else sel.add(x); renderVaults(); });
        row.appendChild(c);
      }
      box.appendChild(row);
      any = true;
    }
    if (any && Object.values(state.vltFilter).some((f) => f.size)) {
      const row = el('div', 'filter-row');
      row.appendChild(el('span', 'label', ''));
      const c = el('button', 'chip clear', t('clear_filters', 'Clear filters'));
      c.type = 'button';
      c.addEventListener('click', () => { for (const f of Object.values(state.vltFilter)) f.clear(); renderVaults(); });
      row.appendChild(c);
      box.appendChild(row);
    }
  }

  let vaultMoreObserver = null;
  function renderMoreVaultFiles() {
    const end = Math.min(state.vltShown.length, state.vltRendered + LIB_PAGE);
    const frag = document.createDocumentFragment();
    for (let k = state.vltRendered; k < end; ++k) frag.appendChild(vaultFileCard(state.vltShown[k]));
    $('vault-grid').appendChild(frag);
    state.vltRendered = end;
  }

  function renderVaults(keepScroll) {
    const section = $('vaults');
    const scroll = keepScroll ? section.scrollTop : 0;
    const list = $('vault-list'), empty = $('vaults-empty'), grid = $('vault-grid');
    list.textContent = '';
    grid.textContent = '';
    if (vaultMoreObserver) vaultMoreObserver.disconnect();
    state.vltShown = [];
    state.vltRendered = 0;
    const lib = state.lib, vlt = state.vlt;
    if (vlt) for (const v of vlt.vaults) list.appendChild(vaultCard(v));
    if (lib && lib.folders.length) list.appendChild(foldersCard(lib));
    const files = vlt ? vlt.files : [];
    renderVaultFilters(files);
    $('vault-status').textContent = vlt && vlt.vaults.length ? files.length + ' ' + t('files', 'files') : '';
    state.vltShown = sortBy(files.filter((f) => vaultFileMatches(f, '')), state.sort.vaults, (f) => f.name || '', (f) => f.mtime || 0);
    if ('IntersectionObserver' in window) {
      vaultMoreObserver = new IntersectionObserver((entries) => {
        if (entries.some((e) => e.isIntersecting) && state.vltRendered < state.vltShown.length) renderMoreVaultFiles();
      }, { root: section, rootMargin: '800px' });
    }
    renderMoreVaultFiles();
    while (keepScroll && state.vltRendered < state.vltShown.length && grid.scrollHeight < scroll + section.clientHeight) renderMoreVaultFiles();
    if (keepScroll) section.scrollTop = scroll;
    if (vaultMoreObserver) vaultMoreObserver.observe($('vault-more'));
    else while (state.vltRendered < state.vltShown.length) renderMoreVaultFiles();

    const loading = lib === null || vlt === null;
    const noVaults = !vlt || !vlt.vaults.length;
    empty.hidden = state.vltShown.length > 0 || (!loading && noVaults && list.childNodes.length > 0);
    $('vaults-empty-text').textContent = loading ? t('loading', 'Loading...')
      : noVaults ? t('vaults_empty', 'Vaults are your own model storage: a NAS, a network share or cloud storage. Add one to browse its models here and open them straight into a project.')
        : !files.length ? t('vault_files_empty', 'No model files listed yet. Set the credentials, then Fetch files.')
          : t('no_match', 'Nothing matches your search.');
    $('vault-empty-add').hidden = loading || !noVaults;
  }

  function receiveVaults(msg) {
    state.vlt = {
      vaults: Array.isArray(msg.vaults) ? msg.vaults : [],
      files: Array.isArray(msg.files) ? msg.files : [],
      builtins: Array.isArray(msg.builtins) ? msg.builtins : [],
      downloadsDefault: String(msg.downloads_default || ''),
    };
    if (state.section === 'vaults') renderVaults(true);
    if (!$('vault-editor').hidden) renderVaultSlots();
  }

  // ---- Plugins ----
  function receivePlugins(msg) {
    state.plug = {
      items: Array.isArray(msg.items) ? msg.items : [],
      loading: !!msg.loading,
      error: String(msg.error || ''),
      catalog: !!msg.catalog,
      host_fallback: !!msg.host_fallback,
      no_sandbox_count: Number(msg.no_sandbox_count) || 0,
    };
    if (!state.plug.no_sandbox_count) state.plugReview = false;
    $('plug-catalog').hidden = !state.plug.catalog;
    if (state.section === 'plugins') renderPlugins();
    stopSpin();
  }

  function withoutSandbox(p) { return !!(p.no_sandbox || p.sandbox_unavailable || p.sandbox_choice === 'chosen'); }

  function pluginCard(p) {
    const badges = [];
    // First, so it is never the badge that is cut off. "No sandbox" is what EdgeSlicer sees of the
    // running helper; a choice whose helper is not running yet says so in words.
    if (p.no_sandbox) badges.push({ text: t('no_sandbox', 'No sandbox'), cls: 'warn' });
    else if (p.sandbox_choice === 'chosen') badges.push({ text: t('no_sandbox_next', 'No sandbox at next use') });
    else if (p.sandbox_choice === 'preparing') badges.push({ text: t('no_sandbox_preparing', 'Installing its Python packages...') });
    if (p.sandbox_unavailable) badges.push({ text: t('sandbox_unavailable', 'Sandbox unavailable (Run anyway)'), cls: 'warn' });
    if (p.trust) badges.push({ text: p.trust, cls: 'plug-trust' }); // Phase 5 slot
    if (p.error) badges.push({ text: t('plugin_error', 'Error'), cls: 'warn' });
    else if (p.loading) badges.push({ text: t('loading', 'Loading...') });
    else if (p.loaded) badges.push({ text: t('loaded', 'Loaded'), cls: 'accent' });
    else if (p.enabled) badges.push({ text: t('enabled_not_loaded', 'Enabled, not loaded'), cls: 'warn' });
    else badges.push({ text: t('not_loaded', 'Not loaded') });
    if (p.run_state === 'running') badges.push({ text: t('plugin_running', 'Running'), cls: 'accent' });
    else if (p.run_state === 'success') badges.push({ text: t('plugin_run_ok', 'Ran'), cls: 'accent' });
    else if (p.run_state === 'failure') badges.push({ text: t('plugin_run_fail', 'Run failed'), cls: 'warn' });
    if (p.update_available) badges.push({ text: t('update_available', 'Update available'), cls: 'warn' });
    if (p.in_process_pipeline) badges.push({ text: t('in_process_pipeline', 'Early slicing steps run unsandboxed in-process'), cls: 'warn' });
    if (p.lan_access === 'allowed') badges.push({ text: t('lan_allowed', 'Local network allowed'), cls: 'warn' });
    if (p.localhost_access === 'allowed') badges.push({ text: t('localhost_allowed', 'Localhost allowed'), cls: 'warn' });
    if (p.import_access === 'allowed') badges.push({ text: t('imports_allowed', 'Imports allowed'), cls: 'warn' });
    else if (p.import_access === 'denied') badges.push({ text: t('imports_off', 'Imports off') });
    if (p.link_access === 'allowed') badges.push({ text: t('links_allowed', 'Opens links'), cls: 'warn' });
    else if (p.link_access === 'denied') badges.push({ text: t('links_off', 'Links off') });
    if (p.preset_access === 'allowed') badges.push({ text: t('presets_allowed', 'Changes presets'), cls: 'warn' });
    else if (p.preset_access === 'denied') badges.push({ text: t('presets_off', 'Preset changes off') });
    for (const typ of p.types || []) badges.push({ text: typ });
    badges.push({ text: p.source === 'catalog' ? t('source_catalog', 'Catalog') : t('source_local', 'Local file') });

    const meta = el('div', 'plug-caps');
    for (const cap of p.capabilities || []) {
      const lab = el('label', 'plug-cap');
      const cb = el('input');
      cb.type = 'checkbox';
      cb.checked = !!cap.enabled;
      cb.disabled = !p.loaded;
      cb.addEventListener('click', (e) => e.stopPropagation());
      cb.addEventListener('change', () => post('plugin_capability_toggle', {
        key: p.plugin_key, name: cap.name, type: cap.type, enabled: cb.checked,
      }));
      lab.appendChild(cb);
      lab.appendChild(el('span', '', (cap.type ? cap.type + ': ' : '') + (cap.name || '')));
      // Orca 2.5 Plugins > Config > <capability>: the capability's own config page (or the JSON
      // editor), saved as its global defaults. Loaded capabilities only (the type is known then).
      if (p.loaded && cap.type && cap.name) {
        const cfg = el('button', 'btn plug-cap-config', t('plugin_config', 'Config'));
        cfg.type = 'button';
        cfg.title = t('plugin_config_tip', "Open this capability's configuration");
        cfg.addEventListener('click', (e) => {
          e.preventDefault();
          e.stopPropagation();
          post('plugin_configure', { key: p.plugin_key, name: cap.name, type: cap.type });
        });
        lab.appendChild(cfg);
      }
      meta.appendChild(lab);
    }

    const on = !!(p.loaded || p.enabled);
    const menu = [
      { label: on ? t('disable', 'Disable') : t('enable', 'Enable'),
        run: () => post('plugin_toggle', { key: p.plugin_key, enabled: !on }) },
      { label: t('reload', 'Reload'), run: () => post('plugin_reload', { key: p.plugin_key }) },
      { label: t('reload_clear', 'Reload (clear dependency cache)'), run: () => post('plugin_reload', { key: p.plugin_key, clear: true }) },
    ];
    if (p.can_run) menu.push({ label: t('run_script', 'Run'), run: () => post('plugin_run', { key: p.plugin_key }) });
    if (p.running_unsandboxed) menu.push({ label: t('revoke_unsandboxed', 'Revoke unsandboxed run'),
      run: () => post('plugin_clear_unsandboxed', { key: p.plugin_key }) });
    // Only asks: EdgeSlicer shows its own question, and only that turns the sandbox off.
    if (p.sandbox_choice === 'offer') menu.push({ label: t('no_sandbox_run', 'Run without the sandbox...'),
      run: () => post('plugin_no_sandbox', { key: p.plugin_key }) });
    else if (p.sandbox_choice === 'chosen') menu.push({ label: t('no_sandbox_back', 'Use the sandbox again'),
      run: () => post('plugin_use_sandbox', { key: p.plugin_key }) });
    // Without the sandbox the plugin reaches both networks directly: nothing to allow.
    const boxed = p.sandbox_choice !== 'chosen';
    if (p.lan_access === 'allowed') menu.push({ label: t('lan_revoke', 'Revoke local network access'),
      run: () => post('plugin_lan_revoke', { key: p.plugin_key }) });
    else if (boxed) menu.push({ label: t('lan_allow', 'Allow local network access'),
      run: () => post('plugin_lan_allow', { key: p.plugin_key }) });
    if (p.localhost_access === 'allowed') menu.push({ label: t('localhost_revoke', 'Revoke localhost access'),
      run: () => post('plugin_localhost_revoke', { key: p.plugin_key }) });
    else if (boxed) menu.push({ label: t('localhost_allow', 'Allow localhost access'),
      run: () => post('plugin_localhost_allow', { key: p.plugin_key }) });
    // Plugin imports: Revoke turns them off; "Ask before imports" goes back to a question each time.
    if (p.import_access === 'denied') menu.push({ label: t('import_ask', 'Ask before imports'),
      run: () => post('plugin_import_ask', { key: p.plugin_key }) });
    else menu.push({ label: t('import_revoke', 'Revoke import access'),
      run: () => post('plugin_import_revoke', { key: p.plugin_key }) });
    // Open shim: "Always open links" is undone here; Off refuses links without asking.
    if (p.link_access === 'denied') menu.push({ label: t('links_ask', 'Ask before opening links'),
      run: () => post('plugin_links_ask', { key: p.plugin_key }) });
    else menu.push({ label: t('links_turn_off', 'Turn off link opening'),
      run: () => post('plugin_links_off', { key: p.plugin_key }) });
    // Preset writes: "Always" is undone here; Off refuses preset changes without asking.
    if (p.preset_access === 'denied') menu.push({ label: t('presets_ask', 'Ask before changing presets'),
      run: () => post('plugin_presets_ask', { key: p.plugin_key }) });
    else menu.push({ label: t('presets_turn_off', 'Turn off preset changes'),
      run: () => post('plugin_presets_off', { key: p.plugin_key }) });
    // PR 3: EdgeSlicer's kept copies of what the plugin added, and the plugin's own storage.
    if (p.imports_bytes > 0) menu.push({ label: t('open_imports', 'Open imports folder'),
      run: () => post('plugin_open_imports', { key: p.plugin_key }) });
    menu.push({ label: t('clear_plugin_data', 'Clear plugin data') + (p.storage_bytes > 0 ? ' (' + fmtSize(p.storage_bytes) + ')' : ''),
      run: () => post('plugin_clear_data', { key: p.plugin_key }) });
    menu.push({ label: t('configure', 'Configure'), run: () => post('plugin_configure', { key: p.plugin_key }) });
    menu.push({ label: t('permissions', 'Permissions'), run: () => post('plugin_permissions', { key: p.plugin_key }) });
    if (p.update_available) menu.push({ label: t('update_available', 'Update available'), run: () => post('plugin_update', { key: p.plugin_key }) });
    menu.push({ label: t('show_in_folder', 'Show in folder'), run: () => post('plugin_reveal', { key: p.plugin_key }) });
    menu.push('-');
    menu.push({ label: t('delete', 'Delete'), danger: true, run: () => post('plugin_delete', { key: p.plugin_key }) });

    const author = p.author ? t('by', 'by') + ' ' + p.author : '';
    const c = card({
      name: p.name || p.plugin_key,
      missing: !!p.error,
      badges: badges,
      lines: [p.version, author, p.run_message || p.error || p.description || ''],
      meta: meta.childNodes.length ? meta : null,
      menu: menu,
    });
    c.dataset.id = p.plugin_key;
    return c;
  }

  function renderPlugins() {
    const grid = $('plugins-grid'), empty = $('plugins-empty'), emptyText = $('plugins-empty-text');
    const err = $('plug-error'), errText = $('plug-error-text');
    grid.textContent = '';
    const plug = state.plug;
    if (plug === null) {
      emptyText.textContent = t('loading', 'Loading...');
      empty.hidden = false;
      $('plug-empty-install').hidden = true;
      err.hidden = true;
      if ($('plug-host-fallback')) $('plug-host-fallback').hidden = true;
      $('plug-nosandbox').hidden = true;
      $('plug-status').textContent = '';
      return;
    }
    err.hidden = !plug.error;
    errText.textContent = plug.error || '';
    const fallback = $('plug-host-fallback');
    const fallbackText = $('plug-host-fallback-text');
    if (fallback) {
      fallback.hidden = !plug.host_fallback;
      if (fallbackText)
        fallbackText.textContent = t('host_fallback', 'Plugin host helper is missing; scripts and post-process run in-process.');
    }
    const bare = plug.no_sandbox_count;
    $('plug-nosandbox').hidden = !bare;
    $('plug-nosandbox-text').textContent = bare === 1 ? t('no_sandbox_one', '1 plugin runs without the sandbox')
      : t('no_sandbox_many', '%s plugins run without the sandbox').replace('%s', String(bare));
    $('plug-nosandbox-review').textContent = state.plugReview ? t('show_all', 'Show all') : t('review', 'Review');
    $('plug-nosandbox-review').setAttribute('aria-pressed', state.plugReview ? 'true' : 'false');
    if (plug.loading && !plug.items.length) {
      emptyText.textContent = t('loading', 'Loading...');
      empty.hidden = false;
      $('plug-empty-install').hidden = true;
      $('plug-status').textContent = '';
      return;
    }
    const shown = sortBy(plug.items.filter((p) => (!state.plugReview || withoutSandbox(p)) && matches(
      [p.name, p.author, p.description, p.plugin_key].concat(p.types || []), state.search)),
      state.sort.plugins, (p) => p.name || p.plugin_key || '', () => 0);
    for (const p of shown) grid.appendChild(pluginCard(p));
    $('plug-status').textContent = plug.items.length ? plug.items.length + ' ' + t('plugins', 'Plugins') : '';
    empty.hidden = shown.length > 0;
    emptyText.textContent = plug.items.length ? t('no_match', 'Nothing matches your search.')
      : t('plugins_empty', 'Install a Python plugin from a .py or .whl file to manage it here.');
    $('plug-empty-install').hidden = plug.items.length > 0 || plug.loading;
  }

  // ---- Add vault ----
  function openAddVault() {
    closeMenu();
    const box = $('vault-builtins');
    box.textContent = '';
    for (const b of state.vlt ? state.vlt.builtins : []) {
      const c = el('button', 'choice');
      c.type = 'button';
      c.id = 'vault-builtin-' + b.id;
      const title = el('b', '', b.title || b.id);
      title.appendChild(el('em', 'tag', t('builtin', 'Built-in')));
      c.appendChild(title);
      c.appendChild(el('span', '', b.description || ''));
      c.addEventListener('click', () => { closeAddVault(); openVaultEditor(null, { template: b }); });
      box.appendChild(c);
    }
    $('vault-add').hidden = false;
    const first = $('vault-add').querySelector('.choices button');
    if (first) first.focus();
  }
  function closeAddVault() { $('vault-add').hidden = true; }

  // ---- vault editor ----
  // The page only edits the spec (no secret); credentials are set in native dialogs from the card.
  const vEditor = { id: '', spec: null, template: null };
  const AUTHS = {
    webdav: [['basic', 'auth_basic', 'User name and password'], ['bearer', 'auth_bearer', 'Token'], ['none', 'auth_none', 'None (public)']],
    azure_blob: [['sas', 'auth_sas', 'SAS link'], ['none', 'auth_none', 'None (public)']],
    s3: [['sigv4', 'auth_sigv4', 'Access key'], ['none', 'auth_none', 'None (public)']],
  };
  const ADDR_HINTS = { webdav: 'https://nas.example.com:5006/models/', azure_blob: 'https://account.blob.core.windows.net/models',
    s3: 'https://s3.eu-west-1.amazonaws.com' };

  function openVaultEditor(v, preset) {
    closeMenu();
    const tpl = preset && preset.template ? preset.template : (v && v.builtin && state.vlt ? state.vlt.builtins.find((b) => b.id === v.builtin) : null);
    vEditor.id = v ? v.id : '';
    vEditor.template = tpl || null;
    if (v) vEditor.spec = JSON.parse(JSON.stringify(v.spec));
    else if (tpl) vEditor.spec = Object.assign({ name: tpl.title || '', url: '', downloads_dir: '' }, JSON.parse(JSON.stringify(tpl.spec)));
    else {
      const kind = (preset && preset.kind) || 'webdav';
      vEditor.spec = { name: '', kind: kind, url: '', auth: AUTHS[kind][0][0], prefix: '', bucket: '', region: '', addressing: 'path',
        recursive: true, max_depth: 6, downloads_dir: '' };
    }
    $('vault-editor-error').hidden = true;
    $('vault-editor-title').textContent = v ? v.name : tpl ? (tpl.title || t('add_vault', 'Add vault')) : (preset && preset.title) || t('add_vault', 'Add vault');
    renderVaultEditor();
    $('vault-editor').hidden = false;
    const first = $('vault-editor-body').querySelector('input');
    if (first) first.focus();
  }
  function closeVaultEditor() { $('vault-editor').hidden = true; }

  function vaultEditorError(text) {
    const e = $('vault-editor-error');
    e.textContent = text;
    e.hidden = !text;
  }

  function renderVaultSlots() {
    const box = document.getElementById('vault-editor-slots');
    if (!box) return;
    box.textContent = '';
    const v = vaultOf(vEditor.id);
    if (!v) { box.appendChild(el('p', 'hint', t('vault_creds_after', 'Save the vault, then set its credentials on its card. They are kept in your system\'s credential store.'))); return; }
    if (!(v.slots || []).length) { box.appendChild(el('p', 'hint', t('none', 'None'))); return; }
    for (const s of v.slots) {
      const row = el('div', 'slot');
      row.appendChild(el('span', 'what', s.label + ': ' + (s.set ? (v.secure ? t('saved_secure', 'saved in your system\'s credential store') : t('saved_session', 'kept until EdgeSlicer closes')) : t('not_set', 'not set'))));
      const b = el('button', 'btn', s.set ? t('change', 'Change') : t('set', 'Set'));
      b.type = 'button';
      b.addEventListener('click', () => post('vault_secret', { id: v.id, slot: s.key }));
      row.appendChild(b);
      box.appendChild(row);
    }
  }

  function renderVaultEditor() {
    const body = $('vault-editor-body');
    body.textContent = '';
    const s = vEditor.spec;
    const kind = s.kind;
    if (vEditor.template && Array.isArray(vEditor.template.hints) && vEditor.template.hints.length) {
      const ul = el('ul', 'hints');
      for (const h of vEditor.template.hints) ul.appendChild(el('li', '', h));
      body.appendChild(ul);
    }
    const field = (grid, label, key, opts) => {
      opts = opts || {};
      const l = el('label', opts.check ? 'check' : 'field');
      if (opts.wide) l.classList.add('wide');
      let input;
      if (opts.options) {
        input = el('select');
        for (const [value, k, fallback] of opts.options) { const o = el('option', '', t(k, fallback)); o.value = value; input.appendChild(o); }
        input.value = s[key] || opts.options[0][0];
        input.addEventListener('change', () => { s[key] = input.value; if (opts.rerender) renderVaultEditor(); });
      } else if (opts.check) {
        input = el('input');
        input.type = 'checkbox';
        input.checked = s[key] !== false;
        input.addEventListener('change', () => { s[key] = input.checked; });
      } else {
        input = el('input');
        input.type = opts.number ? 'number' : 'text';
        if (opts.number) { input.min = '0'; input.max = '20'; }
        input.value = s[key] === undefined || s[key] === null ? '' : String(s[key]);
        if (opts.hint) input.placeholder = opts.hint;
        input.spellcheck = false;
        input.addEventListener('input', () => { s[key] = opts.number ? Number(input.value) : input.value.trim(); });
      }
      input.id = 'vault-field-' + key;
      if (opts.check) { l.appendChild(input); l.appendChild(el('span', '', label)); }
      else { l.appendChild(el('span', '', label)); l.appendChild(input); }
      grid.appendChild(l);
      return input;
    };
    const group = (title) => {
      const fs = el('fieldset', 'group');
      fs.appendChild(el('legend', '', title));
      const grid = el('div', 'form-grid');
      fs.appendChild(grid);
      body.appendChild(fs);
      return { fs: fs, grid: grid };
    };
    const g1 = group(t('vault_settings', 'Vault'));
    field(g1.grid, t('vault_name', 'Name'), 'name');
    const addrLabel = { webdav: t('addr_webdav', 'Folder address (https://, or http:// on your local network)'),
      azure_blob: t('addr_azure', 'Container address, without the SAS (?sv=...)'), s3: t('addr_s3', 'Endpoint') }[kind];
    field(g1.grid, addrLabel, 'url', { wide: true, hint: (vEditor.template && vEditor.template.url_hint) || ADDR_HINTS[kind] });
    if (kind === 's3') {
      field(g1.grid, t('bucket', 'Bucket'), 'bucket');
      field(g1.grid, t('region', 'Region (auto for Cloudflare R2)'), 'region', { hint: 'us-east-1' });
      field(g1.grid, t('addressing', 'Addressing'), 'addressing', { options: [['path', 'addressing_path', 'Path style (endpoint/bucket)'], ['virtual', 'addressing_virtual', 'Virtual host (bucket.endpoint)']] });
    }
    if (kind !== 'webdav') field(g1.grid, t('prefix', 'Only files under (prefix)'), 'prefix', { hint: 'models/' });
    field(g1.grid, t('include_subfolders', 'Include subfolders'), 'recursive', { check: true });
    field(g1.grid, t('max_depth', 'Folder levels'), 'max_depth', { number: true });

    const g2 = group(t('signin', 'Sign-in'));
    field(g2.grid, t('signin', 'Sign-in'), 'auth', { options: AUTHS[kind], rerender: true });
    const slots = el('div', 'slots');
    slots.id = 'vault-editor-slots';
    g2.fs.appendChild(slots);
    if (kind === 's3' && s.auth !== 'none') g2.fs.appendChild(el('p', 'hint', t('s3_key_hint', 'Use a key that can only read this bucket.')));

    const g3 = group(t('downloads_folder', 'Downloads folder'));
    const dir = field(g3.grid, t('downloads_folder', 'Downloads folder'), 'downloads_dir', { wide: true, hint: state.vlt ? state.vlt.downloadsDefault : '' });
    const row = el('div', 'choice-row');
    const browse = el('button', 'btn', t('browse', 'Browse...'));
    browse.type = 'button';
    browse.addEventListener('click', () => post('vault_pick_dir', { current: s.downloads_dir || '' }));
    row.appendChild(browse);
    const def = el('button', 'btn', t('use_default', 'Use the default'));
    def.type = 'button';
    def.addEventListener('click', () => { s.downloads_dir = ''; dir.value = ''; });
    row.appendChild(def);
    g3.fs.appendChild(row);
    g3.fs.appendChild(el('p', 'hint', t('default_is', 'Default:') + ' ' + (state.vlt ? state.vlt.downloadsDefault : '')));
    renderVaultSlots();
  }

  function saveVaultEditor() {
    vaultEditorError('');
    const spec = JSON.parse(JSON.stringify(vEditor.spec));
    if (vEditor.id) spec.id = vEditor.id; else delete spec.id;
    if (vEditor.template) spec.builtin = vEditor.template.id;
    post('vault_save', { spec: spec });
  }

  // ---- item detail ----
  let detailKey = '';
  function setDetailThumb(uri) {
    const box = $('ven-detail-thumb');
    box.textContent = '';
    if (uri) { const img = el('img'); img.alt = ''; img.src = uri; box.appendChild(img); } else box.appendChild(svg(ICON_CUBE_BIG));
  }
  function openDetail(i) {
    closeMenu();
    detailKey = i.key;
    const c = connectorOf(i.connector);
    setDetailThumb(state.venThumbs[i.key] || '');
    if (i.has_thumb && !state.venThumbs[i.key]) askVenThumb(i.key);
    $('ven-detail-name').textContent = i.name;
    $('ven-detail-sub').textContent = [i.designer ? t('by', 'by') + ' ' + i.designer : '', c && c.name, fmtDate(isoSeconds(i.updated))]
      .concat(i.tags || []).concat(i.license ? [t('license', 'License') + ': ' + i.license] : []).filter(Boolean).join(' · ');
    $('ven-detail-desc').textContent = i.description || '';
    const actions = $('ven-detail-actions');
    actions.textContent = '';
    for (const m of itemMenu(i)) {
      // The files table has a Download per file.
      if (m === '-' || (m.download && (i.subs || []).length)) continue;
      const b = el('button', 'btn', m.label);
      b.type = 'button';
      b.addEventListener('click', m.run);
      actions.appendChild(b);
    }
    const files = $('ven-detail-files');
    files.textContent = '';
    if ((i.subs || []).length) {
      const table = el('table', 'files');
      const head = el('tr');
      for (const h of [t('files_label', 'Files'), '', t('plates_label', 'Plates'), '', '', '', '']) head.appendChild(el('th', '', h));
      head.children[1].textContent = t('variant', 'Variant');
      head.children[3].textContent = t('print_time', 'Time');
      head.children[4].textContent = t('size', 'Size');
      const thead = el('thead'); thead.appendChild(head); table.appendChild(thead);
      const body = el('tbody');
      for (const s of i.subs) {
        const tr = el('tr');
        tr.appendChild(el('td', '', s.name || s.id));
        tr.appendChild(el('td', '', s.variant || ''));
        tr.appendChild(el('td', '', s.plates || ''));
        tr.appendChild(el('td', '', s.print_time_s ? fmtDuration(s.print_time_s) : s.print_time_text || ''));
        tr.appendChild(el('td', '', fmtSize(s.size)));
        const sw = el('td');
        const box = el('span', 'swatches');
        for (const col of (s.colours || []).slice(0, 12)) { const d = el('span', 'swatch'); d.style.background = col; d.title = col; box.appendChild(d); }
        sw.appendChild(box);
        tr.appendChild(sw);
        const act = el('td');
        if (s.can_download) {
          const b = el('button', 'btn', t('download', 'Download'));
          b.type = 'button';
          b.addEventListener('click', () => post('vendor_download', { key: i.key, sub: s.id }));
          act.appendChild(b);
          const bo = el('button', 'btn', t('download_open', 'Download & Open'));
          bo.type = 'button';
          bo.addEventListener('click', () => post('vendor_download', { key: i.key, sub: s.id, open: true }));
          act.appendChild(bo);
        }
        tr.appendChild(act);
        body.appendChild(tr);
      }
      table.appendChild(body);
      files.appendChild(table);
    }
    $('ven-detail').hidden = false;
  }
  function closeDetail() { $('ven-detail').hidden = true; detailKey = ''; }

  // ---- connector editor ----
  // One field per line of the template; `path` is where it lives in the connector's JSON.
  const EDITOR = [
    { group: 'Basics', fields: [
      { path: 'name', label: 'Name' },
      { path: 'vendor', label: 'Vendor tag', list: 'dl-vendor' },
      { path: 'license', label: 'Your license for its models (when a model gives none)', list: 'dl-license', hint: 'Commercial' },
      { path: 'base_url', label: 'API address', wide: true, hint: 'https://api.vendor.example/v1' },
    ] },
    { group: 'Sign-in', headers: true, fields: [
      { path: 'auth.type', label: 'Type', options: [['none', 'None'], ['bearer', 'Bearer token'], ['header', 'Key in a header'], ['query', 'Key in the address'], ['basic', 'User name and password']] },
      { path: 'auth.name', label: 'Header or parameter name', hint: 'X-API-Key' },
    ] },
    { group: 'Model list', fields: [
      { path: 'list.path', label: 'Path', hint: '/library' },
      { path: 'list.items', label: 'Items in the answer at', hint: 'models' },
      { path: 'list.query', label: 'Fixed parameters (name=value per line)', query: true, wide: true },
    ] },
    { group: 'Pages', fields: [
      { path: 'list.paging.type', label: 'Paging', options: [['none', 'One page'], ['page', 'Page number'], ['offset', 'Offset'], ['cursor', 'Cursor token'], ['next', 'Next-page link']] },
      { path: 'list.paging.param', label: 'Page, offset or cursor parameter' },
      { path: 'list.paging.start', label: 'First page', number: true },
      { path: 'list.paging.size_param', label: 'Page size parameter', hint: 'limit' },
      { path: 'list.paging.size', label: 'Page size', number: true },
      { path: 'list.paging.has_more', label: '"More pages" flag at', hint: 'has_next' },
      { path: 'list.paging.total', label: 'Total count at', hint: 'total' },
      { path: 'list.paging.cursor', label: 'Next cursor or link at' },
      { path: 'list.since.param', label: 'Only changes since: parameter', hint: 'updated_since' },
      { path: 'list.since.field', label: 'Compared with item field', hint: 'files_updated_at' },
    ] },
    { group: 'Item fields', fields: [
      { path: 'fields.id', label: 'Id' }, { path: 'fields.name', label: 'Name' },
      { path: 'fields.thumbnail', label: 'Thumbnail URL' },
      { path: 'fields.page_url', label: 'Page URL (field, or template like https://site/m/{slug})' },
      { path: 'fields.designer', label: 'Designer (field, or =text for a fixed value)' }, { path: 'fields.license', label: 'License (field, or =text for a fixed value)' },
      { path: 'fields.tags', label: 'Tags or category (field, or =a, b for fixed tags)' },
      { path: 'fields.updated', label: 'Updated' }, { path: 'fields.description', label: 'Description (field, or =text for a fixed value)' },
    ] },
    { group: 'Files of an item (optional)', fields: [
      { path: 'files.path', label: 'Files at', hint: 'print_profiles' },
      { path: 'files.fields.id', label: 'Id' }, { path: 'files.fields.name', label: 'Name' },
      { path: 'files.fields.variant', label: 'Variant' }, { path: 'files.fields.size', label: 'Size (bytes)' },
      { path: 'files.fields.plates', label: 'Plates' }, { path: 'files.fields.print_time', label: 'Print time (s)' },
      { path: 'files.fields.colours', label: 'Colours list' }, { path: 'files.fields.colour', label: 'Colour in each', hint: 'hex' },
    ] },
    { group: 'Download (optional)', fields: [
      { path: 'download.method', label: 'Method', options: [['GET', 'GET'], ['POST', 'POST (empty body)']] },
      { path: 'download.path', label: 'Endpoint path', hint: '/models/{id}/download?profile={sub.id}', wide: true },
      { path: 'download.url_field', label: 'File link in its answer at (blank: the answer is the file itself)', hint: 'download_url' },
      { path: 'download.direct_field', label: 'Or: direct link field of a file' },
      { path: 'download.limited', label: 'Downloads count against a limit (ask first)', check: true },
    ] },
    { group: 'CSV export (optional)', fields: [
      { path: 'csv.rows', label: 'Rows', optional: true, options: [['', 'Not set (per model)'], ['model', 'One row per model'], ['file', 'One row per file']] },
      { path: 'csv.max_records', label: 'Max records per file (blank = one file)', number: true, optional: true, hint: '200' },
    ] },
    { group: 'Quota headers (optional)', fields: [
      { path: 'quota.used', label: 'Used', hint: 'X-Api-Calls-Used' },
      { path: 'quota.limit', label: 'Limit', hint: 'X-Api-Calls-Limit' },
      { path: 'quota.resets', label: 'Resets', hint: 'X-Api-Period-Resets' },
    ] },
  ];
  const NEW_SPEC = {
    name: '', vendor: '', license: '', base_url: 'https://', auth: { type: 'bearer', name: '' }, headers: [],
    list: { path: '/', items: '', query: {}, paging: { type: 'page', param: 'page', start: 1, size_param: 'limit', size: 100, has_more: '', total: '', cursor: '' },
      since: { param: '', field: '' } },
    fields: { id: 'id', name: 'name', thumbnail: 'thumbnail', page_url: '', designer: '', license: '', tags: '', updated: '', description: '' },
    files: { path: '', fields: {} }, download: { path: '', method: 'GET', url_field: '', direct_field: '', limited: false },
    quota: { used: '', limit: '', resets: '' },
  };
  const editor = { id: '', spec: null, json: false };

  function getPath(o, path) { return path.split('.').reduce((a, k) => (a && typeof a === 'object' ? a[k] : undefined), o); }
  function setPath(o, path, v) {
    const ks = path.split('.');
    let cur = o;
    for (const k of ks.slice(0, -1)) { if (!cur[k] || typeof cur[k] !== 'object') cur[k] = {}; cur = cur[k]; }
    cur[ks[ks.length - 1]] = v;
  }

  // Remove an optional key (and its object once empty), so a cleared box leaves the template as it was.
  function clearPath(o, path) {
    const ks = path.split('.');
    const parents = [o];
    for (const k of ks.slice(0, -1)) { const next = parents[parents.length - 1][k]; if (!next || typeof next !== 'object') return; parents.push(next); }
    delete parents[parents.length - 1][ks[ks.length - 1]];
    for (let n = parents.length - 1; n > 0; --n) { if (Object.keys(parents[n]).length) break; delete parents[n - 1][ks[n - 1]]; }
  }

  function openEditor(c) {
    closeMenu();
    editor.id = c ? c.id : '';
    fillLicenses();
    editor.spec = JSON.parse(JSON.stringify(c ? c.spec : NEW_SPEC));
    editor.json = false;
    $('ven-editor-error').hidden = true;
    $('ven-editor-title').textContent = c ? c.name : t('add_connector', 'Add connector');
    renderEditor();
    $('ven-editor').hidden = false;
  }
  function closeEditor() { $('ven-editor').hidden = true; }
  function editorDone() { if (!$('ven-editor').hidden) closeEditor(); }
  function editorError(text) {
    const e = $('ven-editor-error');
    e.textContent = text;
    e.hidden = !text;
    if (text) e.scrollIntoView({ block: 'nearest' });
  }

  function renderEditorSlots() {
    const box = document.getElementById('ven-editor-slots');
    if (!box) return;
    box.textContent = '';
    const c = connectorOf(editor.id);
    if (!c) { box.appendChild(el('p', 'hint', 'Save the connector first, then set its credentials here or on its card.')); return; }
    if (!(c.slots || []).length) { box.appendChild(el('p', 'hint', t('none', 'None'))); return; }
    for (const s of c.slots) {
      const row = el('div', 'slot');
      row.appendChild(el('span', 'what', s.label + ': ' + (s.set ? (c.secure ? t('saved_secure', 'saved in your system\'s credential store') : t('saved_session', 'kept until EdgeSlicer closes')) : t('not_set', 'not set'))));
      const b = el('button', 'btn', s.set ? t('change', 'Change') : t('set', 'Set'));
      b.type = 'button';
      b.addEventListener('click', () => post('vendor_secret', { id: c.id, slot: s.key }));
      row.appendChild(b);
      box.appendChild(row);
    }
  }

  function renderHeaders(box) {
    box.textContent = '';
    const list = Array.isArray(editor.spec.headers) ? editor.spec.headers : (editor.spec.headers = []);
    list.forEach((h, n) => {
      const row = el('div', 'hdr-row');
      const name = el('label'); name.appendChild(el('span', '', 'Header'));
      const ni = el('input'); ni.type = 'text'; ni.value = h.name || ''; ni.addEventListener('input', () => { h.name = ni.value.trim(); });
      name.appendChild(ni); row.appendChild(name);
      const val = el('label'); val.appendChild(el('span', '', 'Value'));
      const vi = el('input'); vi.type = 'text'; vi.value = h.secret ? '' : h.value || ''; vi.disabled = !!h.secret;
      vi.placeholder = h.secret ? 'set on the connector card' : '';
      vi.addEventListener('input', () => { h.value = vi.value; });
      val.appendChild(vi); row.appendChild(val);
      const sec = el('label', 'check'); const cb = el('input'); cb.type = 'checkbox'; cb.checked = !!h.secret;
      cb.addEventListener('change', () => { h.secret = cb.checked; if (h.secret) delete h.value; renderHeaders(box); });
      sec.appendChild(cb); sec.appendChild(el('span', '', 'Secret')); row.appendChild(sec);
      const rm = el('button', 'btn', t('remove', 'Remove')); rm.type = 'button';
      rm.addEventListener('click', () => { list.splice(n, 1); renderHeaders(box); });
      row.appendChild(rm);
      box.appendChild(row);
    });
    const add = el('button', 'btn', '+ Header'); add.type = 'button';
    add.addEventListener('click', () => { list.push({ name: '', value: '' }); renderHeaders(box); });
    box.appendChild(add);
  }

  function renderEditor() {
    const body = $('ven-editor-body'), text = $('ven-editor-json');
    body.hidden = editor.json;
    text.hidden = !editor.json;
    $('ven-editor-mode').textContent = editor.json ? t('edit_form', 'Edit as form') : t('edit_json', 'Edit as JSON');
    if (editor.json) { text.value = JSON.stringify(editor.spec, null, 2); return; }
    body.textContent = '';
    const creds = el('fieldset', 'group');
    creds.appendChild(el('legend', '', t('credentials', 'Credentials')));
    const slots = el('div', 'slots'); slots.id = 'ven-editor-slots';
    creds.appendChild(slots);
    for (const g of EDITOR) {
      const fs = el('fieldset', 'group');
      fs.appendChild(el('legend', '', g.group));
      const grid = el('div', 'form-grid');
      for (const f of g.fields) {
        const l = el('label', f.check ? 'check' : 'field');
        if (f.wide) l.classList.add('wide');
        let input;
        const v = getPath(editor.spec, f.path);
        if (f.options) {
          input = el('select');
          for (const [value, label] of f.options) { const op = el('option', '', label); op.value = value; input.appendChild(op); }
          input.value = v || f.options[0][0];
          input.addEventListener('change', () => {
            if (f.optional && input.value === '') clearPath(editor.spec, f.path); else setPath(editor.spec, f.path, input.value);
          });
        } else if (f.check) {
          input = el('input'); input.type = 'checkbox'; input.checked = !!v;
          input.addEventListener('change', () => setPath(editor.spec, f.path, input.checked));
        } else if (f.query) {
          input = el('textarea');
          input.spellcheck = false;
          input.value = Object.entries(v || {}).map(([k, x]) => k + '=' + x).join('\n');
          input.addEventListener('input', () => {
            const q = {};
            for (const line of input.value.split('\n')) { const at = line.indexOf('='); if (at > 0) q[line.slice(0, at).trim()] = line.slice(at + 1).trim(); }
            setPath(editor.spec, f.path, q);
          });
        } else {
          input = el('input');
          input.type = f.number ? 'number' : 'text';
          input.value = v === undefined || v === null ? '' : String(v);
          if (f.hint) input.placeholder = f.hint;
          if (f.list) input.setAttribute('list', f.list);
          input.spellcheck = false;
          input.addEventListener('input', () => {
            if (f.optional && input.value.trim() === '') { clearPath(editor.spec, f.path); return; }
            setPath(editor.spec, f.path, f.number ? Number(input.value) : input.value.trim());
          });
        }
        if (f.check) { l.appendChild(input); l.appendChild(el('span', '', f.label)); }
        else { l.appendChild(el('span', '', f.label)); l.appendChild(input); }
        grid.appendChild(l);
      }
      fs.appendChild(grid);
      if (g.headers) {
        fs.appendChild(el('p', 'hint', 'Extra headers. Mark a header secret to keep its value in the credential store.'));
        const hb = el('div');
        renderHeaders(hb);
        fs.appendChild(hb);
      }
      body.appendChild(fs);
      if (g.group === 'Basics') body.appendChild(creds);
    }
    renderEditorSlots();
  }

  function readEditorJson() {
    try { editor.spec = JSON.parse($('ven-editor-json').value); return true; }
    catch (e) { editorError('JSON: ' + e.message); return false; }
  }
  function toggleEditorMode() {
    if (editor.json && !readEditorJson()) return;
    editorError('');
    editor.json = !editor.json;
    renderEditor();
  }
  function saveEditor() {
    if (editor.json && !readEditorJson()) return;
    editorError('');
    const spec = JSON.parse(JSON.stringify(editor.spec));
    if (editor.id) spec.id = editor.id; else delete spec.id;
    post('vendor_save', { spec: spec });
  }

  // ---- Library folders ----
  function openFolders() {
    closeMenu();
    renderFolders();
    $('folders').hidden = false;
    $('folders-done').focus();
  }
  function closeFolders() {
    // An edit still in a field is saved on its change event, which blur fires first.
    if (document.activeElement && $('folders').contains(document.activeElement)) document.activeElement.blur();
    $('folders').hidden = true;
  }

  function fillDatalist(id, values) {
    const dl = $(id);
    dl.textContent = '';
    for (const v of [...new Set(values.filter(Boolean))].sort()) {
      const o = el('option');
      o.value = v;
      dl.appendChild(o);
    }
  }

  // Licence names to pick from: the common kinds, then any already in use.
  function fillLicenses() {
    const used = (state.lib ? state.lib.folders.map((f) => f.license).concat(state.lib.items.map((i) => i.license)) : [])
      .concat(state.ven ? state.ven.connectors.map((c) => c.spec && c.spec.license) : []);
    fillDatalist('dl-license', [t('license_commercial', 'Commercial'), t('license_personal', 'Personal use only'),
      'CC BY', 'CC BY-SA', 'CC BY-NC', 'CC BY-NC-SA', 'CC0'].concat(used));
  }

  function renderFolders() {
    const list = $('folder-list');
    // Re-rendering under a field being typed in would lose the text: wait for its change event.
    if (list.contains(document.activeElement) && document.activeElement.tagName === 'INPUT' && document.activeElement.type === 'text') return;
    list.textContent = '';
    const folders = state.lib ? state.lib.folders : [];
    fillDatalist('dl-category', folders.map((f) => f.category));
    fillDatalist('dl-vendor', folders.map((f) => f.vendor).concat(state.ven ? state.ven.connectors.map((c) => c.vendor) : []));
    fillLicenses();
    if (!folders.length) list.appendChild(el('p', 'hint', t('library_no_folders', 'Add the folders where you keep your models to browse them here.')));
    for (const f of folders) {
      const row = el('div', 'folder');
      const p = el('div', 'path', f.path);
      p.title = f.path;
      row.appendChild(p);
      const st = el('div', 'state' + (f.scanned && !f.online ? ' off' : ''),
        !f.scanned ? t('not_scanned', 'Not scanned yet')
          : !f.online ? t('offline', 'Not reachable, showing the files from the last scan')
            : f.files + ' ' + t('files', 'files'));
      st.title = st.textContent;
      row.appendChild(st);
      const field = (key, label, listId) => {
        const l = el('label', 'field');
        l.appendChild(el('span', '', label));
        const i = el('input');
        i.type = 'text';
        i.maxLength = 80;
        i.value = f[key] || '';
        i.setAttribute('list', listId);
        i.addEventListener('change', () => {
          const v = i.value.trim();
          if (v === (f[key] || '')) return;
          f[key] = v;
          post('library_update_folder', { path: f.path, [key]: v });
        });
        i.addEventListener('keydown', (e) => { if (e.key === 'Enter') i.blur(); });
        l.appendChild(i);
        return l;
      };
      row.appendChild(field('category', t('category', 'Category'), 'dl-category'));
      row.appendChild(field('vendor', t('vendor', 'Vendor'), 'dl-vendor'));
      row.appendChild(field('license', t('license', 'License'), 'dl-license'));
      const end = el('div', 'row-end');
      const chk = el('label', 'check');
      const cb = el('input');
      cb.type = 'checkbox';
      cb.checked = f.recursive !== false;
      cb.addEventListener('change', () => post('library_update_folder', { path: f.path, recursive: cb.checked }));
      chk.appendChild(cb);
      chk.appendChild(el('span', '', t('include_subfolders', 'Include subfolders')));
      end.appendChild(chk);
      const rm = el('button', 'btn danger', t('remove', 'Remove'));
      rm.type = 'button';
      rm.addEventListener('click', () => post('library_remove_folder', { path: f.path }));
      end.appendChild(rm);
      row.appendChild(end);
      list.appendChild(row);
    }
  }

  window.HomeApp = {
    receive: function (msg) {
      if (!msg || typeof msg !== 'object') return;
      switch (msg.type) {
        case 'init':
          state.strings = msg.strings || {};
          applyTheme(msg.theme);
          applyStrings();
          $('rail-models').hidden = msg.models !== true;
          state.pluginsEnabled = msg.plugins === true;
          $('rail-plugins').hidden = !state.pluginsEnabled;
          showSection(msg.section || state.section, false);
          break;
        case 'models':
          $('rail-models').hidden = msg.enabled !== true;
          break;
        case 'recent':
          state.recent = Array.isArray(msg.items) ? msg.items : [];
          if (state.section === 'recent') { renderRecent(); stopSpin(); }
          break;
        case 'history':
          state.history = Array.isArray(msg.items) ? msg.items : [];
          state.historyEnabled = msg.enabled !== false;
          // A thumbnail that failed to arrive may be asked for again on the next listing.
          state.asked = new Set(Object.keys(state.thumbs));
          if (state.section === 'history') { renderHistory(); stopSpin(); }
          break;
        case 'thumbs':
          applyThumbs(msg.images || {}, state.thumbs, 'history-grid');
          break;
        case 'library':
          receiveLibrary(msg);
          break;
        case 'library_progress':
          if (state.lib) {
            state.lib.scanning = !!msg.scanning;
            state.libSeen = Number(msg.files) || 0;
            if (state.section === 'library') renderLibraryStatus();
          }
          break;
        case 'library_thumbs':
          applyThumbs(msg.images || {}, state.libThumbs, 'library-grid');
          if (libDetailId && state.libThumbs[libDetailId] && !libDetailCover) {
            libDetailCover = state.libThumbs[libDetailId];
            if (!$('lib-detail-plates').querySelector('.plate.active')) setLibDetailThumb(libDetailCover);
          }
          break;
        case 'library_plates':
          receiveLibPlates(msg);
          break;
        case 'vendors':
          receiveVendors(msg);
          break;
        case 'vendor_thumbs':
          applyVendorThumbs(msg.images || {});
          break;
        case 'show_section':
          if (msg.section) showSection(String(msg.section), true);
          break;
        case 'vendor_notice':
          toast(String(msg.text || ''), !!msg.error);
          break;
        case 'vendor_saved':
          editorDone();
          break;
        case 'vaults':
          receiveVaults(msg);
          break;
        case 'vault_notice':
          toast(String(msg.text || ''), !!msg.error);
          break;
        case 'vault_saved':
          closeVaultEditor();
          break;
        case 'vault_invalid':
          vaultEditorError(String(msg.error || ''));
          break;
        case 'vault_dir':
          if (!$('vault-editor').hidden && vEditor.spec) {
            vEditor.spec.downloads_dir = String(msg.path || '');
            const d = document.getElementById('vault-field-downloads_dir');
            if (d) d.value = vEditor.spec.downloads_dir;
          }
          break;
        case 'vendor_invalid':
          editorError(String(msg.error || ''));
          break;
        case 'plugins':
          receivePlugins(msg);
          break;
        case 'plugin_notice':
          toast(String(msg.text || ''), !!msg.error);
          break;
      }
    },
  };

  // ---- wiring ----
  if (/dark/i.test(navigator.userAgent)) document.documentElement.classList.add('dark');
  for (const b of document.querySelectorAll('.rail-item[data-section]'))
    b.addEventListener('click', () => showSection(b.dataset.section, true));
  // Models is not a section of this page: the slicer swaps in its own browser panel.
  $('rail-models').addEventListener('click', () => post('models_open'));
  let searchTimer = 0;
  $('search').addEventListener('input', () => {
    clearTimeout(searchTimer);
    searchTimer = setTimeout(() => { state.search = $('search').value.trim(); render(); }, 120);
  });
  $('sort').addEventListener('change', () => { state.sort[state.section] = $('sort').value; render(); });
  $('refresh').addEventListener('click', () => {
    // Vendors' lists are metered: Refresh only redraws them; each connector has its own Fetch Changes.
    if (state.section === 'vendors') { post('vendor_state'); return; }
    if (state.section === 'vaults') { post('vault_state'); post('library_scan'); return; }
    if (state.section === 'plugins') { post('plugin_state'); return; }
    $('refresh').classList.add('spin'); post('home_refresh'); setTimeout(stopSpin, 3000);
  });
  $('new-project').addEventListener('click', () => post('project_new'));
  $('open-project').addEventListener('click', () => post('project_open'));
  $('history-settings').addEventListener('click', () => post('history_settings'));
  $('lib-manage').addEventListener('click', openFolders);
  $('ven-add').addEventListener('click', () => openEditor(null));
  $('ven-import').addEventListener('click', (e) => {
    e.stopPropagation();
    const btn = $('ven-import');
    if (menuFor === btn) { closeMenu(); return; }
    openMenu(btn, [
      { label: t('import_file', 'From file...'), run: () => post('vendor_import', { source: 'file' }) },
      { label: t('import_link', 'From link...'), run: () => post('vendor_import', { source: 'link' }) },
      { label: t('import_paste', 'Paste JSON...'), run: () => post('vendor_import', { source: 'paste' }) },
    ]);
  });
  $('vault-add-btn').addEventListener('click', openAddVault);
  $('plug-install').addEventListener('click', () => post('plugin_install'));
  $('plug-empty-install').addEventListener('click', () => post('plugin_install'));
  $('plug-catalog').addEventListener('click', () => post('plugin_catalog'));
  $('plug-nosandbox-review').addEventListener('click', () => { state.plugReview = !state.plugReview; renderPlugins(); });
  $('vault-empty-add').addEventListener('click', openAddVault);
  $('vault-add-folder').addEventListener('click', () => { closeAddVault(); post('library_add_folder'); });
  $('vault-add-webdav').addEventListener('click', () => { closeAddVault(); openVaultEditor(null, { kind: 'webdav', title: $('vault-add-webdav').querySelector('b').textContent }); });
  $('vault-add-azure').addEventListener('click', () => { closeAddVault(); openVaultEditor(null, { kind: 'azure_blob', title: $('vault-add-azure').querySelector('b').textContent }); });
  $('vault-add-s3').addEventListener('click', () => { closeAddVault(); openVaultEditor(null, { kind: 's3', title: $('vault-add-s3').querySelector('b').textContent }); });
  $('vault-editor-cancel').addEventListener('click', closeVaultEditor);
  $('vault-editor-save').addEventListener('click', saveVaultEditor);
  $('vault-add-cancel').addEventListener('click', closeAddVault);
  $('vault-add').addEventListener('click', (e) => { if (e.target === $('vault-add')) closeAddVault(); });
  $('ven-csv').addEventListener('click', () => post('vendor_csv', { keys: state.venShown.map((i) => i.key), max: csvOpts.max, rows: csvOpts.rows }));
  $('ven-csv-gear').addEventListener('click', openExportOpts);
  $('ven-export-opts-ok').addEventListener('click', commitExportOpts);
  $('ven-export-opts-cancel').addEventListener('click', closeExportOpts);
  $('ven-export-opts').addEventListener('click', (e) => { if (e.target === $('ven-export-opts')) closeExportOpts(); });
  document.addEventListener('keydown', exportOptsKey, true);
  $('ven-detail-close').addEventListener('click', closeDetail);
  $('ven-detail').addEventListener('click', (e) => { if (e.target === $('ven-detail')) closeDetail(); });
  $('ven-editor-cancel').addEventListener('click', closeEditor);
  $('ven-editor-save').addEventListener('click', saveEditor);
  $('ven-editor-mode').addEventListener('click', toggleEditorMode);
  document.addEventListener('keydown', (e) => {
    if (e.key !== 'Escape') return;
    if (!$('vault-add').hidden) closeAddVault();
    else if (!$('vault-editor').hidden) closeVaultEditor();
    else if (!$('ven-editor').hidden) closeEditor();
    else if (!$('ven-detail').hidden) closeDetail();
    else if (!$('lib-detail').hidden) closeLibDetail();
  });
  $('lib-detail-close').addEventListener('click', closeLibDetail);
  $('lib-detail').addEventListener('click', (e) => { if (e.target === $('lib-detail')) closeLibDetail(); });
  $('lib-empty-add').addEventListener('click', () => post('library_add_folder'));
  $('folder-add').addEventListener('click', () => post('library_add_folder'));
  $('folders-done').addEventListener('click', closeFolders);
  $('folders').addEventListener('click', (e) => { if (e.target === $('folders')) closeFolders(); });
  document.addEventListener('keydown', (e) => { if (e.key === 'Escape' && !$('folders').hidden) closeFolders(); });

  applyStrings();
  showSection('recent', false);
  post('home_ready');
})();
