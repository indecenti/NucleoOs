/* SPDX-License-Identifier: AGPL-3.0-or-later */
// NucleoOS desktop shell controller. Loads apps + status from the device and
// renders the desktop, taskbar and Start menu. Heavy lifting stays in the browser.
import * as WM from './wm.js';
import * as FsIndex from './fsindex.js';
import { resolveShortcut, resolveEscape } from './shortcuts.js';
import { createBusyController } from './busy.js';
// Every OS language: the language gate before the i18n engine is up (nucleo-langs.js is the one table).
import { CODES as SHELL_LANGS } from './nucleo-langs.js';
import I18N from './nucleo-i18n.js';                  // centralized OS-wide internationalization
import { makeFetchJSON, makeLoadState } from './boot-fetch.js';   // resilient boot fetch + typed user-state load (shell-boot-fetch.test)
import { rankApps, rankActions, looksLikeNL, clipAnswer } from './search-rank.js';   // pure search ranking (host-tested)
import { createBroker, sanitizeApp, brokerEvent, themeInfo, launchable, registryTrust } from './appbroker.js';
import { createFileDialog, OPEN_MAX_BYTES } from './filedialog.js';
import fs from './nucleo-fs.js';                     // the one way to the device's disk (docs/files.md)
import { createOpenWith } from './open-with.js';     // which app opens a file, and the "Open with" sheet
import Caps from './nucleo-caps.js';                               // what this device can do (contract/api.yaml)        // capability broker for sandboxed (agent-written) apps
import { initSystemUI } from './system-ui.js';        // night light, lock screen, shortcuts sheet, widgets
import { CATEGORIES, CATEGORY_IDS, categoryOf, categoryKey } from './app-categories.js';   // one category vocabulary
import Host from './nucleo-host.js';                  // a hosting server's session: real lock, sign out
import MyApps, { isMyApp } from './nucleo-myapps.js';  // the person's own apps (written on request, in their folder)

// Shell-namespaced translator: t(key, vars) → active-language string, falling back to core then key.
// The catalog is loaded by I18N.init('shell') at boot; before that, calls return the key (harmless,
// since the only t() callers below run after boot).
const t = I18N.scope('shell');

// App display names. /api/apps carries ONE `name` per app — the manifest's, a historical mix of
// Italian and English ("Giochi", "Calculator") — so an English or German shell titled windows
// "Giochi" and "Contatti". The shell catalog localises them with one key per app, `app_<id>`, in all
// five languages (the same words as the native launcher's APP_NAME_TR). An app without a key keeps
// its manifest name: proper nouns (ANIMA, SSH, Paint) and anything the agent installs.
function appName(a) {
  if (!a) return '';
  if (a.local && a.names && a.names[I18N.lang]) return a.names[I18N.lang];   // the person's own app: its name in each language
  const k = 'app_' + a.id;
  const v = t(k);
  return v && v !== k ? v : (a.name || a.id);
}
// Every name an app has in ANY OS language, so search finds "Rechner" with the UI in Italian (the
// native Spotlight matches all five too). Only the base + active catalogs are loaded at boot; the
// others are fetched once, on the first search — precached by the service worker, so the device
// never sees them.
const appAliases = new Map();   // app id -> [manifest name, name per language…]
let appAliasesLoad = null;
function loadAppAliases() {
  if (appAliasesLoad) return appAliasesLoad;
  appAliasesLoad = Promise.all(I18N.LANGS.map((l) => I18N.catalog('shell', l.code))).then((cats) => {
    for (const cat of cats) for (const [k, v] of Object.entries(cat || {})) {
      if (!k.startsWith('app_') || typeof v !== 'string' || !v) continue;
      const id = k.slice(4);
      const list = appAliases.get(id) || [];
      if (!list.includes(v)) list.push(v);
      appAliases.set(id, list);
    }
    if (searchActive()) refreshSearchView();
  }).catch(() => { appAliasesLoad = null; });   // transient failure: retry on the next search
  return appAliasesLoad;
}
const appSearchNames = (a) => [a.name, ...(appAliases.get(a.id) || [])];
WM.setLabeler(appName);         // window title bars + iframe titles use the same localised name
WM.setTranslator((k) => t(k));  // ...and the window chrome (Minimize/Maximize/Restore/Close tooltips)
I18N.setSenderGuard((e) => trustedSender(e));   // set-language obeys the same trust boundary as the OS router
// A window opened while its app's provenance is still undecided: if the reads are waiting out a backoff
// (they failed), try again now rather than leave the user on a placeholder for up to a minute.
WM.setOnTrustHold(() => { if (trustRetryTimer) retryTrustNow(); });
// A store app whose frame loads its files from the network (/api/apps gives `verify`: the cloud's store
// proxy) opens only if those files are still the package signed at install, which the device keeps as
// <paths.apps>/<id>/.package.sig. Checked before every load; the checker is fetched only when needed.
WM.setVerifier(async (app) => {
  const dir = ((await Caps.info()).paths || {}).apps;
  if (!dir) return 'failed';
  const sigText = await fs.readText(dir + '/' + app.id + '/.package.sig').catch(() => null);
  if (sigText == null) return 'failed';
  const { verifyServed } = await import('./store-client.js');
  try { await verifyServed({ sigText, base: app.verify }); return true; }
  catch (e) { return e && e.code === 'network' ? 'offline' : 'failed'; }
});

// The OS-wide AI copilot is loaded lazily in initOS(); held here so OS-level handlers
// (Escape, the unified search row) can talk to it. null until copilot.js initialises.
let Copilot = null;

// The system Notification Center (the single web surface for all notifications). Loaded lazily
// in initOS(); the WebSocket handler routes notify.post / calendar.reminder into it. See notify.js.
let Notify = null;
let UpdateCtl = null;                 // the update-check controller (runNow / refresh / skip)
let upState = { available: false, tag: '', level: 'info', notes: '', url: '' };
// Proactive ANIMA (ambient.js): the FIRST producer on the dormant src:'anima' channel. Loaded
// lazily after notify.js so its emits always find the backbone. Rules are pure and host-tested.
let Ambient = null;

// System-UI extras (night light, lock screen, shortcuts sheet, widgets) — initialized in initOS().
let SysUI = null;

// An app without a usable icon shows its initial: every shipped app has an SVG in /icons.json.
const glyph = (a) => {
  const fb = a.name ? escapeHtml(a.name[0].toUpperCase()) : '▦';
  if (a.icon) {
    let src = a.icon;
    if (!src.startsWith('data:') && !src.startsWith('http:') && !src.startsWith('https:')) {
      if (!src.startsWith('/')) {
        let appPath = a.path || a.web_route || `/apps/${a.id}`;
        if (appPath.endsWith('/')) appPath = appPath.slice(0, -1);
        src = appPath + '/' + src;
      }
      if (src.startsWith('/data/') || src.startsWith('/system/')) src = fs.url(src);
    }
    // A missing/404 icon file (e.g. an app whose icon.svg wasn't deployed) must NOT leave a broken
    // image: the initial takes its place.
    const safeFb = fb.replace(/['"\\<>&]/g, '');
    // Emitted WITHOUT src: the NucleoIcon pool (below) sets data-src -> src at most a few at a time and
    // only once the icon nears the viewport. This is the throttle that ACTUALLY runs on the real device
    // link (plain http LAN IP), where the service-worker gate is inert — so the ~26 file icons never hit
    // the single-task PSRAM-less httpd as one 26-wide GET burst at first paint. alt="" = no broken-image
    // flash before hydration; data-fb carries the initial the pool swaps in on a 404.
    return `<img data-src="${escapeHtml(src)}" data-app="${escapeHtml(a.id)}" data-fb="${safeFb}" alt="" width="16" height="16" decoding="async" style="width:1em; height:1em; vertical-align:middle; pointer-events:none; filter: drop-shadow(0 2px 4px rgba(0,0,0,0.15));">`;
  }
  return fb;
};

// One-fetch icon bundle — the cure for the cold-paint icon trickle. ~32 per-icon GETs against the
// single-task, 4-socket, PSRAM-less httpd each pay RTT + SD fopen + chunked stream, and the pool
// below rightly caps them at 3 concurrent to protect the server — so a cold desktop took many
// seconds to fill in. tools/build.py packs the icons of every app it ships into /icons.json
// (~4 KB gz): ONE request replaces the burst, and localStorage keeps the previous bundle so repeat
// boots paint every icon instantly with ZERO network (stale-while-revalidate: the fresh bundle is
// fetched in the background and wins from the next hydration on). Apps missing from the bundle
// (raster icons, icons living on the card under /data) still take the per-icon pool path.
const IconBundle = (() => {
  const LS_KEY = 'nucleo.icons.v1';
  let map = null;
  const adopt = (txt) => { const j = JSON.parse(txt); delete j._v; map = j; };
  try { const t = localStorage.getItem(LS_KEY); if (t) adopt(t); } catch (e) {}
  const refresh = fetch('/icons.json', { cache: 'no-store' })
    .then((r) => { if (!r.ok) throw 0; return r.text(); })
    .then((txt) => { adopt(txt); try { localStorage.setItem(LS_KEY, txt); } catch (e) {} })
    .catch(() => {});                       // offline/404 -> localStorage copy or the pool fallback
  // "ready" = a decision exists: a cached bundle is usable NOW; otherwise wait for the one fetch.
  const ready = map ? Promise.resolve() : refresh;
  return { ready, get: (id) => (map && map[id]) || null };
})();

// Cold-load icon throttle — the one client-side governor that runs over a plain http LAN IP (a service
// worker needs a secure context, so the SW MAX_INFLIGHT gate never registers on http://<device>/). File
// app icons are emitted as <img data-src> (see glyph); this pool assigns src to at most ICON_MAX at a
// time, and only once an icon scrolls near view, so the desktop's first paint can't flood the device's
// 4-socket single-task server. Repeat loads come from the browser HTTP cache (webfs serves image/* with
// max-age=604800), so this only ever runs on the first cold paint. A MutationObserver hydrates icons at
// EVERY inject site (desktop, Start menu, taskbar, recents) — callers just emit the markup.
const NucleoIcon = (() => {
  const ICON_MAX = 3;                       // <= device max_open_sockets(4): leave one socket for API/ws
  let active = 0;
  const q = [];
  const pump = () => {
    while (active < ICON_MAX && q.length) {
      const img = q.shift();
      if (!img.isConnected || img.__st !== 'q') continue;
      img.__st = 'l'; active++;
      img.addEventListener('load', () => { if (img.__st === 'l') { active--; img.__st = 'd'; pump(); } }, { once: true });
      img.addEventListener('error', () => {
        if (img.__st === 'l') { active--; img.__st = 'd'; }
        img.replaceWith(document.createTextNode(img.getAttribute('data-fb') || '▦'));   // 404 -> emoji, in place
        pump();
      }, { once: true });
      img.src = img.dataset.src;             // triggers the fetch (from HTTP cache on a repeat load)
    }
  };
  // Bundle first, network pool as the fallback: an icon whose SVG rode in on /icons.json becomes a
  // data: URI on the spot — no socket, no queue slot, no trickle. Only icons the bundle doesn't
  // carry (raster files, card-side /data icons, a stale bundle after a brand-new app) hit the pool.
  const route = (img) => {
    if (img.__st !== 'idle') return;
    img.__st = 'w';
    IconBundle.ready.then(() => {
      if (!img.isConnected) { img.__st = 'd'; return; }
      const svg = img.dataset.app ? IconBundle.get(img.dataset.app) : null;
      if (svg) {
        img.addEventListener('error', () => img.replaceWith(document.createTextNode(img.getAttribute('data-fb') || '▦')), { once: true });
        img.__st = 'd';
        img.src = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(svg);
      } else { img.__st = 'q'; q.push(img); pump(); }
    });
  };
  const io = ('IntersectionObserver' in window)
    ? new IntersectionObserver((es) => {
        for (const e of es) if (e.isIntersecting) { io.unobserve(e.target); route(e.target); }
      }, { rootMargin: '150px' })
    : null;
  const hydrate = (img) => {
    if (img.__st) return;                    // already handled
    img.__st = 'idle';
    if (io) io.observe(img);                 // hidden Start-menu icons stay unloaded until shown (keeps the old lazy win)
    else route(img);
  };
  const mo = new MutationObserver((muts) => {
    for (const m of muts) for (const n of m.addedNodes) {
      if (n.nodeType !== 1) continue;
      if (n.matches && n.matches('img[data-src]')) hydrate(n);
      else if (n.querySelectorAll) n.querySelectorAll('img[data-src]').forEach(hydrate);
    }
  });
  mo.observe(document.documentElement, { childList: true, subtree: true });
  return { hydrate };
})();

// Inline SVG icons for OS chrome (theme via currentColor). Keeping them here avoids
// shipping icon files to the device.
const ICONS = {
  wifi: '<svg viewBox="0 0 16 16" width="14" height="14" fill="none" stroke="currentColor" stroke-width="1.4"><path d="M2 5.6C5.5 2.6 10.5 2.6 14 5.6" stroke-linecap="round"/><path d="M4 8.1C6.4 6.1 9.6 6.1 12 8.1" stroke-linecap="round"/><path d="M6 10.6c1.2-1 2.8-1 4 0" stroke-linecap="round"/><circle cx="8" cy="13" r="0.9" fill="currentColor" stroke="none"/></svg>',
  ap: '<svg viewBox="0 0 16 16" width="14" height="14" fill="none" stroke="currentColor" stroke-width="1.4"><circle cx="8" cy="6" r="2"/><path d="M4.5 9.5a5 5 0 0 1 0-7M11.5 2.5a5 5 0 0 1 0 7" stroke-linecap="round"/><line x1="8" y1="8" x2="8" y2="14" stroke-linecap="round"/></svg>',
  offline: '<svg viewBox="0 0 16 16" width="14" height="14" fill="none" stroke="currentColor" stroke-width="1.4"><path d="M2 5.6C5.5 2.6 10.5 2.6 14 5.6" stroke-linecap="round" opacity=".45"/><line x1="3" y1="13" x2="13" y2="3" stroke-linecap="round"/></svg>',
};

// The first Start grid: what a new person reaches for. The rest is one click away in "All apps", by category.
const START_PINS = ['file-commander', 'settings', 'store', 'anima', 'browser', 'notepad', 'photo-viewer',
  'media-player', 'calculator', 'calendar', 'terminal', 'help'];
const startPinsSeed = () => START_PINS.filter((id) => byId(id));
// "All apps" and the category cards group by ONE vocabulary (app-categories.js): the person's choice, the app's own
// category, the store's (installed apps), the built-in catalog — in that order; anything unknown is "other".
const START_CATS = CATEGORY_IDS;
let catalogCats = {};      // id -> category from app-catalog.json, for registries that do not carry it
const appCat = (a) => categoryOf(a, { overrides: state.appCats, catalog: catalogCats });

// The desktop shown when /api/apps does not answer (offline, development): the core apps, without routes.
const MOCK = ['file-commander', 'notepad', 'photo-viewer', 'media-player', 'video-player', 'settings', 'log-viewer',
  'system-monitor', 'calculator', 'clock', 'calendar', 'recorder', 'recycle-bin', 'updates', 'anima', 'help', 'browser',
  'spreadsheet', 'games'].map((id) => ({
  id, name: id.replace(/(^|-)([a-z])/g, (_, s, c) => (s ? ' ' : '') + c.toUpperCase()),
  route: '', enabled: true,
}));

// UI state (pinned apps, wallpaper) is authoritative on the device, not in the
// browser: it lives in one canonical JSON on the SD, read/written via the file
// API. So every client — PC, Android desktop mode, another browser — shares one
// desktop. Writes are debounced to spare the SD; cross-client sync rides the
// existing fs.changed event the device already emits on every write.
const UI_STATE_PATH = '/system/config/ui-state.json';
// desktop: ordered list of desktop shortcuts the user arranges. Each item is
//   { uid, type:'app'|'file'|'url', target, label }. type 'app' -> target is an
// app id; 'file' -> an SD path opened via its association; 'url' -> a link.
// null means "not seeded yet" -> seed from the installed apps on first run.
// startPins: apps pinned to the Start menu grid (separate from taskbar `pins`, exactly like
//   Windows 11). null -> seed from the installed apps on first run.
// recent: recently opened files (newest first), shown under "Consigliati" in Start. Each is
//   { path, ts }. Bounded so it never bloats the SD.
// iconSize: 'sm'|'md'|'lg' — desktop icon scale (Windows "View" submenu). autoArrange: when on,
// every render re-flows icons into a clean grid (drag is disabled, like Windows auto-arrange).
// wallpaper: a background descriptor. A pure-CSS gradient by default so a FRESH / OFFLINE / WASM OS
// always paints a proper desktop with ZERO device I/O (no black flash, no /api/fs round-trip). It can
// be { type:'gradient', gradient } | { type:'color', color } | { type:'image', path, fit } — or a bare
// path string (legacy), which normalizeWallpaper() lifts into an image descriptor.
// { type:'console' } = LO STESSO sfondo della console (Core, SISTEMA > Tema > Sfondo;
// server.py /api/wallpaper). Il gradiente resta sotto, per offline e WASM.
// PLATFORM-SPECIFIC: on the Handheld { type:'console' } is the default (console and browser are the
// same system); the shared default stays the gradient until that becomes an edition overlay.
const GRADIENT_WALLPAPER = { type: 'gradient', gradient: 'linear-gradient(135deg, #0b1533 0%, #0f2350 50%, #16346a 100%)' };
const DEFAULT_WALLPAPER = GRADIENT_WALLPAPER;
const UI_DEFAULTS = { pins: [], wallpaper: DEFAULT_WALLPAPER, desktop: null, startPins: null, recent: [], recoCollapsed: false, iconSize: 'md', autoArrange: false, seenApps: null, appCats: {} };
const RECENT_CAP = 12;
// The person's own category for an app ({ id: category }): only known categories, only app-like ids.
function cleanAppCats(v) {
  const out = {};
  if (v && typeof v === 'object') for (const [id, c] of Object.entries(v)) if (/^[a-z0-9][a-z0-9._-]{0,63}$/.test(id) && CATEGORY_IDS.includes(c)) out[id] = c;
  return out;
}

const state = { apps: [], pins: [...UI_DEFAULTS.pins], wallpaper: UI_DEFAULTS.wallpaper,
  startPins: [], recent: [], recoCollapsed: false, iconSize: UI_DEFAULTS.iconSize, autoArrange: UI_DEFAULTS.autoArrange,
  appCats: {}, desktop: [], assoc: {
    default_open: {
      txt: 'notepad', md: 'notepad', log: 'notepad', json: 'notepad', csv: 'spreadsheet',
      ini: 'notepad', cfg: 'notepad', yaml: 'notepad', yml: 'notepad', toml: 'notepad',
      // NB: kept in step with shell/associations.json — tests/associations-seed.test.mjs fails on a drift.
      // These are only the SEED: /api/associations overrides them at boot. When the two disagreed, the
      // same photo opened in a different app depending on whether that fetch happened to succeed.
      xml: 'notepad', html: 'notepad', c: 'notepad', h: 'notepad', cpp: 'notepad',
      py: 'notepad', sh: 'notepad',
      jpg: 'paint', jpeg: 'paint', png: 'paint', bmp: 'paint', gif: 'photo-viewer',
      wav: 'media-player', mp3: 'media-player',
      mp4: 'video-player', webm: 'video-player', mov: 'video-player', mkv: 'video-player',
      m4v: 'video-player', ogv: 'video-player', avi: 'video-player', mpg: 'video-player', mpeg: 'video-player', m1v: 'video-player',
      todo: 'tasks', info: 'help',
      pdf: 'pdf-editor',     // a Store app: when it is not installed, the fallback opens the file
    },
    fallback: 'file-commander'
  } };

// Apply the last-known wallpaper from the local cache immediately, before the OS finishes
// loading state from the device over the network — kills the boot flash and makes the desktop
// look right OFFLINE / in WASM (no live device). The cache holds the full descriptor (JSON);
// a bare string is the legacy path format, still honoured via normalizeWallpaper().
try {
  const cached = localStorage.getItem('nucleo.wallpaper.cache');
  if (cached) { let w; try { w = JSON.parse(cached); } catch { w = cached; } applyWallpaper(w); }
} catch {}

// Open-window session (which apps are open + their geometry) is remembered by the device
// so the desktop comes back as you left it. Kept in its own file — unlike the shared
// desktop arrangement it is NOT live-synced across clients (windows shouldn't jump around
// when another client moves one); it is only restored on load.
const SESSION_PATH = '/system/config/session.json';

async function fetchWithRetry(url, options = {}, maxRetries = 3) {
  for (let i = 0; i < maxRetries; i++) {
    const res = await fetch(url, options);
    if (res.status === 503 || res.status === 504) {
      if (i < maxRetries - 1) {
        let delay = 500;
        try {
          const j = await res.clone().json();
          if (j.retry_after_ms) delay = j.retry_after_ms;
        } catch {}
        await new Promise(r => setTimeout(r, delay));
        continue;
      }
    }
    return res;
  }
}

// Small config writes (session / ui-state / clipboard) are tiny JSON saved to SD. Over a plain http
// LAN IP the service-worker's exclusive-write gate is INERT (no secure context), so without this they
// race the app-iframe load AND each other — each pins one of the device's scarce sockets (max 4, no
// PSRAM) with NO timeout, so a stalled write hangs for the full TCP window (the ERR_CONNECTION_TIMED_OUT
// seen when opening an app while a save is in flight) and starves the iframe → blank window. Fix: run
// these writes through a SERIAL chain (one in flight) with a short timeout, so a stuck save frees its
// socket fast instead of choking the open. Large drag-and-drop uploads keep the raw untimed path.
// Resolves true once the device has ACCEPTED the write. It used to fire-and-forget: a 500 "oom" (the
// very failure a no-PSRAM device produces under pressure), a 503 or a 401 all counted as success, so the
// change was silently lost. Now:
//   • writes are COALESCED per path — only the newest body is ever sent, however many saves queued up;
//   • 5xx / network errors are retried with backoff; 4xx are not (retrying cannot fix them);
//   • a write that still fails is KEPT and retried later (and on reconnect), and the user is told once.
let cfgWriteChain = Promise.resolve();
const cfgPending = new Map();                     // path -> newest body not yet accepted by the device
let cfgRetryTimer = null, cfgFailNotified = false;
function saveConfig(path, body) {
  // The ONE choke point every small config write goes through — so the read-only guard is enforced
  // in a single place instead of at each of the call sites.
  if (roStores.has(path)) return Promise.resolve(true);
  cfgPending.set(path, body);
  const run = cfgWriteChain.then(() => flushConfig(path));
  cfgWriteChain = run.catch(() => false);
  return run;
}
async function flushConfig(path) {
  if (!cfgPending.has(path)) return true;         // an earlier queued run already wrote the newest body
  const body = cfgPending.get(path);
  for (let attempt = 0; attempt < 3; attempt++) {
    let err = null;
    try { await fs.write(path, body); } catch (e) { err = e; }      // atomic: a cut write never half-replaces the state
    if (!err) {
      if (cfgPending.get(path) === body) cfgPending.delete(path);   // a newer body queued meanwhile stays pending
      if (cfgFailNotified && !cfgPending.size) { cfgFailNotified = false; showToast(t('toast_save_recovered'), '✅', 'success'); }
      return true;
    }
    if (err.code === 'denied' || err.code === 'bad-path' || err.code === 'no-space') break;   // not transient
    await new Promise((res) => setTimeout(res, 600 * (attempt + 1)));
  }
  if (!cfgFailNotified) { cfgFailNotified = true; showToast(t('toast_save_failed'), '⚠️', 'error', 7000); }
  scheduleConfigRetry();
  return false;
}
// Retry whatever is still pending, gently (one chain, every 15 s) until the device takes it.
function scheduleConfigRetry() {
  if (cfgRetryTimer) return;
  cfgRetryTimer = setTimeout(() => {
    cfgRetryTimer = null;
    for (const [p, b] of cfgPending) saveConfig(p, b);
  }, 15000);
}
function retryPendingConfigNow() {
  if (!cfgPending.size) return;
  clearTimeout(cfgRetryTimer); cfgRetryTimer = null;
  for (const [p, b] of cfgPending) saveConfig(p, b);
}

let restoring = false, sessTimer = null;
// Per-app window geometry that OUTLIVES a close: { appId -> {x,y,w,h,max,snap} }. The session's
// `windows` array says what was open; `geom` lets a freshly-reopened app reclaim its last size.
let winGeom = {};
function saveSession() {
  if (restoring) return;
  clearTimeout(sessTimer);
  sessTimer = setTimeout(() => {
    const body = JSON.stringify({ windows: WM.serialize(), geom: winGeom });
    saveConfig(SESSION_PATH, body);   // serialized + timed-out (see saveConfig)
  }, 1200);   // 500->1200: let a freshly-opened app's iframe finish loading before we write, so the
              // save never competes for the device's sockets while the app is still streaming in
}
async function restoreSession() {
  roStores.add(SESSION_PATH);                      // see loadUiState: shut until the read proves otherwise
  const res = await loadState(SESSION_PATH);
  if (res.state !== 'unreachable') roStores.delete(SESSION_PATH);
  // Unreachable: restoring nothing is fine, but SAVING would be fatal — the first window move would
  // write an empty session over the real one. Lock it instead.
  if (res.state === 'unreachable') { markReadOnly(SESSION_PATH); return; }
  if (res.state !== 'found') return;
  const saved = res.data;
  if (!saved) return;
  if (saved.geom && typeof saved.geom === 'object') winGeom = saved.geom;   // restore per-app memory first
  if (!Array.isArray(saved.windows)) return;
  restoring = true;
  // Open in saved z-order so stacking is preserved. Two things this used to get wrong:
  //   1. it reopened every window BLANK — only the rectangle was saved, so File Commander came back
  //      at its default folder and Notepad on an empty buffer. serialize() now records the live URL.
  //   2. it created EVERY iframe at once, minimised ones included, which on a 4-6 socket device is a
  //      burst of simultaneous app loads for windows the user cannot even see. Minimised windows are
  //      now deferred: they appear in the taskbar and load their app the first time they are opened.
  const ordered = [...saved.windows].filter((g) => g && typeof g === 'object').sort((a, b) => (a.z || 0) - (b.z || 0));
  // The top VISIBLE window loads now; every other visible one is restored in place but deferred and
  // loaded one at a time afterwards (staggerRestore). A 7-window session used to be 7 app loads at once.
  const topVisible = [...ordered].reverse().find((g) => !g.min && byId(g.id)) || null;
  const later = [];
  for (const g of ordered) {
    const app = byId(g.id);
    if (!app) continue;                        // app was uninstalled since
    // Rebuild the query from the saved URL, but only when it really points at THIS app's route —
    // a stale session must never navigate an app somewhere it does not own.
    let query = '';
    if (typeof g.url === 'string' && app.route && g.url.indexOf(app.route) === 0) {
      const q = g.url.indexOf('?');
      if (q >= 0) query = g.url.slice(q + 1);
    }
    const eager = g === topVisible;
    WM.open(app, query, eager ? {} : { deferred: true, visible: !g.min });
    WM.applyGeom(g.id, g);
    if (!eager && !g.min) later.push(g.id);
  }
  restoring = false;
  renderTaskbar();
  staggerRestore(topVisible && topVisible.id, later.reverse());   // nearest-to-top first
}

// Load the deferred windows of a restored session one after another: each only once the previous app
// (starting with the top window) has finished loading, plus a short quiet gap. Windows the user closes
// or opens in the meantime are simply skipped (preload() is a no-op for them).
async function staggerRestore(topId, ids) {
  const top = topId && WM.list().find((w) => w.app.id === topId);
  const f = top && top.el.querySelector('iframe');
  if (f) await new Promise((r) => { const t = setTimeout(r, 15000); f.addEventListener('load', () => { clearTimeout(t); r(); }, { once: true }); });
  for (const id of ids) {
    await new Promise((r) => setTimeout(r, 400));
    await WM.preload(id);
  }
}

// ===== OS-wide layer: clipboard (persistent, bounded) + keyboard shortcuts =====
// The clipboard is an OS service shared by every app and remembered by the device, with a
// BOUNDED history (not infinite — kind to the ESP/SD). Shortcuts work across the whole OS:
// the shell handles window management itself and injects an editing-shortcut bridge into
// each app window, so Ctrl+C/X/V/A/S/Z, F2, Delete behave the same everywhere.
const CLIP_PATH = '/system/config/clipboard.json';
const CLIP_CAP = 20;                              // history depth — the "not infinite" cap
const CLIP_ITEM_MAX = 8 * 1024;                   // per-entry byte cap: a huge paste (whole Notepad doc) must
const CLIP_TOTAL_MAX = 64 * 1024;                 // not bloat the file rewritten to SD on EVERY copy
let clip = { items: [] };                         // newest first
let clipTimer = null;
async function loadClipboard() {
  roStores.add(CLIP_PATH);                         // see loadUiState: a Ctrl+C during boot must not
  const r = await loadState(CLIP_PATH);            // overwrite a history we have not managed to read
  if (r.state !== 'unreachable') roStores.delete(CLIP_PATH);
  // Same trap: an unreadable history is not an empty history. Without this the first copy wrote a
  // one-entry clipboard over the user's real one.
  if (r.state === 'unreachable') { markReadOnly(CLIP_PATH); return; }
  if (r.state === 'found' && Array.isArray(r.data.items)) clip.items = r.data.items.slice(0, CLIP_CAP);
}
function saveClipboard() {
  clearTimeout(clipTimer);
  clipTimer = setTimeout(() => {
    saveConfig(CLIP_PATH, JSON.stringify({ items: clip.items }));   // serialized + timed-out
  }, 400);
}
function clipboardWrite(kind, data, fromDevice) {
  // Cap a single entry by size: text apps (Notepad/ANIMA) can copy an entire document, and the whole
  // history is rewritten to SD on every Ctrl+C — an unbounded entry made each copy a multi-KB write
  // (exclusive SW lock + a cascade of fs.changed). Truncate with a marker; clipping is display-only.
  if (typeof data === 'string' && data.length > CLIP_ITEM_MAX) data = data.slice(0, CLIP_ITEM_MAX) + '…';
  const key = JSON.stringify({ kind, data });
  clip.items = clip.items.filter((it) => JSON.stringify({ kind: it.kind, data: it.data }) !== key);  // dedup
  clip.items.unshift({ kind, data, ts: Date.now() });
  if (clip.items.length > CLIP_CAP) clip.items.length = CLIP_CAP;                                     // bound count
  // Bound TOTAL bytes too (many medium entries): drop oldest until under budget, always keep the newest.
  let total = 0;
  for (let i = 0; i < clip.items.length; i++) {
    total += (clip.items[i].data && clip.items[i].data.length) || 0;
    if (total > CLIP_TOTAL_MAX && i > 0) { clip.items.length = i; break; }
  }
  saveClipboard();
  if (!fromDevice) pushDeviceClip(kind, data);
}

// ---- one clipboard with the device (nv_clipboard via /api/clipboard) ----
// A copy here goes to the device (paste it in a native app); a copy on the device (text, files, a
// screenshot) comes here through a light poll of its change counter — only while this tab is visible.
let devClipSeq = null;
// Not every edition has a device clipboard: the first GET that answers 404/405/501 switches the sync
// off for the session, so a device without /api/clipboard is never polled every 2 s for nothing.
let devClipOff = false;
function pushDeviceClip(kind, data) {
  if (devClipOff) return;
  if (kind !== 'text' && kind !== 'files') return;          // images live on the device already
  const body = kind === 'text' ? { kind, data: String(data) } : { kind, paths: (data && data.paths) || [], op: (data && data.op) || 'copy' };
  fetch('/api/clipboard', { method: 'POST', body: JSON.stringify(body) })
    .then((r) => r.ok ? r.json() : null).then((j) => { if (j && j.seq != null) devClipSeq = j.seq; }).catch(() => {});
}
async function pullDeviceClip() {
  if (devClipOff || document.hidden) return;
  try {
    const r = await fetch('/api/clipboard', { cache: 'no-store' });
    if (r.status === 404 || r.status === 405 || r.status === 501) { devClipOff = true; return; }
    if (!r.ok) return;
    const j = await r.json();
    if (j.seq === devClipSeq) return;
    const first = devClipSeq === null;
    devClipSeq = j.seq;
    if (j.source === 'web' || j.kind === 'none') return;     // our own copy coming back, or empty
    let item = null;
    if (j.kind === 'text') item = ['text', j.text];
    else if (j.kind === 'files') item = ['files', { op: j.op, paths: j.paths || [] }];
    else if (j.kind === 'image') item = ['image', { url: `${j.url}?seq=${j.seq}`, path: j.path || '', w: j.w, h: j.h }];
    if (!item) return;
    // On load, take the device's clipboard only if it is not already our newest entry.
    const latest = clipboardLatest();
    if (first && latest && JSON.stringify({ kind: latest.kind, data: latest.data }) === JSON.stringify({ kind: item[0], data: item[1] })) return;
    clipboardWrite(item[0], item[1], true);
  } catch {}
}
const clipboardLatest = () => clip.items[0] || null;

// Forward an editing intent to the focused app window (it decides what to do).
function sendToActive(action, extra) {
  const w = WM.active();
  const f = w && w.el.querySelector('iframe');
  if (f) try { f.contentWindow.postMessage({ type: 'os-shortcut', action, ...extra }, '*'); } catch {}
}
let tsWindows = [];
let tsIndex = 0;
let tsActive = false;
let tsKeyUp = null;                                // the live Alt/Win keyup handler, so we can tear it down
let tsKeyUpTargets = [];                           // every window it was attached to (shell + app frames)
// Cancel the Alt+Tab switcher without committing (used on blur/tab-hide/Escape). Without this the
// overlay could get stuck visible if the modifier keyup never arrives (window lost focus mid-cycle).
function cancelTaskSwitcher() {
  if (!tsActive && !tsKeyUp) return;
  tsActive = false;
  if (tsKeyUp) { for (const t of tsKeyUpTargets) { try { t.removeEventListener('keyup', tsKeyUp); } catch {} } tsKeyUpTargets = []; tsKeyUp = null; }
  const ov = document.getElementById('task-switcher');
  if (ov) ov.classList.add('hidden');
}
// Commit the switcher on the selected window: teardown + focus. One path for keyup, click and arrows.
function commitTaskSwitcher() {
  if (!tsActive) return;
  if (tsKeyUp) { for (const t of tsKeyUpTargets) { try { t.removeEventListener('keyup', tsKeyUp); } catch {} } tsKeyUpTargets = []; tsKeyUp = null; }
  tsActive = false;
  const ov = document.getElementById('task-switcher');
  if (ov) ov.classList.add('hidden');
  const w = tsWindows[tsIndex];
  if (w) WM.open(w.app);
}
function tsRender() {
  const ov = document.getElementById('task-switcher');
  if (!ov) return;
  ov.innerHTML = '';
  tsWindows.forEach((w, i) => {
    const el = document.createElement('div');
    el.className = 'ts-item' + (i === tsIndex ? ' sel' : '');
    el.innerHTML = `<div class="glyph">${w.app.glyph || '▦'}</div><div class="t">${escapeHtml(appName(w.app))}</div>`;
    el.addEventListener('click', () => { tsIndex = i; commitTaskSwitcher(); });   // tiles are pickable by mouse too
    ov.appendChild(el);
  });
  ov.classList.remove('hidden');
}
function cycleWindows(dir) {
  tsWindows = WM.list().sort((a, b) => (parseInt(b.el.style.zIndex) || 0) - (parseInt(a.el.style.zIndex) || 0));
  if (tsWindows.length < 2) { if (tsWindows[0]) WM.open(tsWindows[0].app); return; }
  let tsOverlay = document.getElementById('task-switcher');
  if (!tsOverlay) { tsOverlay = document.createElement('div'); tsOverlay.id = 'task-switcher'; document.body.appendChild(tsOverlay); }
  if (!tsActive) {
    tsActive = true; tsIndex = dir > 0 ? 1 : tsWindows.length - 1;
    tsKeyUp = (e) => { if (e.key === 'Alt' || e.key === 'Meta') commitTaskSwitcher(); };
    // osKeydown is injected into every app iframe, so Alt+Tab can START from inside an app — but the
    // Alt KEYUP is then delivered to that iframe's window, never to the shell's. The switcher opened
    // and never committed: it hung there until a blur or Escape. Listen everywhere the keydown can
    // come from.
    tsKeyUpTargets = [window, ...WM.list().map((w) => { const f = w.el.querySelector('iframe'); try { return f && f.contentWindow; } catch { return null; } }).filter(Boolean)];
    for (const t of tsKeyUpTargets) { try { t.addEventListener('keyup', tsKeyUp); } catch {} }
  } else {
    tsIndex = (tsIndex + dir + tsWindows.length) % tsWindows.length;
  }
  tsRender();
}
const isEditable = (t) => !!t && (t.isContentEditable || /^(INPUT|TEXTAREA|SELECT)$/.test(t.tagName || ''));

let metaTap = false;                               // armed by a lone Win/⌘ keydown, fired on keyup
function osKeyup(e) {
  if (e.key === 'Meta') { if (metaTap) toggleStart(); metaTap = false; }
}

// One handler used by the shell document AND injected into every app iframe.
function osKeydown(e) {
  const ctrl = e.ctrlKey || e.metaKey;

  // While a blocking model install is up, the OS is strictly "wait or cancel": swallow every navigation /
  // window / editing shortcut (Alt+Tab, Win, Ctrl+W, Esc, …) so the user can't slip away from the installer.
  // The installer's own Cancel is a button click, so it still works. (Browser reload we can't truly block;
  // it just aborts the download, which is resumable.)
  if (installScrim) { e.preventDefault(); e.stopPropagation(); return; }

  // Esc belongs to the focused app — like every real desktop OS, the system never closes an app on
  // Esc (apps own it to cancel a dialog, clear a selection, or dismiss a popup of their own). We only
  // consume it to dismiss the topmost open SYSTEM surface; the moment none is up, Esc falls through to
  // the app frame untouched (this handler is injected into every iframe, so the app's own listeners
  // still fire). The priority is decided by the pure, unit-tested resolveEscape(), which can NEVER
  // return a "close window" verdict. Closing a window stays an explicit gesture: title-bar ✕ or Ctrl+W.
  if (e.key === 'Escape') {
    const ac = document.getElementById('action-center');
    const sm = document.getElementById('start-menu');
    const ctx = document.getElementById('ctxmenu');
    const shown = (el) => !!el && !el.classList.contains('hidden');
    switch (resolveEscape({
      taskSwitcher: tsActive,
      dialog: !!(fileSheetInst && fileSheetInst.isOpen),
      copilot: !!(Copilot && Copilot.isOpen && Copilot.isOpen()),
      actionCenter: shown(ac),
      start: shown(sm),
      contextMenu: shown(ctx),
    })) {
      case 'taskSwitcher': cancelTaskSwitcher(); break;
      case 'dialog':       fileSheetInst.cancel(); break;
      case 'copilot':      Copilot.close(); break;
      case 'actionCenter': ac.classList.add('hidden'); break;
      case 'start':        closeStart(); break;
      case 'contextMenu':  hideCtx(); break;
      default:             return;   // 'app' → leave Esc to the focused app; the OS never closes a window on Esc
    }
    e.preventDefault();   // a system surface consumed Esc — don't let it also reach the app/browser
    return;
  }

  // Ctrl/⌘+Space → summon the OS-wide AI copilot from anywhere (works inside app iframes too,
  // since this handler is injected into every app frame).
  if (ctrl && e.key === ' ') { e.preventDefault(); if (Copilot) Copilot.toggle(); return; }
  // Ctrl+Alt+L → lock the console (a privacy veil; Win+L is reserved by host OSes so it can't be used).
  if (e.ctrlKey && e.altKey && (e.key === 'l' || e.key === 'L')) {
    e.preventDefault();
    if (SysUI) { closeStart(); closeSearch(); hideCtx(); SysUI.lock(); }
    return;
  }
  if (e.altKey && e.key === 'Tab') { e.preventDefault(); cycleWindows(e.shiftKey ? -1 : 1); return; }
  // While the switcher is up: arrows move the selection, Enter commits (Alt keyup still commits too).
  if (tsActive && (e.key === 'ArrowRight' || e.key === 'ArrowLeft' || e.key === 'Enter')) {
    e.preventDefault();
    if (e.key === 'Enter') { commitTaskSwitcher(); return; }
    tsIndex = (tsIndex + (e.key === 'ArrowRight' ? 1 : -1) + tsWindows.length) % tsWindows.length;
    tsRender();
    return;
  }
  // Win+1…9 → launch/focus the Nth taskbar button (pinned first, then running), like Windows.
  if (e.metaKey && !e.ctrlKey && !e.altKey && /^[1-9]$/.test(e.key)) {
    const btns = document.querySelectorAll('#task-pinned .task-btn, #task-running .task-btn');
    const b = btns[+e.key - 1];
    if (b) { e.preventDefault(); metaTap = false; b.click(); }
    return;
  }
  // Win/⌘ TAPPED alone → toggle Start (decided on keyup). On keydown we only arm it, so that
  // Win+<arrow>/Win+<key> combos don't ALSO pop the Start menu (the old bug).
  if (e.key === 'Meta') { e.preventDefault(); metaTap = true; return; }
  if (e.metaKey) metaTap = false;                  // another key while Win is held = a combo, not a tap
  // Win/⌘ + arrows = Windows-11 keyboard snapping on the focused window (OS-level, even while typing).
  if (e.metaKey && !e.ctrlKey && !e.altKey && /^Arrow(Left|Right|Up|Down)$/.test(e.key)) {
    const w = WM.active();
    if (w) { e.preventDefault(); WM.snapByKey(w.app.id, e.key.slice(5).toLowerCase()); }
    return;
  }
  // Desktop keyboard navigation (arrows / Home / End / F2 / Enter) when no window/chrome has focus.
  if (desktopNavKey(e)) return;
  if (ctrl && (e.key === 'w' || e.key === 'W')) { const w = WM.active(); if (w) { e.preventDefault(); WM.close(w.app.id); } return; }
  if (ctrl && e.shiftKey && (e.key === 'v' || e.key === 'V')) { e.preventDefault(); toggleClipHistory(); return; }
  // Resolve the remaining OS shortcuts through the shared pure resolver (unit-tested in
  // tests/suite/shortcuts.test.mjs). Document actions (Ctrl+S/Shift+S/N/O) fire even while typing and must
  // NOT fall through to the browser; editing actions route to the app, or the desktop when idle.
  const sc = resolveShortcut(e, { hasActiveWindow: !!WM.active(), editable: isEditable(e.target) });
  if (sc.type === 'doc') { e.preventDefault(); sendToActive(sc.action); return; }
  if (sc.type !== 'edit') return;                   // 'native' (text field) or 'none' → leave it be
  e.preventDefault();
  // No window focused → the desktop itself is the target (select-all / delete its icons).
  if (!WM.active()) {
    if (sc.action === 'selectAll') selectAllIcons();
    else if (sc.action === 'delete') removeSelectedIcons();
    return;
  }
  sendToActive(sc.action, sc.action === 'paste' ? { clip: clipboardLatest() } : {});
}

// Clipboard history (Ctrl+Shift+V) — visualises the bounded, persisted history (Win+V style).
function toggleClipHistory() {
  if (!document.getElementById('ctxmenu').classList.contains('hidden')) { hideCtx(); return; }
  clipMenu((it) => { clipboardWrite(it.kind, it.data); sendToActive('paste', { clip: clipboardLatest() }); });
}
// The history as a menu; onPick(entry) for the one clicked. false when there is nothing to show.
function clipMenu(onPick) {
  if (!clip.items.length) { showCtx(window.innerWidth / 2, window.innerHeight / 2, [{ label: t('clipboard_empty'), disabled: true }]); return false; }
  const preview = (it) => it.kind === 'files' ? `${it.data.op || 'copy'}: ${(it.data.paths || []).length} item(s)`
    : it.kind === 'image' ? `${it.data.w || '?'}×${it.data.h || '?'}` : String(it.data).slice(0, 40);
  showCtx(window.innerWidth / 2 - 90, 80, clip.items.map((it) => ({
    label: preview(it), glyph: it.kind === 'files' ? '🗂️' : it.kind === 'image' ? '🖼️' : '📋',
    fn: () => onPick(it),
  })));
  return true;
}
// The history as a chooser for an app (broker clipboard.pick, nucleo-shell os.pickClip): the entry the user clicks,
// or null when the menu closes without a choice. Nothing of the clipboard leaves the shell until that click.
function pickClipItem() {
  return new Promise((resolve) => {
    let done = false, mo = null;
    const finish = (v) => { if (done) return; done = true; if (mo) mo.disconnect(); resolve(v); };
    if (!clipMenu((it) => finish(it))) { finish(null); return; }
    const root = document.getElementById('ctxmenu');
    // a click on an entry hides the menu first, then runs it: wait a turn before calling it a dismissal
    mo = new MutationObserver(() => { if (root.classList.contains('hidden')) setTimeout(() => finish(null), 0); });
    mo.observe(root, { attributes: true, attributeFilter: ['class'] });
  });
}

// A File Commander drag over the window of a store app that takes those files (broker file.dropTarget). A frame
// without an origin cannot read the drag, and must not learn paths, so while the drag is in flight the shell covers
// that window and, on the drop, hands the files over itself (appbroker offerDrop), each with a handle.
let dropCovers = [];
function clearDropCovers() { for (const c of dropCovers) c.remove(); dropCovers = []; }
function showDropCovers(items) {
  clearDropCovers();
  if (!appBroker || !appBroker.dropTypes || !Array.isArray(items)) return;
  for (const w of WM.list()) {
    const f = w.el.querySelector('iframe');
    if (!f || !f.dataset.nb) continue;                 // only frames without an origin: the others read the drag themselves
    const types = appBroker.dropTypes(w.app.id);
    if (!types || !items.some((x) => x && !x.isDir && types.includes(fileExt(String(x.name || x.path || ''))))) continue;
    const r = f.getBoundingClientRect();
    if (r.width < 40 || r.height < 40) continue;
    if (document.elementFromPoint(r.left + r.width / 2, r.top + r.height / 2) !== f) continue;   // behind another window
    const c = document.createElement('div');
    c.className = 'drop-cover';
    c.style.cssText = `position:fixed;left:${r.left}px;top:${r.top}px;width:${r.width}px;height:${r.height}px;z-index:2147483000;`
      + 'box-sizing:border-box;border:2px dashed var(--accent,#4ea1ff);border-radius:8px;background:rgba(78,161,255,.10)';
    const over = (e) => { e.preventDefault(); e.stopPropagation(); try { e.dataTransfer.dropEffect = 'copy'; } catch {} };
    c.addEventListener('dragenter', over);
    c.addEventListener('dragover', over);
    c.addEventListener('drop', (e) => {
      e.preventDefault(); e.stopPropagation();
      const live = fcDrag; fcDrag = null; clearDropCovers();
      if (!live) return;
      WM.open(w.app);                                  // an open window: brought to the front, never reloaded
      appBroker.offerDrop(w.app, live.items, (msg) => { try { f.contentWindow.postMessage(msg, '*'); } catch {} });
    });
    document.body.appendChild(c);
    dropCovers.push(c);
  }
  if (dropCovers.length) setTimeout(() => { if (!fcDrag) clearDropCovers(); }, 31000);
}

// ── Crash surface ─────────────────────────────────────────────────────────────────────────────
// Before this, an exception thrown anywhere — the shell or any of the 47 apps — went nowhere: no
// handler, no notice, no record. An app that died mid-action simply stopped responding and the user
// was left guessing whether the click had registered. This is the OS-wide net: one toast per fault
// (throttled, because a broken render loop can throw hundreds of times a second) plus the full detail
// on the console for whoever is debugging. It reports; it never tries to "recover" — silently
// swallowing an error is exactly what made this invisible in the first place.
const _errSeen = new Map();
function reportFault(where, msg, detail) {
  const key = where + '|' + String(msg).slice(0, 120);
  const now = Date.now();
  const last = _errSeen.get(key) || 0;
  console.error('[fault]', where, msg, detail || '');
  if (now - last < 15000) return;                 // same fault again within 15s: log, don't re-toast
  _errSeen.set(key, now);
  if (_errSeen.size > 40) _errSeen.clear();       // bounded: this map must never grow with uptime
  try { showToast(t('fault_toast', { where }), '\u26A0\uFE0F', 'error', 6000); } catch {}
}
// Wire a window (the shell's own, or an app iframe's) into the same net.
function wireFaults(win, where) {
  try {
    win.addEventListener('error', (e) => {
      // A failed <img>/<script> load also fires 'error' but has no .message — not a crash, skip it.
      if (!e || !e.message) return;
      reportFault(where, e.message, (e.filename || '') + ':' + (e.lineno || 0));
    });
    win.addEventListener('unhandledrejection', (e) => {
      const r = e && e.reason;
      reportFault(where, (r && (r.message || r)) || 'unhandled rejection', r && r.stack);
    });
  } catch {}                                       // cross-origin frame → nothing we can attach to
}

function initOS() {
  // The device clipboard exists only where the device says so (clipboard.device); the 404 switch-off in
  // pullDeviceClip stays as the second line of defence.
  Caps.has('clipboard.device').then((on) => { if (!on) devClipOff = true; }).catch(() => {});
  loadClipboard().then(pullDeviceClip);
  // Device clipboard sync (ESP32-P4 /api/clipboard). Self-disables where the endpoint is absent.
  setInterval(pullDeviceClip, 2000);
  window.addEventListener('focus', pullDeviceClip);
  wireFaults(window, 'NucleoOS');
  // The desktop is a fixed canvas. body{overflow:hidden} stops the USER scrolling it, but not the
  // browser: focusing or scrolling-into-view something below the fold (a window cascaded off-screen, an
  // app autofocusing) scrolled the whole document and left a black band above the desktop that nothing
  // could scroll back. Snap it back the instant it happens.
  window.addEventListener('scroll', () => { if (window.scrollX || window.scrollY) window.scrollTo(0, 0); }, { passive: true });
  document.addEventListener('keydown', osKeydown);
  document.addEventListener('keyup', osKeyup);
  // Never leave the Alt+Tab overlay stuck if the window loses focus mid-cycle.
  window.addEventListener('blur', cancelTaskSwitcher);
  document.addEventListener('visibilitychange', () => { if (document.hidden) cancelTaskSwitcher(); });
  // Load the OS-wide AI copilot (ANIMA as a system service). Additive: it reuses the /api/anima
  // engine and acts on the OS through this small surface — the same handlers the shell already uses.
  const OS_API = { byId, appName, WM, openFile, showToast, refreshStatus, FsIndex, osConfirm };   // osConfirm: the copilot's agent mode gates every mutating tool behind it
  // Real-OS chrome extras. Fed ONLY from data already in the browser (weather cache, the shell's
  // one status snapshot, recents) — opening the widgets panel costs the device nothing.
  SysUI = initSystemUI({ byId, WM, openFile,
    getStatusSnap: () => lastStatusSnap, getRecent: () => state.recent, fmtBytes: (b) => I18N.fmtBytes(b) });
  // wireChrome() painted the Action Center night-light tile BEFORE SysUI existed (always "off", even
  // with the saved veil already applied) — repaint it now that the truth is known.
  { const acN = document.getElementById('ac-night'); if (acN) acN.classList.toggle('active', !!(SysUI && SysUI.nightOn())); }
  // Reloaded while the hosting server holds the screen locked: the veil comes back before anything else is usable.
  import('./nucleo-host.js').then(({ default: Host }) => Host.session())
    .then((s) => { if (s && s.locked && SysUI) SysUI.lock(true); }).catch(() => {});
  import('./copilot.js').then((m) => { Copilot = m.initCopilot(OS_API); }).catch((e) => console.warn('[copilot] load failed', e));
  // System Notification Center: one surface for every source (calendar, ANIMA, system, …).
  import('./notify.js').then((m) => { Notify = m.initNotify(OS_API); window.Notify = Notify; }).catch((e) => console.warn('[notify] load failed', e));
  import('./ambient.js').then((m) => {
    Ambient = m.initAmbient({
      emit: (n) => { if (Notify) Notify.emit(n); },
      readJSON: (p) => fs.readJSON(p, null).catch(() => null),
      getStatusSnap: () => lastStatusSnap,
    });
  }).catch((e) => console.warn('[ambient] load failed', e));
  // A notification whose action is "anima:<query>" asks the copilot when clicked.
  document.addEventListener('nucleo:anima-ask', (e) => { if (Copilot && e.detail && e.detail.q) Copilot.ask(e.detail.q); });
  // Inject the same handlers into each app window so shortcuts work over apps too.
  WM.setOnFrameLoad((frame) => {
    try { frame.contentWindow.addEventListener('keydown', osKeydown); frame.contentWindow.addEventListener('keyup', osKeyup); } catch {}   // cross-origin (external links) → skip
    // Same net inside the app: an app crashing is the case the user actually meets.
    try { const w = WM.list().find((x) => x.el.querySelector('iframe') === frame); wireFaults(frame.contentWindow, (w && w.app && appName(w.app)) || 'app'); } catch {}
    injectGlobalTheme(frame.contentDocument);
    // Hand the freshly-opened app the last /api/status snapshot right away, so embedded apps that
    // ride the shell's broadcast (Settings, System Monitor) paint at once instead of waiting out
    // the next 15 s poll — zero extra device traffic.
    if (lastStatusSnap && curatedFrames().includes(frame)) try { frame.contentWindow.postMessage({ t: 'status.snapshot', d: lastStatusSnap }, '*'); } catch {}
  });
  // NOTE: desktop rubber-band selection is wired once by wireMarquee() (called from wireChrome).
  // A second marquee handler here would double-bind #desktop and fight the first one.
}

let needSeed = false;            // true when the device had no state yet → seed it
async function loadUiState() {
  // Hold the store shut for the DURATION of the read, not just after it fails. The desktop becomes
  // interactive ~600 ms into boot while these loads can take ~20 s on a contended device, and every
  // window move fires saveSession(): the destructive write this guard exists to stop could still land
  // in that gap. Pessimistic by default; opened only once we know what is actually on the device.
  roStores.add(UI_STATE_PATH);
  const r = await loadState(UI_STATE_PATH);
  if (r.state !== 'unreachable') roStores.delete(UI_STATE_PATH);
  if (r.state === 'found') return { ...UI_DEFAULTS, ...r.data };
  if (r.state === 'absent') { needSeed = true; return migrateLegacy(); }   // first run: lift any localStorage value onto the device
  // UNREACHABLE. We do not know what the user had, so we must not decide they had nothing: seeding
  // here (the old behaviour) wrote the factory desktop straight over a real ui-state.json. Render the
  // defaults for this session, keep needSeed false, and lock the store.
  markReadOnly(UI_STATE_PATH);
  return { ...UI_DEFAULTS };
}
function migrateLegacy() {
  const legacy = (k, d) => { try { return JSON.parse(localStorage.getItem(k)) ?? d; } catch { return d; } };
  const s = { pins: legacy('nucleo.pins', UI_DEFAULTS.pins), wallpaper: legacy('nucleo.wallpaper', UI_DEFAULTS.wallpaper) };
  localStorage.removeItem('nucleo.pins'); localStorage.removeItem('nucleo.wallpaper');
  return s;
}

let saveTimer = null, lastSaved = '';
// uiSaveInFlight counts local ui-state saves that are scheduled or being written. While one is, an
// fs.changed echo can only describe an OLDER state of ours, so syncUiState() must not adopt it: doing so
// reverted the user's second change (drag icon A, drag icon B quickly → the echo of A undid B, and A was
// then written over B).
let uiSaveInFlight = 0;
function saveUiState() {
  const body = JSON.stringify({ pins: state.pins, wallpaper: state.wallpaper, desktop: state.desktop, startPins: state.startPins, startv: 1, recent: state.recent, recoCollapsed: state.recoCollapsed, iconSize: state.iconSize, autoArrange: state.autoArrange, seenApps: state.seenApps, appCats: state.appCats, wpv: DEFAULT_WALLPAPER.type === 'console' ? 2 : undefined });   // wpv: versione del modello dello sfondo (vedi la migrazione al boot); only where that migration exists — undefined is dropped by JSON
  lastSaved = body;              // remember our own write so we can ignore its echo
  if (!saveTimer) uiSaveInFlight++;
  clearTimeout(saveTimer);
  saveTimer = setTimeout(() => {
    saveTimer = null;
    saveConfig(UI_STATE_PATH, body).finally(() => { uiSaveInFlight = Math.max(0, uiSaveInFlight - 1); });
  }, 400);
}

// A fresh desktop: the few things everyone needs first. Every other app is in Start and the Store.
// No `label`: an app icon without one shows appName(), so it follows the UI language.
const DESKTOP_START = ['file-commander', 'recycle-bin', 'anima', 'help'];
// Always on the desktop, never removed from it: where deleted files go has to be findable.
const DESKTOP_FIXED = new Set(['recycle-bin']);
const isFixed = (item) => !!item && item.type === 'app' && DESKTOP_FIXED.has(item.target);
function ensureFixedIcons() {
  let added = false;
  for (const id of DESKTOP_FIXED) {
    if (byId(id) && !state.desktop.some((it) => it.type === 'app' && it.target === id)) {
      state.desktop.push({ uid: 'app-' + id, type: 'app', target: id }); added = true;
    }
  }
  return added;
}
function seedDesktop() {
  return DESKTOP_START.filter((id) => byId(id)).map((id) => ({ uid: 'app-' + id, type: 'app', target: id }));
}
// An app installed AFTER the desktop was set up gets an icon, once. `seenApps` remembers which apps the desktop has
// already met, so an icon the user removed stays removed. A desktop saved before `seenApps` existed starts by knowing
// every app installed now: it keeps exactly what it shows. Returns true if the state changed.
function addMissingAppIcons() {
  const ids = state.apps.map((a) => a.id);
  if (!Array.isArray(state.seenApps)) { state.seenApps = ids; return true; }
  const seen = new Set(state.seenApps);
  const have = new Set(state.desktop.filter((it) => it.type === 'app').map((it) => it.target));
  let changed = false;
  for (const id of ids) {
    if (seen.has(id)) continue;
    seen.add(id); changed = true;
    if (!have.has(id)) state.desktop.push({ uid: 'app-' + id, type: 'app', target: id });
  }
  if (changed) state.seenApps = [...seen];
  return changed;
}
// Another client changed the shared UI state: reload and re-render (skip our own echo).
// NOTE: this is the ONLY path that can lift a read-only store after a bad boot. Without the delete
// below, a shell that booted while the device was busy saved nothing for the rest of the session —
// silently, long after the 9-second toast had gone.
async function syncUiState() {
  try {
    const body = await fs.readText(UI_STATE_PATH);
    if (body == null) return;
    if (body === lastSaved) return;
    if (uiSaveInFlight > 0 || cfgPending.has(UI_STATE_PATH)) return;   // an echo of an older write of ours
    const s = { ...UI_DEFAULTS, ...JSON.parse(body) };
    roStores.delete(UI_STATE_PATH);   // we just read the real thing: the store is trustworthy again
    state.pins = s.pins;
    state.startPins = Array.isArray(s.startPins) ? s.startPins : startPinsSeed();
    state.recent = Array.isArray(s.recent) ? s.recent : [];
    state.recoCollapsed = !!s.recoCollapsed;
    state.appCats = cleanAppCats(s.appCats);
    if (s.iconSize === 'sm' || s.iconSize === 'md' || s.iconSize === 'lg') state.iconSize = s.iconSize;
    state.autoArrange = !!s.autoArrange;
    state.desktop = Array.isArray(s.desktop) ? s.desktop : seedDesktop();
    if (Array.isArray(s.seenApps)) state.seenApps = s.seenApps;
    ensureFixedIcons();
    // Compare by value: the wallpaper is a descriptor object now, so === would always differ and
    // needlessly re-apply. Only repaint when another client actually changed it.
    if (JSON.stringify(s.wallpaper) !== JSON.stringify(state.wallpaper)) { state.wallpaper = s.wallpaper; applyWallpaper(s.wallpaper); }
    applyIconSize();
    renderDesktop();
    renderStartMenu();
    renderTaskbar();
  } catch {}
}
const byId = (id) => state.apps.find((a) => a.id === id);
const fmtSize = (b) => (!b ? '—' : b >= 1e9 ? (b / 1e9).toFixed(1) + ' GB' : (b / 1e6).toFixed(0) + ' MB');

const sleep = (ms) => new Promise((res) => setTimeout(res, ms));
const _bootT0 = Date.now();
// The OS language as this browser had it BEFORE any app window opened: the Settings app rewrites 'anima.lang'
// when it opens, and the settings-language migration (migrations.js) needs what the user actually had.
const bootLang = (() => { try { return localStorage.getItem('anima.lang') || ''; } catch { return ''; } })();
let pairedOk = false;            // ensurePaired() really reached the device (paired, or pairing not required)
function bootLog(...a) { try { console.info('[boot +' + (Date.now() - _bootT0) + 'ms]', ...a); } catch {} }

// Resilient boot/data fetch — policy lives in ./boot-fetch.js (unit-tested in tests/suite/shell-boot-fetch.test.mjs):
// retries 503/502/504 + timeouts + network errors with backoff so the flood-prone single-task device still
// serves /api/apps etc.; 4xx fails fast. Wired here with the real browser deps.
const fetchJSON = makeFetchJSON({
  fetch: (...a) => fetch(...a),
  sleep,
  log: bootLog,
  AbortSignal: (typeof AbortSignal !== 'undefined' ? AbortSignal : null),
});

// Stores whose load came back UNREACHABLE. A store in here is READ-ONLY for the rest of the session:
// we could not read the user's real state, so we must never write over it. Nothing is destroyed — a
// reload with the device present brings everything back.
const roStores = new Set();
const loadState = makeLoadState(fetchJSON);
let roNotified = false;
// Put a store into read-only mode and say so — once, plainly. The session keeps working; it just
// will not persist. Silence here would be the worst option: the user would think it saved.
function markReadOnly(path) {
  roStores.add(path);
  bootLog('READ-ONLY store (device unreachable, nothing will be overwritten):', path);
  if (roNotified) return;
  roNotified = true;
  setTimeout(() => { try { showToast(t('state_readonly'), '🔒', 'error', 9000); } catch {} }, 2000);
}

// ===== pairing gate =====
// The device requires pairing before it will serve user data (files, OTA, live events).
// We ask /api/auth/status first; if this browser isn't paired yet, block the OS behind a
// full-screen overlay until the user types the 6-digit code shown on the device screen.
// On success the device remembers this browser — an HttpOnly session cookie (Cardputer, P4) or this
// client's IP for 90 days (Handheld) — so every later request, including from app iframes and the
// WebSocket, is authenticated automatically.
// Two status dialects: {required, paired} (Cardputer, P4) and {auth:"pin"|"open", paired} (Handheld).
const pairingRequired = (st) => !!st && (!!st.required || st.auth === 'pin');
// Only a device that can read the PIN aloud on its own speaker (pairing.speak) shows the button.
let pairCanSpeak = false;
async function ensurePaired() {
  let st;
  // The pairing probe must actually SUCCEED to gate the OS. A single 4 s timeout under boot-load used to
  // skip pairing SILENTLY — leaving the browser unpaired, so the live /ws handshake was rejected (401)
  // and the client never attached. Retry it like the other boot fetches (spaced backoff) so the PIN
  // overlay reliably appears; only fall through unpaired (degraded, no /ws) if the device is genuinely
  // unreachable after several attempts.
  try { st = await fetchJSON('/api/auth/status', { tries: 5, timeout: 4000 }); }
  catch { bootLog('auth/status unreachable after retries — booting unpaired (degraded, no /ws)'); return false; }
  if (await accountGate(st)) return true;
  pairCanSpeak = await Caps.has('pairing.speak').catch(() => false);
  if (!pairingRequired(st) || st.paired) { bootLog('pairing: required=' + pairingRequired(st) + ' paired=' + !!st.paired); return true; }
  bootLog('pairing required → showing PIN overlay');
  await showPairing();
  return true;
}
// Accounts (users.multi, docs/multiuser.md): the device asks for a name and a password, not a PIN. Signed in:
// make this browser's state that person's (a different person → the page reloads with their state). Not
// signed in, or a password to change first: the sign-in sheet. False on a device without accounts.
// Loaded only then: a single-user device (a Cardputer with a few sockets) pays nothing at boot.
async function accountGate(st) {
  if (!st || !st.multi) return false;
  if (!st.paired || (st.user && st.user.must_change)) {
    bootLog('accounts: sign-in'); hideBootScreen();
    const { pairDialog } = await import('./nucleo-pair.js');
    await pairDialog();
    return true;
  }
  const { default: User } = await import('./nucleo-user.js');
  if (await User.switchTo(st.user.id)) location.reload();
  return true;
}
// The gate after a refusal (a 401 on the live socket): the account sheet or the PIN overlay.
async function showGate() {
  let st = null;
  try { st = await (await fetch('/api/auth/status', { cache: 'no-store' })).json(); } catch {}
  if (!(await accountGate(st))) await showPairing();
}
// showPairing is called from boot AND from onWsClosed on a 401/403 (or recheckPairing). Bind the form
// ONCE and only swap the pending resolver: re-binding submit on the second call fired two POST /api/pair
// per Enter — double load on a 4-socket device and two attempts burned against the 429 lockout.
// One overlay at a time: a second call while it is up shares the SAME promise, so an earlier caller's
// resolver is never overwritten and left hanging.
let pairWired = false, pairResolve = null, pairingShown = null;
function showPairing() {
  if (pairingShown) return pairingShown;
  pairingShown = new Promise((resolve) => {
    const ov = document.getElementById('pair-overlay');
    const form = document.getElementById('pair-form');
    const pin = document.getElementById('pair-pin');
    const msg = document.getElementById('pair-msg');
    const btn = document.getElementById('pair-submit');
    // Defensive: if the pairing markup is missing (e.g. a stale cached index.html during a SW
    // update), don't throw — resolve so boot proceeds instead of hanging on the splash forever.
    if (!ov || !form || !pin || !btn) { resolve(); return; }
    pairResolve = resolve;
    ov.classList.remove('hidden');
    hideBootScreen();   // the PIN gate must sit ABOVE the splash (z 999999), not wait out the 8s failsafe
    pin.value = ''; msg.textContent = ''; btn.disabled = false; pin.focus();
    const speakBtn = document.getElementById('pair-speak');
    if (speakBtn) speakBtn.hidden = !pairCanSpeak;
    if (pairWired) return;
    pairWired = true;
    // Handheld only (the button exists only in its markup): the device reads the PIN aloud through its
    // own speaker — only someone physically holding it can hear the code.
    const speak = document.getElementById('pair-speak');
    if (speak) speak.addEventListener('click', () => { fetch('/api/pair/speak', { method: 'POST' }).catch(() => {}); });
    pin.addEventListener('input', () => { pin.value = pin.value.replace(/\D/g, '').slice(0, 6); msg.textContent = ''; });
    form.addEventListener('submit', async (e) => {
      e.preventDefault();
      if (pin.value.length !== 6) { msg.textContent = t('pair_need_digits'); return; }
      btn.disabled = true; msg.textContent = '';
      let r;
      try { r = await fetch('/api/pair', { method: 'POST', headers: { 'content-type': 'application/json' }, body: JSON.stringify({ pin: pin.value }) }); }
      catch { msg.textContent = t('pair_net_error'); btn.disabled = false; return; }
      if (r.ok) {   // paired (cookie or IP allow-list); proceed — settle whichever call is currently waiting
        ov.classList.add('hidden'); btn.disabled = false;
        const res = pairResolve; pairResolve = null; if (res) res();
        return;
      }
      let body = {}; try { body = await r.json(); } catch {}
      msg.textContent = r.status === 429 || body.locked ? t('pair_locked') : t('pair_wrong');
      pin.value = ''; pin.focus(); btn.disabled = false;
    });
  }).finally(() => { pairingShown = null; });
  return pairingShown;
}

// Pairing lost WHILE the desktop is open, on an edition whose /api/diag cannot tell us (see
// onWsClosed): the PIN was switched on at the console, the 90 days ran out, or the DHCP lease moved
// this browser to another IP (Handheld pairing is per IP). Every read now answers 401 and the apps
// would just look broken, so a socket drop is the moment to ask. Throttled: a plain network hiccup
// costs one cheap status read per 20 s, never a storm.
let pairCheckAt = 0;
async function recheckPairing() {
  const now = Date.now();
  if (pairingShown || now - pairCheckAt < 20000) return;
  pairCheckAt = now;
  let st;
  try { st = await (await fetch('/api/auth/status', { cache: 'no-store' })).json(); } catch { return; }
  if (st && st.multi) {
    if (st.paired && !(st.user && st.user.must_change)) return;
    bootLog('session lost mid-session → sign-in');
    await accountGate(st);
  } else {
    pairCanSpeak = await Caps.has('pairing.speak').catch(() => false);
    if (!pairingRequired(st) || st.paired) return;
    bootLog('pairing lost mid-session → showing PIN overlay');
    await showPairing();
  }
  // Paired again: reattach the live socket now instead of after the backed-off timer, and reload
  // the device-held desktop state that the refused reads could not fetch.
  if (wsTimer) { clearTimeout(wsTimer); wsTimer = null; }
  wsBackoff = 3000;
  connectWS();
  syncUiState();
  doRefreshStatus();
}

function hideBootScreen() { const bs = document.getElementById('boot-screen'); if (bs) bs.classList.add('hidden'); }

// The desktop breakpoint, in JS, kept deliberately in step with style.css:575 (max-width:768px).
// EXACTLY the complement of style.css's `max-width: 768px`. `min-width: 769px` left a dead zone at
// fractional widths (768.5 matches neither), where the CSS hid the desktop while the JS still thought
// it had one — and paid for /ws, polling and the SD crawl to show a "coming soon" card.
const mqDesktop = (typeof matchMedia === 'function') ? matchMedia('not all and (max-width: 768px)') : { matches: true };
let desktopStarted = false;
let restartedOnce = false;   // a desktop that came BACK must not re-run onboarding or the session restore
// Stop everything that costs the device. Used when the viewport drops below the desktop breakpoint:
// the desktop is hidden, so the socket and the pollers have nothing to serve.
function stopStatusPolling() {
  clearTimeout(_statusTimer); _statusTimer = null;
  clearTimeout(_statusTick); _statusTick = null;
}
// Declared permissions are NOT in /api/apps — the firmware streams only id/name/route/icon/enabled
// (nucleo_httpd.c) to keep each app object ~200 bytes on an 18 KB heap — so read them from the
// registry, which on the device IS the file /api/apps is served from. wm.allowAttr() turns them into
// a real Feature Policy on each app's iframe.
// WHERE this runs matters more than it looks: putting it in boot()'s critical path added a request
// to the exact moment the 4-socket device is most contended, and it pushed the ui-state read past its
// timeout — the shell then declared the device unreachable and made the desktop read-only. Measured,
// not theorised. Here it runs after the desktop has painted and before the first window opens, which
// is the only ordering constraint that actually exists. On a phone it never runs at all.
//
// The same read decides PROVENANCE, fail-closed (wm.js isSandboxed): every app starts 'pending' (its window
// waits, frameless), and only the registry — or, when it is unreadable or silent about an app, the list of
// apps shipped with the OS (app-catalog.json, generated from the repo registry) — can make it 'trusted'.
// Anything else runs sandboxed. It used to be the other way round: a registry read that failed or timed
// out (swallowed), or an app published a moment ago, left created_by unset and the agent's app opened
// with the shell's origin — cookie, /api/*, key vault.
//
// A failed read decides NOTHING. If neither the registry nor the shipped list can be read, an undecided app
// stays 'pending' (its window waits) and the reads are retried with backoff — v149 settled every app,
// Settings and File Commander included, as 'sandbox' for the whole session after one bad boot. And when only
// the registry is unreadable (an app refresh during a busy moment), only apps still 'pending' are decided:
// an app the registry already vouched for keeps its decision — demoting it swapped the record of an open,
// trusted window and the router then dropped every message it sent.
let builtinIds = null;   // Set of app ids shipped with the OS, once read
async function loadBuiltinIds() {
  if (builtinIds) return builtinIds;
  try {
    const cat = await fetchJSON('/app-catalog.json', { tries: 3, timeout: 4000 });
    if (!cat || typeof cat.apps !== 'object' || !cat.apps) throw new Error('no apps map');
    builtinIds = new Set(Object.keys(cat.apps));
    catalogCats = Object.fromEntries(Object.entries(cat.apps).map(([id, v]) => [id, v && v.category]));
    return builtinIds;
  } catch (e) {
    console.warn('[shell] built-in app list unreadable → apps only it could vouch for wait:', (e && e.message) || e);
    return null;          // unknown — not cached: the next pass tries again
  }
}
// Retry schedule while some app's provenance is still undecided: 2 s, 4 s … 60 s, then every 60 s.
const TRUST_RETRY_MS = [2000, 4000, 8000, 16000, 32000, 60000];
let trustRetryTimer = null, trustRetryStep = 0;
function scheduleTrustRetry() {
  if (trustRetryTimer) return;
  const ms = TRUST_RETRY_MS[Math.min(trustRetryStep++, TRUST_RETRY_MS.length - 1)];
  trustRetryTimer = setTimeout(retryTrustNow, ms);
}
function retryTrustNow() {
  clearTimeout(trustRetryTimer); trustRetryTimer = null;
  permsReady = null; beginLoadAppPermissions();
}
async function loadAppPermissions() {
  let installed = null;   // the registry's app list, or null when it could not be read
  try {
    const reg = await fs.readJSON('/system/registry/apps.json', null);   // unreadable throws: provenance stays undecided
    if (!reg || !Array.isArray(reg.installed)) throw new Error('no installed[] list');
    installed = reg.installed;
  } catch (e) {
    // Permissions: keep what each app had (the permissive default if never read) rather than mute
    // dictation/recorder/ANIMA on a blip. Provenance: NOT permissive — see above.
    console.warn('[shell] registry unreadable → feature policy unchanged; provenance only for undecided apps:', (e && e.message) || e);
  }
  // created_by travels with the permissions: it is what decides whether the app gets an origin at all.
  const byIdReg = new Map((installed || []).filter((a) => a && a.id).map((a) => [a.id, a]));
  const decided = (a) => a.trust === 'trusted' || a.trust === 'sandbox';
  // Apps the shipped list must decide: the registry is silent about them, or unreadable and they are undecided.
  const askCatalog = (a) => !byIdReg.has(a.id) && a.created_by !== 'agent' && (installed || !decided(a));
  // A registry entry that names no author is a system app only if the OS shipped it: a device's own store wrote
  // its web apps there without saying so (Cardputer up to 0.8.10), and such an app must never get an origin.
  const unsigned = (e) => e && !e.created_by;
  const needBuiltin = state.apps.some((a) => askCatalog(a) || (a.store !== true && unsigned(byIdReg.get(a.id))));
  const builtin = needBuiltin ? await loadBuiltinIds() : null;
  let n = 0, boxed = 0, waiting = 0;
  for (const a of state.apps) {
    const e = byIdReg.get(a.id);
    if (a.store === true) {
      // Installed from the Store: never an origin, whatever its id. The id alone used to decide, and a store
      // app sharing an id with a built-in one (scoreboard, in the cloud build) got the built-in's trust.
      if (!Array.isArray(a.permissions)) a.permissions = [];
      a.trust = 'sandbox';
    } else if (e) {
      a.permissions = Array.isArray(e.permissions) ? e.permissions : [];
      if (e.created_by) a.created_by = e.created_by;
      a.trust = registryTrust(a.id, e, builtin);     // only the OS's own entries are trusted
      n++;
    } else if (a.created_by === 'agent') {
      a.trust = 'sandbox';
    } else if (askCatalog(a) && builtin) {
      a.trust = builtin.has(a.id) ? 'trusted' : 'sandbox';
    }
    // else: unchanged — an earlier decision stands, or the app stays 'pending' until a read succeeds
    if (a.trust === 'sandbox') boxed++;
    if (a.trust === 'pending') waiting++;
  }
  bootLog('permissions applied to ' + n + '/' + state.apps.length + ' app frames; sandboxed ' + boxed + (waiting ? '; ' + waiting + ' undecided → retrying' : ''));
  WM.settleTrust(byId);    // load the windows that were waiting for this answer
  if (waiting) scheduleTrustRetry(); else trustRetryStep = 0;
}
// Started as EARLY as the app list allows and awaited later, so the window in which a user-opened app
// could still get the permissive default is as small as we can make it without holding the boot screen
// hostage to one more device read. startDesktopServices() awaits this same promise.
let permsReady = null;
function beginLoadAppPermissions() { if (!permsReady) permsReady = loadAppPermissions(); return permsReady; }
// Everything that costs the DEVICE something. Split out of boot() so it can be skipped entirely
// when there is no desktop on screen, and started later if one appears.
async function startDesktopServices() {
  if (desktopStarted) return;
  desktopStarted = true;
  // The person's own apps join the list here, after the desktop painted (one small read, a 404 where there are
  // none) and before the session restore, which may reopen one of them.
  const [, mineChanged] = await Promise.all([beginLoadAppPermissions(), mergeMyApps()]);   // permissions MUST precede the first window: `allow` is fixed at navigation
  renderAfterMyApps(mineChanged);
  if (!restartedOnce) startMigrations();   // not awaited: browser-only steps now, device requests after a pause
  if (!restartedOnce) {
    // first boot: the welcome; the wizard may end by opening an app (the Store) once it is done
    // The language picked in the first step went out before any account existed (refused where the device has
    // accounts): saved again at the end, for the person now signed in, or Settings would show their OS in English.
    firstRun().catch((e) => console.warn('[onboarding] not run:', (e && e.message) || e));
    await restoreSession();                // bring back the windows that were open last time
  }
  bootLog('desktop up (apps=' + state.apps.length + ') — attaching live socket /ws…');
  // Passive release notifier: the BROWSER asks GitHub (the device never phones home), once a day,
  // and pings the Notification Center when a newer NucleoOS release exists. Loaded lazily on its
  // own delay so it never competes with the session restore or the SD crawl. See update-check.js.
  setTimeout(async () => {
    // Only the edition whose releases update-core.js reads, and only where firmware updates exist at all.
    try {
      const [core, ci] = await Promise.all([import('./update-core.js'), Caps.info()]);
      if (ci.edition !== core.UPDATE_EDITION || !ci.caps.includes('ota.firmware')) return;
    } catch { return; }
    import('./update-check.js').then((m) => { UpdateCtl = m.initUpdateCheck({
      getSnapVersion: () => (lastStatusSnap && lastStatusSnap.version) || '',
      getNotify: () => Notify,
      onState: renderUpdatePill,
    }); }).catch((e) => console.warn('[update] load failed', e));
  }, 15000);
  const _upPill = document.getElementById('tray-update');
  if (_upPill) {
    _upPill.addEventListener('click', openWhatsNew);
    _upPill.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); openWhatsNew(); } });
  }
  connectWS();
  // Warm the search index: instant from localStorage (if any), then revalidated against the
  // device. Repaint search results live whenever the index finishes (re)building.
  FsIndex.onUpdate(() => { if (searchActive()) refreshSearchView(); });
  FsIndex.init({ live: () => searchActive() });   // no crawl at boot: the first search warms it (fsindex.js)
  doRefreshStatus(); scheduleStatus();   // adaptive: pause-when-hidden + 15s→60s error backoff (see runStatus)
}
// The first-boot wizard (AI setup, install tutorial) is fetched only by a browser that may still have something to set
// up: one that went through it, on a device without accounts, has nothing, and on every later boot the device would
// serve ~22 KB (gzipped) for no one. Who never went through it gets it without asking the device anything first.
async function firstRun() {
  let done = false;
  try { done = localStorage.getItem('nucleo.onboarded') === '1'; } catch {}
  if (done && !(await Caps.has('users.multi').catch(() => false))) return;
  const { ensureOnboarding } = await import('./onboarding.js');
  await ensureOnboarding({ openApp: (id) => { const a = byId(id); if (a) WM.open(a); },
    onDone: () => postLangToDevice(I18N.lang) });
}
// Stored-state migrations (migrations.js, docs/migrations.md): once per page load, only after pairing really
// succeeded, never on the boot's critical path. The module is imported lazily (no request in the boot burst);
// localStorage-only steps run as soon as it arrives (the apps they serve only WRITE those keys on a user action,
// so an app opened a moment earlier loses nothing; the broker's kvSeed covers the kv side); the first device request
// (one read of migrations.json, then only what is pending) waits a few seconds, after the session restore.
let migrationsStarted = false;
const MIGRATIONS_DEVICE_DELAY_MS = 6000;
function startMigrations() {
  if (migrationsStarted || !pairedOk) return;
  migrationsStarted = true;
  import('./migrations.js').then((M) => M.runMigrations({
    isPaired: () => pairedOk,
    ctx: M.createContext({
      bootLang,
      kvSeed: appBroker && appBroker.kvSeed,
      beforeDevice: () => sleep(MIGRATIONS_DEVICE_DELAY_MS),
      onChange: (path) => { if (path.endsWith('/settings.json')) applySettingsFromDevice(); },
    }),
  })).then((r) => { if (r && (r.ran.length || r.failed.length)) bootLog('migrations:', JSON.stringify(r)); })
    .catch((e) => console.warn('[migrations] not run:', (e && e.message) || e));
}
// ---- "update available" taskbar pill + Start badge + What's-new sheet (state from update-check.js) ----
function renderUpdatePill(st) {
  upState = st || { available: false, tag: '', level: 'info', notes: '', url: '' };
  const sec = !!(st && st.level === 'warn');
  const pill = document.getElementById('tray-update');
  if (pill) {
    pill.hidden = !(st && st.available);
    pill.classList.toggle('sec', sec);
    const tag = pill.querySelector('.tu-tag'); if (tag) tag.textContent = (st && st.available) ? st.tag : '';
  }
  const start = document.getElementById('start-btn');
  if (start) { start.classList.toggle('has-update', !!(st && st.available)); start.classList.toggle('sec', sec); }
  maybeAutoUpdate(st);
}

// Auto-update (opt-in, default OFF; nucleo.update.auto === '1'): when a new release is available, offer a
// CANCELLABLE countdown, then hand the tag to Settings ▸ Updates which runs the normal, rollback-aware
// install. Offered ONCE per tag (autotried) so it never nags. The firmware's own rollback is the safety net.
function maybeAutoUpdate(st) {
  try {
    if (!st || !st.available) return;
    if (localStorage.getItem('nucleo.update.auto') !== '1') return;
    if (localStorage.getItem('nucleo.update.autotried') === st.tag) return;
    localStorage.setItem('nucleo.update.autotried', st.tag);
  } catch { return; }
  runAutoCountdown(st);
}

async function runAutoCountdown(st) {
  let secs = 30;
  const body = '<p id="up-auto-line">' + escapeHtml(t('up_auto_count', { tag: st.tag, s: secs })) + '</p>';
  const p = osModal({ title: t('up_auto_title'), glyph: '⬆️', bodyHTML: body, okText: t('up_auto_go'), cancelText: t('up_auto_cancel') });
  const tick = setInterval(() => {
    secs--;
    const e = document.getElementById('up-auto-line');
    if (e) e.textContent = t('up_auto_count', { tag: st.tag, s: Math.max(0, secs) });
    if (secs <= 0) { clearInterval(tick); const ok = document.querySelector('#os-modal-scrim [data-act="ok"]'); if (ok) ok.click(); }
  }, 1000);
  let r = null; try { r = await p; } finally { clearInterval(tick); }
  if (r === true) { try { localStorage.setItem('nucleo.update.autostart', st.tag); } catch {} openUpdatesTab(); }
}

// Remote release notes (a GitHub release body) are UNTRUSTED: escape every line FIRST, then add a little
// inert structure (headings, bullets). No unescaped remote text ever reaches innerHTML.
function renderUpdateNotes(raw) {
  const lines = String(raw || '').split(/\r?\n/).slice(0, 60);
  const out = [];
  for (let ln of lines) {
    ln = ln.replace(/\s+$/, '');
    if (!ln) { out.push('<div style="height:5px"></div>'); continue; }
    const h = ln.match(/^#{1,3}\s+(.*)$/);
    if (h) { out.push('<div class="h">' + escapeHtml(h[1]) + '</div>'); continue; }
    const li = ln.match(/^\s*[-*]\s+(.*)$/);
    if (li) { out.push('<div class="li">• ' + escapeHtml(li[1]) + '</div>'); continue; }
    out.push('<div>' + escapeHtml(ln) + '</div>');
  }
  return out.join('') || ('<div>' + escapeHtml(t('up_no_notes')) + '</div>');
}

function openUpdatesTab() {
  try { localStorage.setItem('nucleo.settings.tab', 'updates'); } catch {}
  const a = byId('settings'); if (a && WM) WM.open(a);
  try {
    const w = WM.list().find((x) => x.app && x.app.id === 'settings');
    const f = w && w.el.querySelector('iframe');
    if (f) f.contentWindow.postMessage({ t: 'settings.tab', d: 'updates' }, '*');
  } catch {}
}

// The SD content (this web OS, its apps, the capability table) was updated under this page, by the device itself: the
// firmware version did not move, but the page still runs the old code. Forget what the old card said and offer to
// reload; never by itself, the user may have unsaved work in a window.
let sdCardSeen = '';
async function sdContentChanged(sdc) {
  const card = sdc && typeof sdc.card === 'string' && sdc.status === 5 ? sdc.card : '';   // 5 = complete
  if (!card) { if (!sdCardSeen && sdc && typeof sdc.card === 'string') sdCardSeen = sdc.card || '-'; return; }
  const before = sdCardSeen;
  sdCardSeen = card;
  if (!before || before === card) return;
  Caps.reset();
  if (await osModal({ title: t('sd_updated_title'), bodyHTML: '<p>' + escapeHtml(t('sd_updated_body', { v: card })) + '</p>', okText: t('sd_updated_go'), cancelText: t('sd_updated_later') }) === true) location.reload();
}

async function openWhatsNew() {
  const st = upState; if (!st || !st.available) return;
  const sec = st.level === 'warn';
  const body =
    '<div class="us-ver">' + (sec ? '<span class="us-sec">' + escapeHtml(t('up_sec_badge')) + '</span>' : '') +
      escapeHtml(t('up_ready', { tag: st.tag })) + '</div>' +
    '<div class="us-notes">' + renderUpdateNotes(st.notes) + '</div>' +
    '<button class="us-skip" id="up-skip-link">' + escapeHtml(t('up_skip')) + '</button>';
  let skipped = false;
  const p = osModal({ title: t('up_whatsnew'), glyph: '⬆️', bodyHTML: body, okText: t('up_update_now'), cancelText: t('up_later') });
  const sk = document.getElementById('up-skip-link');
  if (sk) sk.onclick = () => { skipped = true; const c = document.querySelector('#os-modal-scrim [data-act="cancel"]'); if (c) c.click(); };
  const r = await p;
  if (skipped) { if (UpdateCtl) UpdateCtl.skip(st.tag, (lastStatusSnap && lastStatusSnap.version) || ''); return; }
  if (r === true) openUpdatesTab();
}

function onViewportChange(e) {
  if (e.matches) {
    if (desktopStarted) return;
    bootLog('viewport reached desktop size → starting the deferred services now');
    startDesktopServices();
    return;
  }
  // Shrunk below the breakpoint: the desktop is hidden, so everything that costs the DEVICE stops.
  // Windows are left alone — they carry unsaved work, and they cost nothing while nothing polls.
  if (!desktopStarted) return;
  bootLog('viewport below the desktop breakpoint → releasing the socket and pausing the pollers');
  try { if (wsSock) { const s = wsSock; wsSock = null; s.close(); } } catch {}
  if (wsTimer) { clearTimeout(wsTimer); wsTimer = null; }
  stopStatusPolling();
  desktopStarted = false;            // so a return to desktop size starts them again
  restartedOnce = true;              // ...but never re-runs onboarding or the session restore
}
async function boot() {
  // The splash must never be a dead end: even if a fetch hangs forever (no reject, just no
  // response) this failsafe reveals the UI. The happy path clears it in the finally below.
  const bootFailsafe = setTimeout(hideBootScreen, 8000);
  try {
  applyCachedTheme();                            // paint the last-known theme instantly (offline/WASM-safe, no flash)
  // Load the active language and paint the static chrome ([data-i18n] in index.html) before anything
  // is shown — including the pairing overlay. Re-render the imperatively-built surfaces (Start menu,
  // taskbar, tray) whenever the OS language changes live (from Settings, any window).
  await I18N.init('shell');
  I18N.onChange(() => {
    pushAppEvent(brokerEvent('lang', { lang: I18N.lang }));   // apps without an origin cannot hear the storage event
    try { WM.relabel(); renderDesktop(); renderStartMenu(); renderTaskbar(); setWsBadge(wsState); if (searchActive()) refreshSearchView(); } catch {}
    try { renderLinkBanner(); if (lastStatusSnap) refreshStatus(); } catch {}   // banner + tray texts follow the language live
  });
  bootLog('boot start — checking pairing…');
  pairedOk = await ensurePaired();               // block until this browser is paired with the device
  bootLog('pairing ok — loading /api/apps…');
  try {
    const d = await fetchJSON('/api/apps');
    state.apps = d.apps.filter((a) => a && a.enabled && a.runtime !== 'service').map(sanitizeApp).filter(Boolean).map((a) => ({ ...a, glyph: glyph(a), trust: 'pending' }));
    bootLog('apps loaded:', state.apps.length);
  } catch (e) {
    bootLog('apps FAILED after retries → using mock set', e && (e.message || e));
    state.apps = MOCK.map((a) => ({ ...a, glyph: glyph(a), trust: 'pending' }));
  }
  beginLoadAppPermissions();               // fire now; startDesktopServices awaits the same promise
  try {
    const loadedAssoc = await fetchJSON('/api/associations');
    if (loadedAssoc && loadedAssoc.default_open) {
      state.assoc.default_open = { ...state.assoc.default_open, ...loadedAssoc.default_open };
      if (loadedAssoc.fallback) state.assoc.fallback = loadedAssoc.fallback;
    }
  } catch {}
  const ui = await loadUiState();          // pins + wallpaper come from the device, not the browser
  state.pins = ui.pins; state.wallpaper = ui.wallpaper;
  // Una volta sola (wpv 2): chi aveva ancora il VECCHIO predefinito - il gradiente
  // blu, salvato come se fosse una scelta - passa allo sfondo della console. Chi ne
  // aveva scelto un altro lo tiene. Only where the console wallpaper IS the default (Handheld overlay):
  // with the shared gradient default this is inert and nothing is rewritten.
  if (DEFAULT_WALLPAPER.type === 'console' && (ui.wpv | 0) < 2) {
    const w = normalizeWallpaper(state.wallpaper);
    if (w.type === 'gradient' && w.gradient === GRADIENT_WALLPAPER.gradient) state.wallpaper = { type: 'console' };
    needSeed = true;                       // salva subito, con wpv: 2
  }
  // Start-menu pins: saved arrangement, or seed one-per-app on a fresh device (like Windows 11).
  state.startPins = Array.isArray(ui.startPins) ? ui.startPins.filter((id) => byId(id)) : startPinsSeed();
  // Before the curated grid every installed app was pinned: a grid nobody chose. Such a list (all apps, never
  // changed) becomes the curated one, once; a grid the person did shape stays as it is.
  if (!ui.startv && state.startPins.length && state.apps.every((a) => state.startPins.includes(a.id))) {
    state.startPins = startPinsSeed(); needSeed = true;
  }
  if (!Array.isArray(ui.startPins)) needSeed = true;
  state.recent = Array.isArray(ui.recent) ? ui.recent : [];
  state.recoCollapsed = !!ui.recoCollapsed;
  state.appCats = cleanAppCats(ui.appCats);
  if (ui.iconSize === 'sm' || ui.iconSize === 'md' || ui.iconSize === 'lg') state.iconSize = ui.iconSize;
  state.autoArrange = !!ui.autoArrange;
  applyIconSize();                               // size the grid before the first desktop render
  // Desktop shortcuts: use the saved arrangement, or seed one-per-app on a fresh device.
  state.desktop = Array.isArray(ui.desktop) ? ui.desktop : seedDesktop();
  if (!Array.isArray(ui.desktop)) needSeed = true;
  state.seenApps = Array.isArray(ui.seenApps) ? ui.seenApps : null;
  if (addMissingAppIcons()) needSeed = true;     // an icon for apps installed since the last time, once
  if (ensureFixedIcons()) needSeed = true;       // the Recycle Bin is always there
  if (await reconcileDesktopFolder()) needSeed = true;   // mirror the real /data/Desktop folder onto the desktop
  // Window changes (open/close/move/resize/min/max/snap/focus) update the taskbar AND get
  // remembered by the device, so the session is restored on the next load. Each change also
  // folds the current geometry into winGeom (synchronously, so it's captured even right
  // before a close) — that map is what gives apps a persistent window size across closes.
  WM.setGeomProvider((id) => { const g = winGeom[id]; return g ? { ...g, min: false } : null; });
  WM.setOnChange(() => {
    renderTaskbar();
    for (const w of WM.serialize()) winGeom[w.id] = { x: w.x, y: w.y, w: w.w, h: w.h, max: w.max, snap: w.snap };
    if (installScrim) checkInstallGone();        // installer window closed/crashed → never leave the OS blocked
    saveSession();
  });
  // The session store must be SHUT from the moment the desktop can be clicked. WM.setOnChange below
  // arms saveSession(), but restoreSession() now runs inside startDesktopServices(), behind an await:
  // any window opened in that gap wrote an empty session over the real one BEFORE it had been read.
  // restoreSession() reopens the store once it knows what is actually on the device.
  roStores.add(SESSION_PATH);
  renderDesktop();
  renderStartMenu();
  renderTaskbar();
  initGames();                             // "Continua" nella barra, pannello giochi, recenti in Start
  wireChrome();
  wireMessages();
  wireFileDrop();                          // Drag & Drop files from the PC → the device's storage
  initOS();                                // OS-wide clipboard + keyboard shortcuts
  applyWallpaper(state.wallpaper);
  try { applyBrightness(localStorage.getItem('nucleo.brightness') || 100); } catch {}
  try { applyEco(localStorage.getItem('nucleo.eco') === '1'); } catch {}
  if (needSeed) saveUiState();             // device had nothing yet → persist current state onto it
  applySettingsFromDevice();               // theme + device name are authoritative on the device too
  tickClock(); setInterval(tickClock, 10000);   // pure browser clock: costs the device nothing
  // Below the desktop breakpoint the shell paints #mobile-placeholder and hides the desktop, the
  // windows, the taskbar and the Start menu (style.css). Yet boot() used to do ALL the expensive work
  // regardless: restore the session — which OPENS EVERY APP IFRAME into a display:none container —
  // open /ws, crawl the SD (up to ~600 /api/fs/list, fsindex.js) and poll /api/status every 15 s, on a
  // device with 4-6 sockets. A phone was not merely refused: it was the most expensive client the
  // Cardputer could have, and it got a "coming soon" card for the trouble. Defer all of it until
  // there is a desktop to paint, and pick it up if the viewport later grows (rotation, desktop mode).
  // Register the listener in BOTH directions, always: the deferral used to be one-way, so a tablet
  // rotated to portrait kept paying for the socket, the polling and the crawl while showing the
  // "coming soon" card. Now the cost follows the screen.
  if (mqDesktop.addEventListener) mqDesktop.addEventListener('change', onViewportChange);
  if (mqDesktop.matches) startDesktopServices();
  else bootLog('viewport below the desktop breakpoint → session/ws/index/polling deferred (device pays nothing)');
  } catch (e) {
    console.error('[boot] init error — revealing UI anyway:', e);
  } finally {
    clearTimeout(bootFailsafe);
    setTimeout(hideBootScreen, 600);
  }
}

// The person's own apps (nucleo-myapps.js): records built HERE from their index in the person's private folder, never
// from /api/apps, always without an origin (trust 'sandbox' from the start: nothing to wait for). Their window loads
// /local-app.html, which asks the broker for the app's page. A record whose id an installed app already uses is
// skipped: the prefix makes that impossible, and the system's apps would win anyway.
const MYAPP_ROUTE = new URL('./local-app.html', import.meta.url).pathname;
async function mergeMyApps() {
  let list = [];
  try { list = await MyApps.list(); } catch { list = []; }
  const others = state.apps.filter((a) => !a.local);
  const taken = new Set(others.map((a) => a.id));
  const mine = list.map((e) => MyApps.record(e, { route: MYAPP_ROUTE })).map((r) => {
    const s = r && sanitizeApp(r);
    return s && !taken.has(s.id) ? { ...s, local: true, created_by: 'agent', trust: 'sandbox', permissions: [], glyph: glyph(s) } : null;
  }).filter(Boolean);
  const before = state.apps.filter((a) => a.local).map((a) => a.id + '@' + a.version).join();
  state.apps = others.concat(mine);
  for (const a of mine) if (!state.startPins.includes(a.id)) state.startPins.push(a.id);
  return before !== mine.map((a) => a.id + '@' + a.version).join();
}
function renderAfterMyApps(changed) { if (changed) { try { renderStartMenu(); renderDesktop(); } catch {} } }

// Re-pull the installed-app list (after an over-the-air install/uninstall) and repaint the
// launcher surfaces that list apps. Desktop shortcuts are user-arranged, so we leave them be;
// the new app shows up in the Start menu and search right away.
async function refreshApps() {
  return (appsRefresh = refreshAppsNow().finally(() => { appsRefresh = null; }));
}
let appsRefresh = null;              // the refresh in flight: an open-app for an app it brings waits for it
async function refreshAppsNow() {
  if (OpenWith) OpenWith.invalidate();   // a Store app installed or removed: its file types come and go with it
  try {
    const d = await fetchJSON('/api/apps');
    if (!d || !Array.isArray(d.apps)) return;
    // /api/apps carries no permissions (the firmware streams only id/name/route/icon/enabled), so a
    // naive rebuild dropped them for EVERY app and silently reverted allowAttr to the permissive
    // default — right after an install, which is exactly when a new, unvetted app appears.
    const prevPerms = new Map(state.apps.map((a) => [a.id, { p: a.permissions, c: a.created_by, t: a.trust }]));
    state.apps = d.apps.filter((a) => a && a.enabled && a.runtime !== 'service').map(sanitizeApp).filter(Boolean).map((a) => {
      const app = { ...a, glyph: glyph(a), trust: 'pending' };   // a NEW app waits for the registry re-read below
      const prev = prevPerms.get(a.id);
      if (prev && Array.isArray(prev.p)) app.permissions = prev.p;
      if (prev && prev.c) app.created_by = prev.c;
      if (prev && prev.t && !a.store) app.trust = prev.t;
      if (a.store === true) app.trust = 'sandbox';               // a Store app is never trusted, not even for a moment
      return app;
    });
    await mergeMyApps();                           // the person's own apps, from their index (never from /api/apps)
    permsReady = null; beginLoadAppPermissions();   // and re-read the registry: the new app has its own
    // An app that was listed and no longer is has been removed (Store ▸ Remove): its window would only
    // show a 404 on the next reload. Only ids that were in the old list, so windows that never came from
    // /api/apps are left alone.
    for (const w of WM.list()) if (prevPerms.has(w.app.id) && !byId(w.app.id)) WM.close(w.app.id);
    // Surface any newly installed app in the Start grid (Windows-11 pins new apps automatically).
    let added = false;
    for (const a of state.apps) if (!state.startPins.includes(a.id)) { state.startPins.push(a.id); added = true; }
    state.startPins = state.startPins.filter((id) => byId(id));   // drop uninstalled
    if (addMissingAppIcons()) { added = true; renderDesktop(); }   // just installed from the Store: its icon appears
    if (added) saveUiState();
    renderStartMenu();
    renderDesktop();
  } catch {}
}

// Live event stream: update the tray and forward every event to open app windows.
let wsState = 'offline';                       // remembered so the tooltip can be re-localized on language change
// Reconnect discipline for the PSRAM-less device: never open a 2nd socket (it serves ONE client),
// never stack reconnect timers, and back off exponentially instead of hammering /ws every 3s — a
// rejected handshake (unpaired = 401) or a flaky link otherwise spins endless wasted requests.
let wsSock = null, wsTimer = null, wsBackoff = 3000;
const WS_BACKOFF_MAX = 30000;

// ── The driver's seat ─────────────────────────────────────────────────────────────────────────
// The device is HARD single-client by design: firmware nucleo_ws.c has `#define MAX_CLIENTS 1`, and a
// newly connecting shell ALWAYS evicts the previous one (last-wins). That is a sane choice for a
// PSRAM-less chip with ~4-6 sockets — but the shell used to fight it: an evicted tab saw onclose,
// believed it was OFFLINE, and auto-reconnected, which evicted the other tab, which reconnected…
// Two open tabs therefore fought forever at the backoff interval. Each eviction publishes
// `system.clients`, and journal_skip (nucleo_eventbus.c) does NOT list that topic, so the war wrote
// to the microSD every few seconds, for as long as both tabs stayed open.
// Now: on close we ASK the device whether it is alive. If it is, we were not disconnected — we lost
// the seat. We say so honestly, stop reconnecting, and make taking the seat back an explicit gesture.
let wsEvicted = false;
// Sockets get replaced (visibilitychange reopens one, a retry lands) while an onWsClosed() probe is
// still awaiting. Without a generation stamp the probe came back, saw net.clients >= 1 — which by
// then was US — and put the eviction banner over a perfectly live connection, with auto-reconnect
// switched off. Every close carries the generation it belonged to; a stale one is dropped.
let wsGen = 0;
async function onWsClosed(gen) {
  if (gen !== wsGen) return;                       // a socket we already replaced — not our business
  setWsBadge('reconnecting');
  // A closed socket has THREE causes that look identical from here, and guessing was wrong twice:
  //   • our session is gone — the /ws handshake is auth-gated while /api/status is PUBLIC, so an
  //     unpaired client produced exactly the evicted signature and got a banner it could never
  //     satisfy, with the PIN gate never coming back;
  //   • the line blipped — a suspended laptop, a Wi-Fi roam, or the device's own socket reaper. That
  //     used to be called an eviction too, which switched auto-reconnect off and left the shell deaf;
  //   • someone really took the seat.
  // ONE authenticated probe separates them. /api/diag is paired-only AND reports net.clients, so its
  // status code answers the first question and its body answers the third.
  // Deliberately NOT "just retry and see": a retry WINS the seat back (the device is last-wins), which
  // restarts the very eviction war this mechanism exists to end.
  let status = 0, diag = null;
  // Only a single-seat device (seat.single) can evict us. Elsewhere there is nothing to tell apart: reconnect
  // with backoff and recheck pairing, without a /api/diag request the device would answer with a 404.
  if (!(await Caps.has('seat.single').catch(() => false))) {
    if (gen !== wsGen || wsSock) return;
    setWsBadge('offline'); hideEvictedBar(); scheduleWS();
    recheckPairing().catch(() => {});
    return;
  }
  try {
    const opts = { cache: 'no-store' };
    if (typeof AbortSignal !== 'undefined' && AbortSignal.timeout) opts.signal = AbortSignal.timeout(4000);
    const r = await fetch('/api/diag', opts);
    status = r.status;
    if (r.ok) diag = await r.json().catch(() => null);
  } catch {}
  // Re-check AFTER the await: if a new socket appeared meanwhile, this verdict is about a dead past.
  if (gen !== wsGen || wsSock) return;
  setLink(status > 0);                                                  // the live link dropped: tell the user if the DEVICE did
  if (!status) { setWsBadge('offline'); scheduleWS(); return; }        // unreachable → normal backoff
  // An edition with no single-seat model answers /api/diag with 404 (P4) or with a body that has no
  // `net` section (Handheld, public and multi-client). Its status says nothing about pairing or the
  // seat: reconnect with backoff and ask /api/auth/status instead (throttled inside).
  if (status === 404 || (diag && !diag.net)) {
    setWsBadge('offline'); hideEvictedBar(); scheduleWS();
    recheckPairing().catch(() => {});
    return;
  }
  if (status === 401 || status === 403) {                              // not evicted: no longer paired
    setWsBadge('offline'); hideEvictedBar();
    showGate().then(() => { wsBackoff = 3000; connectWS(); });
    return;
  }
  const clients = (diag && diag.net && typeof diag.net.clients === 'number') ? diag.net.clients : -1;
  if (clients === 0) { setWsBadge('offline'); scheduleWS(); return; }  // nobody holds the seat → just reconnect
  // clients >= 1, or unknown. Unknown resolves to "evicted" on purpose: the banner costs the user one
  // click and damages nothing, while guessing the other way restarts a war that writes to the SD.
  wsEvicted = true;
  setWsBadge('evicted');
  showEvictedBar();
}
// While the seat is taken we hold NO socket, so nothing would ever tell us it was given back: close
// the other browser's tab and this one stayed on the banner forever. Poll cheaply — one small
// authenticated GET, only while evicted, only while visible — and reclaim the seat the moment it is
// free. This is the state with zero WS traffic, so the poll costs the device less than normal operation.
const SEAT_POLL_MS = 20000;
let wsSeatTimer = null;
function stopWatchingSeat() { if (wsSeatTimer) { clearInterval(wsSeatTimer); wsSeatTimer = null; } }
async function seatFreeCheck() {
  if (!wsEvicted || document.hidden) return;
  try {
    const opts = { cache: 'no-store' };
    if (typeof AbortSignal !== 'undefined' && AbortSignal.timeout) opts.signal = AbortSignal.timeout(4000);
    const r = await fetch('/api/diag', opts);
    if (!r.ok) return;
    const d = await r.json().catch(() => null);
    const n = (d && d.net && typeof d.net.clients === 'number') ? d.net.clients : -1;
    if (n !== 0) return;                        // still taken
    stopWatchingSeat(); hideEvictedBar();
    wsBackoff = 3000; connectWS();              // the seat is free again — take it back silently
  } catch {}
}
function watchForFreeSeat() { if (!wsSeatTimer) wsSeatTimer = setInterval(seatFreeCheck, SEAT_POLL_MS); }

function showEvictedBar() {
  let bar = document.getElementById('ws-evicted');
  if (!bar) { bar = document.createElement('div'); bar.id = 'ws-evicted'; document.body.appendChild(bar); }
  bar.innerHTML = `<span class="wse-ic">\u{1F465}</span><span class="wse-tx">${escapeHtml(t('ws_evicted_body'))}</span>`
    + `<button class="wse-btn" type="button">${escapeHtml(t('ws_evicted_take'))}</button>`;
  bar.querySelector('.wse-btn').addEventListener('click', () => { hideEvictedBar(); wsBackoff = 3000; connectWS(); });
  bar.classList.add('show');
  watchForFreeSeat();
}
function hideEvictedBar() {
  wsEvicted = false;
  stopWatchingSeat();
  const b = document.getElementById('ws-evicted');
  if (b) b.classList.remove('show');
}

function scheduleWS() {
  if (wsTimer || document.hidden) return;      // one pending retry only; stay silent while backgrounded
  wsTimer = setTimeout(() => { wsTimer = null; connectWS(); }, wsBackoff);
  wsBackoff = Math.min(wsBackoff * 2, WS_BACKOFF_MAX);
}
function setWsBadge(state) {
  wsState = state;
  const el = document.getElementById('tray-ws');
  if (!el) return;
  const dot = el.querySelector('.ws-dot');
  if (!dot) return;
  dot.className = `ws-dot ${state}`;
  el.title = t('ws_' + state) || state;
}

function connectWS() {
  // Reuse a socket that's already open/connecting — a stray parallel handshake just churns the
  // device's tiny heap. Defer entirely while the tab is hidden; the visibility hook revives us.
  if (wsSock && (wsSock.readyState === WebSocket.OPEN || wsSock.readyState === WebSocket.CONNECTING)) return;
  if (document.hidden) return;
  if (wsEvicted) return;   // another browser holds the seat: only the explicit button takes it back
  let ws;
  setWsBadge('reconnecting');
  // ?shell=1 marks us as the OS shell: only this triggers the device's "remote handoff" (suspend its UI,
  // screen-off, reclaim RAM for the server). A standalone app page that opens /ws still gets events but
  // won't blank the device. Older cached shells (no marker) keep working — they just don't trigger handoff.
  const myGen = ++wsGen;                       // stamp this socket so a late close cannot speak for a newer one
  try { ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws?shell=1'); }
  catch { setWsBadge('offline'); scheduleWS(); return; }
  wsSock = ws;
  ws.onopen = () => {
    wsBackoff = 3000;                          // healthy link → reset backoff for the next drop
    hideEvictedBar();                          // we hold the seat again
    setWsBadge('connected');
    ws.send(JSON.stringify({ op: 'subscribe', since: 0 }));
    retryPendingConfigNow();                   // the device is back: write whatever it could not take before
  };
  ws.onmessage = (m) => {
    let msg; try { msg = JSON.parse(m.data); } catch { return; }
    const events = msg.op === 'sync' ? (msg.events || []) : [msg];
    for (const ev of events) {
      if (!ev || !ev.t) continue;
      if (ev.t === 'fs.changed' || ev.t.startsWith('storage')) refreshStatus();
      // Rebuild the search index only for changes that actually affect it. The index crawls ONLY
      // /data, yet the shell's own frequent writes to /system/config (session, clipboard, ui-state,
      // settings) and the Game Center lobby churn under /data/play each fired a FULL /data re-crawl
      // (up to ~32 /api/fs/list) for nothing. Skip those; an unknown change (no path) still rebuilds.
      if (ev.t === 'fs.changed') {
        const p = ev.d && typeof ev.d.path === 'string' ? ev.d.path : null;
        // The path also goes THROUGH: an FsIndex that knows which subtrees it never crawls
        // (the ROM library above all) drops those without a re-crawl.
        if (!p || (p.startsWith('/data') && !p.startsWith('/data/play'))) FsIndex.invalidate(p);
      }
      // Shared UI state changed on the device (this or another client) → re-sync.
      if (ev.t === 'fs.changed' && ev.d && typeof ev.d.path === 'string' && ev.d.path.endsWith('ui-state.json')) syncUiState();
      // The real Desktop folder changed (a shortcut/file added or removed here or by another client)
      // → re-mirror it onto the desktop. Debounced inside via the fs.changed coalescing upstream.
      if (ev.t === 'fs.changed' && ev.d && typeof ev.d.path === 'string' && (ev.d.path === DESKTOP_DIR || ev.d.path.startsWith(DESKTOP_DIR + '/'))) {
        reconcileDesktopFolder().then((ch) => { if (ch) { saveUiState(); renderDesktop(); } });
      }
      if (ev.t === 'fs.changed' && ev.d && typeof ev.d.path === 'string' && ev.d.path.endsWith('settings.json')) applySettingsFromDevice();
      // Proactive ANIMA caches the calendar for the whole session — tell it when the SD changed
      // that file so the next rule pass re-reads it (any other path is ignored inside).
      if (ev.t === 'fs.changed' && ev.d && typeof ev.d.path === 'string' && Ambient) Ambient.onFsChanged(ev.d.path);
      // Notifications: the unified backbone topic (notify.post) plus the legacy calendar.reminder
      // both flow into the system Notification Center (toast + history + chime). See notify.js.
      if ((ev.t === 'notify.post' || ev.t === 'calendar.reminder') && ev.d) {
        if (Notify) Notify.fromBus(ev.t, ev.d);
        else if (ev.t === 'calendar.reminder') {     // module not loaded yet → graceful fallback
          showToast((ev.d.text || t('nc_reminder')) + (ev.d.time ? ` (${ev.d.time})` : ''), '🔔', 'info', 9000);
        }
      }
      // An app was installed/removed over the air (registry reloaded on the device) → refresh
      // the launcher live so the new app appears without a reboot or page reload. Also flush the
      // service worker's version-keyed app-asset cache so an UPDATED app serves its new files
      // immediately (the cache is otherwise authoritative until the next sw.js version bump).
      if (ev.t === 'apps.changed') {
        refreshApps();
        try { navigator.serviceWorker?.controller?.postMessage({ type: 'flush-app-cache' }); } catch {}
      }
      // The device handed its screen over to web clients (or reclaimed it) — reflect it.
      if (ev.t === 'system.remote' && ev.d) renderRemote(!!ev.d.active, ev.d.clients);
      // The OS UI language changed ON THE DEVICE — the native TFT UI toggle, or another web client via
      // POST /api/lang. Switch the whole web OS live: the engine repaints the shell chrome and, through
      // the anima.lang storage event, every open app iframe too — no reload. Guarded so it's a no-op when
      // we're already on that language (e.g. the client that initiated the change hears its own broadcast).
      if (ev.t === 'system.language' && ev.d && ev.d.lang) {
        // setLang() already validates the code against all 5 OS languages (it/en/es/fr/de) and no-ops on
        // an unknown one — so no it/en-only gate here, which used to drop a device->web switch to es/fr/de.
        // fromDevice(): the device echoing 'en' under a browser-only language (zh) keeps it (nucleo-i18n.js DEVICE_LANGS).
        try {
          const I = window.NucleoI18N, l = I && (I.fromDevice(ev.d.lang) || ev.d.lang);
          if (I && I.lang !== l) I.setLang(l);
        } catch {}
      }
      // The heavy-work arbiter took/released its single token (one TLS/SD/heavy job at a time on the
      // PSRAM-less device) — show a subtle, debounced "busy" tray indicator. NOT a blocking overlay:
      // the arbiter already degrades gracefully (503/offline), this only tells the user the device is
      // prioritising a heavy task so a brief delay reads as intentional, not a bug.
      if (ev.t === 'system.busy' && ev.d) busyCtl.onEvent(!!ev.d.busy, ev.d.job);
      for (const f of curatedFrames()) try { f.contentWindow.postMessage(ev, '*'); } catch {}
    }
  };
  ws.onclose = () => {
    const mine = (wsSock === ws);
    if (mine) wsSock = null;
    renderRemote(false);
    if (mine) onWsClosed(myGen);   // offline vs evicted — never guess, ask the device
  };
}
// Returning to the foreground revives the link at once (and resets backoff so it feels instant),
// rather than waiting out a long backed-off timer that grew while the tab was hidden.
document.addEventListener('visibilitychange', () => {
  if (document.hidden) return;
  // Below the mobile breakpoint onViewportChange deliberately shut /ws + the status poll ("the device
  // pays nothing for a phone-sized viewer") — returning to the foreground must not undo that.
  if (!desktopStarted || !mqDesktop.matches) return;
  // Revive the /api/status poll FIRST: it pauses entirely while hidden (scheduleStatus bails), so on return
  // give an instant fresh snapshot (an SSID/IP change made while hidden shows at once) and reset the error
  // backoff. It used to sit after the socket checks below — and the common case, a socket still OPEN,
  // returned before it: one hide and the tray stopped updating for the rest of the session.
  _statusInt = STATUS_BASE; doRefreshStatus(); scheduleStatus();
  if (wsEvicted) { seatFreeCheck(); return; }   // back in view: the seat may have been freed
  if (wsSock && (wsSock.readyState === WebSocket.OPEN || wsSock.readyState === WebSocket.CONNECTING)) return;
  if (wsTimer) { clearTimeout(wsTimer); wsTimer = null; }
  wsBackoff = 3000;
  connectWS();
});
// On a real tab close / navigation, close the socket explicitly so the device reclaims it in ~4s
// (clean FIN → the firmware's on_sock_close hook fires at once) instead of waiting out the ~20s TCP
// keep-alive reaper while it still thinks the shell is present (screen dark, RAM handed to the server).
// Guard on e.persisted (bfcache freeze): the tab may be restored, so leave the socket as-is — same
// policy as the document.hidden bail above. Does NOT cover crash/force-kill (no event fires); those
// still fall back to keep-alive, which is intentional.
window.addEventListener('pagehide', (e) => {
  if (e.persisted) return;
  try { if (wsSock) wsSock.close(1000, 'unload'); } catch {}
});

// ===== OS-wide install block =====================================================================
// When the ANIMA model installer runs a blocking download it asks the shell (via postMessage) to make the
// whole OS "wait or cancel": a full-desktop scrim covers the taskbar, Start and every other window, and the
// installer's OWN window is floated ABOVE the scrim so the user can only watch its progress or hit Cancel.
// Genuinely OS-wide. Torn down when the app posts state:'close' (always sent, even on cancel/pagehide), with
// a safety net (checkInstallGone) so a vanished installer window can never leave the desktop frozen.
let installScrim = null, installWinId = null, installPrevZ = '';
function findWinBySource(src) {
  for (const w of WM.list()) { const f = w.el.querySelector('iframe'); if (f && f.contentWindow === src) return w; }
  return null;
}
function openInstallBlock(srcWin, label) {
  if (installScrim) return;                                   // already blocking
  const win = findWinBySource(srcWin);
  const scrim = document.createElement('div');
  scrim.id = 'os-install-scrim';
  scrim.style.cssText = 'position:fixed;inset:0;z-index:100050;background:rgba(4,8,18,.55);backdrop-filter:blur(3px);'
    + 'display:flex;align-items:flex-end;justify-content:center;padding-bottom:92px;';
  const hint = document.createElement('div');
  hint.style.cssText = 'font:600 13px system-ui;color:#cfe0ff;background:#0e1830cc;border:1px solid #ffffff22;'
    + 'padding:9px 16px;border-radius:999px;box-shadow:0 12px 40px #0008;';
  hint.textContent = t('toast_model_install', { win: label || t('app') });
  scrim.appendChild(hint);
  // A click on the scrim does nothing but pulse the installer window to draw the eye to it.
  scrim.addEventListener('mousedown', (e) => { e.preventDefault(); if (win && win.el.animate) win.el.animate([{ transform: 'scale(1)' }, { transform: 'scale(1.012)' }, { transform: 'scale(1)' }], { duration: 190 }); });
  document.body.appendChild(scrim);
  installScrim = scrim;
  // Float the installer window above the scrim AND pin it there, so a click to reach its Cancel button
  // can't trigger focus() and demote the window under the scrim mid-gesture (which would swallow the click).
  if (win) { installWinId = win.app.id; installPrevZ = win.el.style.zIndex; win.el.style.zIndex = '100051'; if (WM.setPinnedTop) WM.setPinnedTop(win.app.id, '100051'); }
  cancelTaskSwitcher();
}
function closeInstallBlock() {
  if (!installScrim) return;
  try { installScrim.remove(); } catch {}
  installScrim = null;
  if (WM.setPinnedTop) WM.setPinnedTop(null, '');
  if (installWinId) { const w = WM.list().find((x) => x.app.id === installWinId); if (w) w.el.style.zIndex = installPrevZ || ''; }
  installWinId = null; installPrevZ = '';
}
// Safety net: if the installer window is gone (closed/crashed) and never sent 'close', unblock the OS.
function checkInstallGone() { if (installWinId && !WM.list().some((x) => x.app.id === installWinId)) closeInstallBlock(); }

let appBroker = null;            // the broker handler; migrations.js seeds an app's kv through it (kvSeed)
// Apps (e.g. File Commander) ask the shell to open a file with its associated app.
function wireMessages() {
  // The broker for sandboxed apps. Identity is resolved from the message SOURCE — an opaque-origin
  // frame reports origin "null", so only matching e.source against the frames we created is sound.
  const brokerHandler = appBroker = createBroker({
    findApp: (src, e) => {
      for (const w of WM.list()) {
        const f = w.el.querySelector('iframe');
        if (!f || f.contentWindow !== src) continue;
        if (f.dataset.nb) return e && e.data && e.data.nb === f.dataset.nb ? w.app : null;
        return e && e.origin === location.origin ? w.app : null;
      }
      return null;
    },
    notify: (text, from) => showToast(text, '🔔', 'info', 5000),
    getLang: () => I18N.lang,          // so a sandboxed app can localise itself without importing the engine
    getTheme: () => currentThemeState,  // mode/accent/font size only (themeInfo), never the shell's styles
    getCaps: () => Caps.info(),         // the device's capability list, for apps that cannot import nucleo-caps.js
    fs,                                 // the broker's disk is the core layer too; its changes reach FsIndex below
    // file.open / file.save: the OS sheet, shown HERE in the shell's origin. The user picks a folder of the device
    // (/api/fs, the same on every edition) or this computer/phone (file input, download): a sandboxed frame may
    // do none of it itself, and no app has to know which edition it runs on.
    pickOpen: (app, o) => fileSheet().open({ appId: app.id, appName: appName(app), types: o.types, multiple: o.multiple }),
    // clipboard.pick: the history menu, in the shell; the broker turns the entry into text, image bytes or files.
    pickClip: () => pickClipItem(),
    pickSave: (app, o) => fileSheet().save({ appId: app.id, appName: appName(app), name: o.name, bytes: o.bytes, mime: o.mime }),
    // file.launch: the file the user opened the app WITH (desktop, File Commander, Recent) — only while the
    // app's frame still shows that file, so an app reopened from Start does not get yesterday's document.
    launchFile: async (app) => {
      const path = launchGrants.get(app.id);
      if (!path) return null;
      const w = WM.list().find((x) => x.app.id === app.id);
      const f = w && w.el.querySelector('iframe');
      const src = (f && f.getAttribute('src')) || (w && w.pending) || '';
      // the frame's address carries the broker token after '#': the query is what sits between '?' and '#'
      if (new URLSearchParams(src.split('#')[0].split('?')[1] || '').get('path') !== path) return null;
      if (!launchable(path)) return null;
      const b = await fs.read(path);
      if (b == null) throw new Error('not-found');
      if (b.byteLength > OPEN_MAX_BYTES) throw new Error('too large');
      return { name: path.split('/').pop(), bytes: b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength), path };
    },
    // file.save without the sheet (kept for callers that pass no pickSave): a plain download.
    download: (name, mime, bytes) => {
      const url = URL.createObjectURL(new Blob([bytes], { type: mime }));
      const a = document.createElement('a');
      a.href = url; a.download = name; a.rel = 'noopener'; a.style.display = 'none';
      document.body.appendChild(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 60000);
    },
    // ai.complete for apps that declared ai.cloud: executed HERE, in the shell's origin, so the user's
    // key never enters the sandbox — only the completion text goes back over the broker. Lazy import:
    // apps without the permission never cost the load. The OS-wide AI decision (ai-ask.js): a model on the
    // PC with no key, the cloud key the shared router picks (never exec:'device' — sandboxed apps must not
    // route through the device), only this computer in Private mode. null when nothing may answer.
    aiComplete: async (prompt, opts) => {
      const { askAI } = await import('./ai-ask.js');
      try { return (await askAI({ user: prompt, maxTokens: (opts && opts.maxTokens) || 256, signal: opts && opts.signal, tier: 'fast' })).text || null; }
      catch (e) {
        if (e && (e.kind === 'no_engine' || e.kind === 'private_no_pc')) return null;   // the broker answers 'no-ai'
        const AI = await import('./ai.js');
        throw new Error(AI.explainAiError(e) || 'AI error');   // plain words, key-free (redacted) — as before
      }
    },
  });
  window.addEventListener('message', brokerHandler);
  window.addEventListener('message', (e) => {
    const d = e.data;
    if (!d) return;
    // Only the shell itself and CURATED app windows may drive the OS through this router. A sandboxed
    // (agent-written) app has an opaque "null" origin and talks through the broker above; a web page
    // shown inside the Browser app has a foreign origin. Without this gate either could read the OS
    // clipboard, launch apps with arbitrary queries (e.g. add an Authenticator account), change the
    // language/wallpaper on the device or put up the blocking install scrim.
    // One message passes for a sandboxed window too: "I lost one of my files while loading". It can only reload the
    // window it comes from, once, while it loads (wm.js retryFrame). Without it a Store app went on without a file
    // when the device reset one of its connections (seen on a real one: PDF Editor, nine files over four sockets).
    if (d.type === 'app-resource-failed') { WM.retryFrame(e.source); return; }
    if (!trustedSender(e)) return;
    if (d.type === 'set-theme') {
      if (d.theme) currentThemeState.theme = d.theme;
      if (d.accent) currentThemeState.accent = d.accent;
      if (d.fontSize) currentThemeState.fontSize = d.fontSize;
      applyGlobalUI();
      return; 
    }   // live preview from Settings
    // Settings sends a full descriptor in `wallpaper`; Photo Viewer's "Set as wallpaper" sends a bare
    // `path` (legacy). Normalise both to the canonical descriptor so the shared UI state on the device
    // is always structured (never a raw string), then apply + persist.
    if (d.type === 'set-wallpaper' && (d.wallpaper || d.path)) {
      const w = normalizeWallpaper(d.wallpaper || d.path);
      state.wallpaper = w; applyWallpaper(w); saveUiState(); return;
    }
    // Live system-language change from Settings: mirror into the runtime key the copilot/ANIMA read,
    // then propagate to the DEVICE so the native TFT UI switches too and settings.json is persisted
    // once, canonically, on the device. A change that ORIGINATED on the device (origin:'device', from
    // the system.language WS handler) is NOT echoed back — and even without that flag the loop is
    // self-limiting: the device only re-broadcasts on an ACTUAL change, so a same-value POST is a no-op.
    if (d.type === 'set-language' && (window.NucleoI18N ? window.NucleoI18N.LANGS.some((l) => l.code === d.lang) : SHELL_LANGS.includes(d.lang))) {
      localStorage.setItem('anima.lang', d.lang); document.documentElement.lang = d.lang;
      if (d.origin !== 'device') postLangToDevice(d.lang);
      return;
    }
    // OS clipboard service: apps copy/cut into it, or request the latest entry.
    // nucleo-shell.js: a system app's toast and dialogs, drawn by the OS (keys, joypad and touch answer them the
    // same everywhere; a native confirm() inside a frame cannot be reached from the device's buttons).
    if (d.type === 'os-toast' && typeof d.text === 'string' && d.text) {
      const kind = ['success', 'error', 'warn', 'info'].includes(d.kind) ? d.kind : 'info';
      const icon = { success: '✅', error: '⚠️', warn: '⚠️', info: 'ℹ️' }[kind];
      showToast(d.text.slice(0, 300), icon, kind === 'warn' ? 'error' : kind, Math.min(15000, Math.max(1500, Number(d.ms) || 3500)));
      return;
    }
    if (d.type === 'os-ask' && typeof d.id === 'string' && ['confirm', 'prompt', 'alert'].includes(d.kind)) {
      const src = e.source;
      const owner = senderApp(src);                    // also a page nested inside an app window
      const w = owner ? { app: owner } : null;
      const title = String(d.title || (w ? appName(w.app) : '')).slice(0, 120);
      const text = String(d.text || '').slice(0, 2000);
      const p = d.kind === 'prompt'
        ? osModal({ title, glyph: w ? glyph(w.app) : '', bodyHTML: text ? `<p>${escapeHtml(text)}</p>` : '', withInput: true, value: d.password ? '' : String(d.value || ''), password: !!d.password, okText: d.ok || undefined, cancelText: d.cancel || undefined })
        : osModal({ title, glyph: d.danger ? '⚠️' : (w ? glyph(w.app) : ''), bodyHTML: text ? `<p>${escapeHtml(text)}</p>` : '', okText: d.ok || undefined, cancelText: d.cancel || undefined, danger: !!d.danger, okOnly: d.kind === 'alert' });
      p.then((v) => {
        const value = d.kind === 'prompt' ? (v == null ? null : String(v)) : d.kind === 'confirm' ? (v != null && v !== false) : true;
        try { src.postMessage({ type: 'os-ask-result', id: d.id, value }, '*'); } catch {}
      });
      return;
    }
    if (d.type === 'clipboard-write' && d.kind) { clipboardWrite(d.kind, d.data); return; }
    // nucleo-shell.js os.pickClip(): the history as a chooser; only the entry the user clicks goes back.
    if (d.type === 'clipboard-pick' && typeof d.id === 'string') {
      const src = e.source;
      pickClipItem().then((item) => { try { src.postMessage({ type: 'clipboard-picked', id: d.id, item }, '*'); } catch {} });
      return;
    }
    if (d.type === 'clipboard-read') {
      if (e.source) try { e.source.postMessage({ type: 'clipboard-data', item: clipboardLatest() }, '*'); } catch {}
      return;
    }
    // ANIMA (and other apps) can ask the shell to launch an app by id. `reload: true` also reloads the window
    // when it is already open (the caller just changed that app: an agent update, a newly installed game);
    // without it a re-open only focuses it, so unsaved work survives.
    if (d.type === 'open-app' && d.id) {
      const go = () => { const a = byId(d.id); if (a) WM.open(a, d.query || '', d.reload === true ? { reload: true } : {}); return !!a; };
      // An app ANIMA has just installed for the person: the refresh its apps-changed started may still be reading.
      if (!go() && isMyApp(d.id)) (appsRefresh || mergeMyApps().then(renderAfterMyApps)).then(go, () => {});
      return;
    }

    // The ANIMA model installer is running a blocking download → make the OS "wait or cancel".
    if (d.type === 'os-install-modal') {
      if (d.state === 'open') openInstallBlock(e.source, d.label);
      else if (d.state === 'close') closeInstallBlock();
      return;
    }
    
    // OS File Dialog: used by apps like Paint to pick/save files centrally
    if (d.type === 'os-file-dialog') {
      openOsFileDialog(e.source, d);
      return;
    }

    // The Store (or the agent) installed, updated or removed an app: the same refresh the device's own
    // apps.changed event triggers. Trusted senders only.
    if (d.type === 'apps-changed') {
      refreshApps();
      try { navigator.serviceWorker?.controller?.postMessage({ type: 'flush-app-cache' }); } catch {}
      return;
    }
    // An app asking to close its own window (e.g. Paint "Esci") or update its title bar. Map the
    // posting iframe back to its window via contentWindow identity.
    if (d.type === 'close-window' || d.type === 'set-window-title') {
      for (const w of WM.list()) {
        const f = w.el.querySelector('iframe');
        if (f && f.contentWindow === e.source) {
          if (d.type === 'close-window') WM.close(w.app.id);
          else if (d.title) WM.setTitle(w.app.id, d.title);
          break;
        }
      }
      return;
    }

    // File Commander announces a drag in flight so the desktop can be a drop target for it. The
    // timestamp lets the desktop ignore a STALE session if fc-drag-end is ever lost (e.g. the File
    // Commander window closes mid-drag), so a later real file-from-PC drop is never misread.
    if (d.type === 'fc-drag-start') { fcDrag = Array.isArray(d.items) ? { items: d.items, ts: Date.now() } : null; if (fcDrag) showDropCovers(fcDrag.items); return; }
    if (d.type === 'fc-drag-end') { fcDrag = null; clearDropCovers(); return; }

    // nucleo-shell.js os.handlers(path): the apps that open a file, default first (for an app's own "Open with")
    if (d.type === 'os-handlers' && typeof d.id === 'string' && typeof d.path === 'string') {
      const src = e.source;
      OpenWith.handlers(d.path).then((list) => list, () => []).then((list) => {
        try { src.postMessage({ type: 'os-handlers-result', id: d.id, list: list.map((h) => ({ ...h, icon: iconUrlOf(byId(h.id)) })) }, '*'); } catch {}
      });
      return;
    }
    if (d.type !== 'open-file' || !d.path) return;
    openFile(d.path, { with: typeof d.with === 'string' ? d.with : undefined, choose: d.choose === true });
  });
}

// The window whose iframe IS `src` (or null). Nested same-origin frames are resolved by walking up.
function senderApp(src) {
  let s = src;
  for (let i = 0; s && i < 5; i++) {
    for (const w of WM.list()) { const f = w.el.querySelector('iframe'); if (f && f.contentWindow === s) return w.app; }
    let p = null; try { p = s.parent; } catch {}
    if (!p || p === s || p === window) break;
    s = p;
  }
  return null;
}
function trustedSender(e) {
  if (!e || e.origin !== location.origin) return false;
  if (e.source === window) return true;
  const app = senderApp(e.source);
  return !!app && !WM.isSandboxed(app);
}
// The iframes of curated (non-sandboxed) windows: the only ones that receive the raw status snapshot
// and the live event stream. Sandboxed apps get the reduced sys.status through the broker instead.
function curatedFrames() {
  const out = [];
  for (const w of WM.list()) { if (WM.isSandboxed(w.app)) continue; const f = w.el.querySelector('iframe'); if (f) out.push(f); }
  return out;
}

// --- Global Theme Engine ---
// PLATFORM-SPECIFIC: the Handheld defaults the accent to its console turquoise (#2dd4bf, Core theme.h);
// the shared default stays blue until that becomes an edition overlay. A saved choice always wins.
let currentThemeState = { theme: 'dark', accent: '#4ea1ff', fontSize: '14px' };

function applyGlobalUI() {
  document.documentElement.dataset.theme = currentThemeState.theme === 'light' ? 'light' : 'dark';
  document.documentElement.style.setProperty('--accent', currentThemeState.accent);
  document.documentElement.style.setProperty('--font-base', currentThemeState.fontSize);
  document.documentElement.style.fontSize = currentThemeState.fontSize;
  document.body.style.fontSize = currentThemeState.fontSize;
  
  // Also apply to the main document (Shell)
  injectGlobalTheme(document);

  // Inject into all currently open iframes
  for (const w of WM.list()) {
    const f = w.el.querySelector('iframe');
    if (f) injectGlobalTheme(f.contentDocument);
  }
  // A frame without an origin has no contentDocument to inject into: tell it instead. Every frame gets the
  // broker event (nucleo-app.js, nucleo-ui.js); curated ones also the {type:'set-theme'} message that 13 apps
  // have always listened for and that the shell never actually sent.
  pushAppEvent(brokerEvent('theme', { theme: themeInfo(currentThemeState) }));
  for (const f of curatedFrames()) {
    try { f.contentWindow.postMessage({ type: 'set-theme', theme: currentThemeState.theme === 'light' ? 'light' : 'dark', accent: currentThemeState.accent, fontSize: currentThemeState.fontSize }, '*'); } catch {}
  }
  cacheTheme();
}

// Language and theme changes for apps that listen through the broker (nucleo-app.js). Every app frame
// gets them: a sandboxed app has no other way to know, a curated one may use the same runtime.
function pushAppEvent(msg) {
  for (const w of WM.list()) {
    const f = w.el.querySelector('iframe');
    try { if (f && f.contentWindow) f.contentWindow.postMessage(msg, '*'); } catch {}
  }
}

// Persist the live theme locally so the NEXT boot can paint it instantly — before (or without) the
// device round-trip in applySettingsFromDevice(). This is what makes the theme correct OFFLINE / in
// WASM and removes the flash of the default theme for anyone not on dark/#4ea1ff.
function cacheTheme() {
  try { localStorage.setItem('nucleo.theme.cache', JSON.stringify(currentThemeState)); } catch {}
}
// Boot-time counterpart: seed currentThemeState from the local cache and paint immediately. The
// device's settings.json remains authoritative and reconciles a moment later via applySettingsFromDevice().
function applyCachedTheme() {
  try {
    const t = JSON.parse(localStorage.getItem('nucleo.theme.cache') || 'null');
    if (t && typeof t === 'object') {
      if (t.theme) currentThemeState.theme = t.theme;
      if (t.accent) currentThemeState.accent = t.accent;
      if (t.fontSize) currentThemeState.fontSize = t.fontSize;
      applyGlobalUI();
    }
  } catch {}
}

function injectGlobalTheme(doc) {
  if (!doc) return;
  try {
    let style = doc.getElementById('os-global-theme');
    if (!style) {
      style = doc.createElement('style');
      style.id = 'os-global-theme';
      doc.head.appendChild(style);
    }
    const isLight = currentThemeState.theme === 'light';
    const acc = currentThemeState.accent;
    const fs = currentThemeState.fontSize;
    // data-theme too: app styles keyed on [data-theme="light"] used to switch only when the app re-read
    // settings.json itself; now the OS sets it, on load and on every change (nucleo-ui.js reads it back).
    doc.documentElement.dataset.theme = isLight ? 'light' : 'dark';
    doc.documentElement.style.setProperty('--os-accent', acc);
    doc.documentElement.style.setProperty('--os-font-size', fs);
    // Force the base values so they override the apps' :root via !important
    style.textContent = `
      :root, html {
        --accent: ${acc} !important;
        font-size: ${fs} !important;
      }
      ${isLight ? `
      :root, html {
        --bg:#eef2fb !important; --panel:#ffffff !important; --panel2:#e6ecf8 !important;
        --text:#10203a !important; --muted:#5a6a86 !important;
        --line:#cdd8ee !important; --field:#f4f7fe !important;
      }
      ` : `
      :root, html {
        --bg:#0e1830 !important; --panel:#18233a !important; --panel2:#1f2d4a !important;
        --text:#e8eefc !important; --muted:#8aa0c8 !important;
        --line:#2a3a5e !important; --field:#0b1220 !important;
      }
      `}
    `;
    // Many apps use 'font: 14px system-ui' on the body. Override it if necessary
    if (!doc.getElementById('os-global-body')) {
      const bstyle = doc.createElement('style');
      bstyle.id = 'os-global-body';
      bstyle.textContent = `body { font-size: ${fs} !important; }`;
      doc.head.appendChild(bstyle);
    } else {
      doc.getElementById('os-global-body').textContent = `body { font-size: ${fs} !important; }`;
    }
  } catch (err) {} // cross-origin safe
}

// Keep backward compatibility
function applyTheme(theme) {
  currentThemeState.theme = theme === 'light' ? 'light' : 'dark';
  applyGlobalUI();
}

// The Start footer names the person when the device has accounts, the device otherwise.
let deviceName = 'NucleoOS';
function applyDeviceName(name) {
  deviceName = name || 'NucleoOS';
  const el = document.getElementById('sm-device');
  if (el && !el.dataset.user) el.textContent = deviceName;
}
// Asked when Start opens until known: the person may sign in (or the wizard create the first account) after boot.
// A device without accounts answers once, and is not asked again.
let startPersonDone = false;
async function showStartPerson() {
  if (startPersonDone) return;
  const el = document.getElementById('sm-device'), acct = document.getElementById('sm-account');
  const host = await Host.session();
  if (host && host.user && el && acct) {           // behind a hosting server's sign-in: the person signed in there
    startPersonDone = true;
    el.dataset.user = 'host';
    el.textContent = host.user.name;
    const av = acct.querySelector('.sm-avatar');
    if (av) { av.textContent = (host.user.name || '?').slice(0, 1).toUpperCase(); av.classList.add('letter'); }
    acct.title = host.user.name;
    return;
  }
  const st = await import('./nucleo-user.js').then((m) => m.default.status()).catch(() => null);
  if (!el || !acct || !st) return;                 // unreadable now: asked again on the next open
  if (!st.multi) { if (!st.setup) startPersonDone = true; return; }   // setup pending: accounts may be turned on now
  if (!st.user) return;                            // accounts, nobody signed in yet
  startPersonDone = true;
  const me = st.user;
  el.dataset.user = acct.dataset.user = me.id;
  el.textContent = me.name || me.id;
  acct.title = deviceName;
}
// Device-owned settings (theme, name) read straight from the canonical SD file.
// Push a WEB-initiated language change to the DEVICE: it persists to settings.json, flips the native
// i18n flag (the on-TFT UI repaints on its next frame via the generation counter), and broadcasts
// "system.language" to any OTHER connected browser. Fire-and-forget + credentialed (pairing cookie);
// a failure (offline / unpaired / the simulator, which has no such route) is harmless — the local UI
// already switched. Loop-safe: the device only re-broadcasts on an ACTUAL change, so our own echo is
// a no-op that stops the cycle.
function postLangToDevice(lang) {
  // The device stores only its own languages: a browser-only one (zh) is sent as English, which every
  // firmware accepts — never a code an old firmware would turn into 'en' by itself and echo back.
  if (window.NucleoI18N) lang = window.NucleoI18N.deviceLang(lang);
  try {
    fetch('/api/lang', { method: 'POST', headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ lang }), credentials: 'same-origin', cache: 'no-store' }).catch(() => {});
  } catch {}
}

async function applySettingsFromDevice() {
  try {
    const txt = await fs.readText('/system/config/settings.json');
    if (txt == null) return;
    const s = JSON.parse(txt);
    if (s.ui) {
      if (s.ui.theme) currentThemeState.theme = s.ui.theme;
      if (s.ui.accent) currentThemeState.accent = s.ui.accent;
      if (s.ui.fontSize) currentThemeState.fontSize = s.ui.fontSize;
      applyGlobalUI();
      const btn = document.getElementById('ac-theme');
      if (btn) btn.classList.toggle('active', currentThemeState.theme === 'dark');
      // System language + regional format are canonical in settings.json. Mirror them into the
      // localStorage keys the i18n engine reads at runtime (anima.lang = display language, driving
      // every surface's translation; nucleo.locale = optional Intl format override) so the stored
      // OS settings drive the whole OS on every client.
      // Accept all 5 OS languages, not just it/en (settings.json stores the code verbatim: es/fr/de too).
      // settings.json holds a DEVICE language: under a browser-only one (zh) it says 'en' (nucleo-i18n.js DEVICE_LANGS).
      const _lang = window.NucleoI18N ? (window.NucleoI18N.fromDevice(s.ui.language) || s.ui.language) : s.ui.language;
      const _validLang = window.NucleoI18N ? window.NucleoI18N.LANGS.some((l) => l.code === _lang) : SHELL_LANGS.includes(_lang);
      if (_validLang) {
        if (window.NucleoI18N) window.NucleoI18N.setLang(_lang);
        else { localStorage.setItem('anima.lang', _lang); document.documentElement.lang = _lang; }
      }
      if (typeof s.ui.regionLocale === 'string' && window.NucleoI18N) window.NucleoI18N.setLocale(s.ui.regionLocale);
    }
    if (s.device && s.device.name) applyDeviceName(s.device.name);
  } catch {}
}

async function persistTheme(newTheme) {
  try {
    const path = '/system/config/settings.json';
    let txt = null, unread = false;
    try { txt = await fs.readText(path); } catch { unread = true; }     // absent → null; unreadable → throws
    // settings.json is the FOURTH state store, and it had the same destructive bug as the other three:
    // on a failed read `s` stayed {} and we wrote it anyway, wiping ui.language, ui.accent, ui.fontSize,
    // ui.regionLocale and device.name. Worse, the service worker turns a network failure into a
    // Response(504) (sw.js), so the failure arrives as `!r.ok` and not as a throw. Never merge onto a
    // read we could not trust — say so and leave the file alone.
    if (unread) { showToast(t('toast_theme_error'), '⚠️', 'error'); return; }
    let s = {};
    if (txt) s = JSON.parse(txt);
    if (!s.ui) s.ui = {};
    s.ui.theme = newTheme;
    const ok = await saveConfig(path, JSON.stringify(s, null, 2));   // the one serialized, timed-out write path
    if (ok) showToast(t('toast_theme_saved'), newTheme === 'dark' ? '🌙' : '☀️', 'success');   // failure is announced by saveConfig
  } catch (err) {
    console.error('Failed to persist theme', err);
    showToast(t('toast_theme_error'), '⚠️', 'error');
  }
}

// ===== Utility: HTML escaping (must be before showToast which uses it) =====
const escapeHtml = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));

// ===== Toast Notifications =====
// ===== Giochi sul desktop: "Continua" nella barra, pannello, Start =====
// Il desktop resta quello di sempre; i giochi entrano nei posti che c'erano gia':
// un pulsante nella barra con la copertina dell'ultima partita (lo stesso file che
// Core scrive a fine partita, /api/library/recent), un pannello alla Windows 11 con
// "Gioca sulla console" / "Gioca qui" e i recenti, una riga di copertine in Start.
// Con un gioco in corso sulla console (/api/gamemode) il pulsante dice "In gioco".
let RECENT_GAMES = [], _gamesAt = 0, _gaming = false, _gm = {};
const coverUrl = (g) => g && g.img ? fs.url(g.img) + (g.imgv ? '&v=' + encodeURIComponent(g.imgv) : '') : '';
// gioco senza copertina: la sua console dall'archivio di NucleoOS (/api/sysart),
// mostrata intera (classe "con" = contain) invece di un riquadro vuoto
const consoleUrl = (g) => g && g.system ? '/api/sysart?id=' + encodeURIComponent(g.system) : '';
const artHtml = (g, lazy) => {
  const u = coverUrl(g), c = u ? '' : consoleUrl(g);
  return u ? `<img${lazy ? ' loading="lazy"' : ''} src="${escapeHtml(u)}" alt="">`
       : c ? `<img class="con"${lazy ? ' loading="lazy"' : ''} src="${escapeHtml(c)}" alt="">` : '';
};
// A console picture the archive does not have leaves no broken image. One listener (error does not bubble: capture),
// not an inline onerror, which the page's Content-Security-Policy would block.
document.addEventListener('error', (e) => { const t = e.target; if (t && t.tagName === 'IMG' && t.classList.contains('con')) t.remove(); }, true);
async function loadRecentGames(force) {
  if (!force && Date.now() - _gamesAt < 30000) return RECENT_GAMES;
  _gamesAt = Date.now();
  try {
    const [r, gm] = await Promise.all([fetchJSON('/api/library/recent?limit=12'), fetchJSON('/api/gamemode').catch(() => ({}))]);
    RECENT_GAMES = (r && r.games) || [];
    _gaming = !!(gm && gm.gaming); _gm = gm || {};
  } catch {}
  renderGameButton();
  return RECENT_GAMES;
}
function renderGameButton() {
  const b = document.getElementById('tb-game');
  if (!b) return;
  // in gioco: il gioco che gira ADESSO (/api/gamemode), non l'ultimo finito
  const g = (_gaming && _gm.game) || RECENT_GAMES[0];
  b.hidden = !g;
  if (!g) return;
  const u = coverUrl(g), c = u ? '' : consoleUrl(g);
  const cv = b.querySelector('.tbg-cover');
  cv.style.backgroundImage = (u || c) ? `url("${u || c}")` : '';
  cv.classList.toggle('con', !u && !!c);
  b.querySelector('.tbg-n').textContent = g.name;
  b.querySelector('.tbg-k').textContent = t(_gaming ? 'tb_game_ingame' : 'tb_game_continue');
  b.classList.toggle('ingame', _gaming);
  b.title = g.name;
}
async function playOnConsole(g) {
  try {
    const r = await fetch('/api/library/launch', { method: 'POST', body: JSON.stringify({ sys: g.system, file: g.file }) });
    const j = await r.json().catch(() => ({}));
    if (r.ok && j.ok) { showToast(t('gf_started'), '🎮', 'success'); _gaming = true; renderGameButton(); }
    else showToast(t(j.error === 'game_running' ? 'gf_running' : 'gf_failed'), '⚠️', 'error', 5000);
  } catch { showToast(t('gf_failed'), '⚠️', 'error', 5000); }
}
function playHere(g) { const a = byId('console'); if (a) WM.open(a, 'game=' + encodeURIComponent(g.system + '/' + g.file)); }
function openLibrary(q) { const a = byId('library'); if (a) WM.open(a, q || ''); }
function gameMeta(g) {
  const parts = [g.sysname || g.system];
  if (g.secs) { const m = Math.round(g.secs / 60); parts.push(m >= 60 ? Math.floor(m / 60) + ' h ' + (m % 60) + ' min' : m + ' min'); }
  return parts.join(' · ');
}
// --- Plancia della partita in corso ---------------------------------------------
// Con un gioco aperto sulla console il pannello mostra il suo schermo DAL VIVO
// (/api/nclink/stream: nucleod cattura solo mentre qualcuno guarda) e i comandi di
// RetroArch mandati come tasti rapidi (/api/nclink/hotkey: salva/carica lo stato,
// screenshot, avanti veloce, menu, esci). Dalla scrivania, senza toccare la console.
let _tok = '';
async function actionGet(url) {
  const go = () => fetch(url, { headers: { 'X-Nucleos-Token': _tok }, cache: 'no-store' });
  let r = await go();
  if (r.status === 403) {                         // gettone mancante o scaduto: lo si chiede e si riprova
    try { const ss = await (await fetch('/api/session', { cache: 'no-store' })).json(); _tok = (ss && ss.token) || ''; } catch {}
    r = await go();
  }
  return r;
}
let _exitArmed = 0;
async function gameHotkey(hk, okKey) {
  if (hk === 'EXIT' && Date.now() - _exitArmed > 3000) {   // due tempi: un clic per sbaglio non chiude la partita
    _exitArmed = Date.now();
    showToast(t('gf_exit_ask'), '⏻', 'info', 3000);
    return;
  }
  try {
    const r = await actionGet('/api/nclink/hotkey?hk=' + hk);
    const j = await r.json().catch(() => ({}));
    if (r.ok && j.ok !== false) { if (okKey) showToast(t(okKey), '🎮', 'success', 2500); if (hk === 'EXIT') { closeGameFlyout(); setTimeout(() => loadRecentGames(true), 4000); } }
    else showToast(t('gf_cmd_fail'), '⚠️', 'error', 4000);
  } catch { showToast(t('gf_cmd_fail'), '⚠️', 'error', 4000); }
}
function renderLiveFlyout(g) {
  const hero = document.getElementById('gf-hero');
  const mins = _gm.since ? Math.max(0, Math.round((Date.now() / 1000 - _gm.since) / 60)) : 0;
  const u = coverUrl(g);
  hero.innerHTML = `<div class="gf-live">
      ${u ? `<img class="gf-live-cover" src="${u}" alt="">` : ''}
      <img class="gf-live-feed" alt="">
      <span class="gf-live-badge">● ${escapeHtml(t('gf_live'))}</span></div>
    <div class="gf-info"><div class="gf-k">${escapeHtml(t('tb_game_ingame'))}${mins ? ' · ' + mins + ' min' : ''}</div>
      <div class="gf-t">${escapeHtml(g.name)}</div><div class="gf-m">${escapeHtml(g.sysname || g.system || '')}</div></div>
    <div class="gf-ctl">
      <button type="button" data-hk="SAVE" data-ok="gf_done_save"><b>💾</b>${escapeHtml(t('gf_save'))}</button>
      <button type="button" data-hk="LOAD" data-ok="gf_done_load"><b>📂</b>${escapeHtml(t('gf_load'))}</button>
      <button type="button" data-hk="SHOT" data-ok="gf_done_shot"><b>📸</b>${escapeHtml(t('gf_shot'))}</button>
      <button type="button" data-hk="FF"><b>⏩</b>${escapeHtml(t('gf_ff'))}</button>
      <button type="button" data-hk="MENU"><b>☰</b>${escapeHtml(t('gf_menu'))}</button>
      <button type="button" data-hk="EXIT" class="danger"><b>⏻</b>${escapeHtml(t('gf_exit'))}</button>
    </div>`;
  hero.querySelectorAll('[data-hk]').forEach((b) => b.addEventListener('click', () => gameHotkey(b.dataset.hk, b.dataset.ok)));
  // il flusso parte solo a pannello aperto; il primo fotogramma copre la copertina
  const feed = hero.querySelector('.gf-live-feed');
  feed.addEventListener('load', () => hero.querySelector('.gf-live').classList.add('on'), { once: true });
  feed.src = '/api/nclink/stream?t=' + Date.now();
}
function renderGameFlyout() {
  document.getElementById('game-flyout').classList.toggle('live', !!(_gaming && _gm.game));
  if (_gaming && _gm.game) {
    renderLiveFlyout(_gm.game);
    renderRecentRow(0);                           // il gioco aperto non e' ancora fra le statistiche
    return;
  }
  const g = RECENT_GAMES[0];
  const hero = document.getElementById('gf-hero');
  if (!g) { hero.innerHTML = `<div class="gf-none">${escapeHtml(t('gf_none'))}</div>`; document.getElementById('gf-row').innerHTML = ''; return; }
  const u = coverUrl(g);
  hero.innerHTML = `<div class="gf-cover">${artHtml(g)}</div>
    <div class="gf-info"><div class="gf-k">${escapeHtml(t(_gaming ? 'tb_game_ingame' : 'tb_game_continue'))}</div>
      <div class="gf-t">${escapeHtml(g.name)}</div><div class="gf-m">${escapeHtml(gameMeta(g))}</div>
      <div class="gf-acts"><button class="gf-btn pri" type="button" data-a="console">${escapeHtml(t('gf_play_console'))}</button>
        <button class="gf-btn" type="button" data-a="here">${escapeHtml(t('gf_play_here'))}</button></div></div>`;
  hero.querySelector('[data-a="console"]').addEventListener('click', () => { playOnConsole(g); closeGameFlyout(); });
  hero.querySelector('[data-a="here"]').addEventListener('click', () => { playHere(g); closeGameFlyout(); });
  renderRecentRow();
}
function renderRecentRow(from = 1) {
  const row = document.getElementById('gf-row');
  row.innerHTML = '';
  const cur = _gaming && _gm.game;                // il gioco aperto e' gia' in alto: non si ripete
  const list = RECENT_GAMES.filter((r) => !(cur && r.system === cur.system && r.file === cur.file));
  for (const r of list.slice(from, from + 6)) {
    const el = document.createElement('button');
    el.type = 'button'; el.className = 'gf-tile'; el.title = r.name;
    el.innerHTML = `<span class="gf-tc">${artHtml(r, true)}</span><span class="gf-tn">${escapeHtml(r.name)}</span>`;
    el.addEventListener('click', () => { openLibrary('open=' + encodeURIComponent(r.system + '/' + r.file)); closeGameFlyout(); });
    row.appendChild(el);
  }
}
function closeGameFlyout() {
  const f = document.getElementById('game-flyout');
  if (!f) return;
  f.classList.add('hidden');
  const feed = f.querySelector('.gf-live-feed');
  if (feed) feed.removeAttribute('src');          // chiude il flusso: il device smette di catturare
}
async function toggleGameFlyout() {
  const f = document.getElementById('game-flyout');
  if (!f.classList.contains('hidden')) { closeGameFlyout(); return; }
  await loadRecentGames(true);
  renderGameFlyout();
  f.classList.remove('hidden');
}
function renderStartGames() {
  const head = document.getElementById('sm-games-head'), box = document.getElementById('sm-games');
  if (!head || !box) return;
  head.hidden = !RECENT_GAMES.length;
  box.innerHTML = '';
  for (const g of RECENT_GAMES.slice(0, 6)) {
    const el = document.createElement('button');
    el.type = 'button'; el.className = 'sm-game'; el.title = g.name + ' — ' + gameMeta(g);
    el.innerHTML = `<span class="sm-gc">${artHtml(g, true)}</span><span class="sm-gn">${escapeHtml(g.name)}</span>`;
    el.addEventListener('click', () => { openLibrary('open=' + encodeURIComponent(g.system + '/' + g.file)); closeStart(); });
    box.appendChild(el);
  }
}
async function initGames() {
  // Only a device with the game library (games.library) has /api/library + /api/gamemode behind this, and
  // only if one of the apps that show it is installed — elsewhere: no wiring, no 30 s poll.
  if (!byId('library') && !byId('console')) return;
  if (!(await Caps.has('games.library').catch(() => false))) return;
  const b = document.getElementById('tb-game');
  if (b) b.addEventListener('click', (e) => { e.stopPropagation(); toggleGameFlyout(); });
  const lib = document.getElementById('gf-lib');
  if (lib) lib.addEventListener('click', () => { openLibrary(); closeGameFlyout(); });
  const slib = document.getElementById('sm-lib-btn');
  if (slib) slib.addEventListener('click', () => { openLibrary(); closeStart(); });
  document.addEventListener('pointerdown', (e) => {
    const f = document.getElementById('game-flyout');
    if (f && !f.classList.contains('hidden') && !f.contains(e.target) && !e.target.closest('#tb-game')) closeGameFlyout();
  });
  document.addEventListener('keydown', (e) => { if (e.key === 'Escape') closeGameFlyout(); });
  loadRecentGames(true).then(renderStartGames);
  setInterval(() => { if (!document.hidden) loadRecentGames(true).then(renderStartGames); }, 30000);
}

// La console e' sul cavo di QUESTO PC, il PC non condivide internet e la console
// non ha il WiFi: lo si propone, una volta per sessione, con il pulsante che porta
// all'aiuto da doppio clic (server.py /internet). La console prende la rete da sola
// appena il PC la offre (usbnet.sh): l'unico passo e' il consenso di Windows, una
// volta per PC. Prima quell'aiuto stava solo nella schermata Disco USB di Core.
let _usbOffered = false;
async function offerUsbInternet(net) {
  // gia' proposto, o online col WiFi; 'ap' = an ESP32 board in setup mode, which has no USB network
  if (_usbOffered || (net && (net.mode === 'sta' || net.mode === 'ap'))) return;
  try { if (sessionStorage.getItem('nucleo.usbnet.later')) return; } catch {}
  let u;
  // Only where the device has internet over USB (usbnet); if it then fails, stop asking for the session.
  if (!(await Caps.has('usbnet').catch(() => false))) { _usbOffered = true; return; }
  try { u = await fetchJSON('/api/usbnet/state'); } catch { _usbOffered = true; return; }
  if (!u || u.state !== 'connected') return;                  // nessun PC sul cavo, o gia' condivisa
  _usbOffered = true;
  const container = document.getElementById('toast-container');
  if (!container) return;
  const el = document.createElement('div');
  el.className = 'toast info toast-action';
  el.innerHTML = `<div class="toast-icon">🌐</div><div class="toast-body"><div class="toast-title">${escapeHtml(t('usbnet_offer_title'))}</div>`
    + `<div class="toast-text">${escapeHtml(t('usbnet_offer_text'))}</div>`
    + `<div class="toast-actions"><a class="toast-btn pri" href="/internet" target="_blank" rel="noopener">${escapeHtml(t('usbnet_offer_go'))}</a>`
    + `<button class="toast-btn" type="button">${escapeHtml(t('usbnet_offer_later'))}</button></div></div>`;
  el.querySelector('button').addEventListener('click', () => {
    try { sessionStorage.setItem('nucleo.usbnet.later', '1'); } catch {}
    removeToast(el);
  });
  el.querySelector('a').addEventListener('click', () => removeToast(el));
  container.appendChild(el);
}

function showToast(msg, icon = 'ℹ️', type = 'info', duration = 3500) {
  const container = document.getElementById('toast-container');
  if (!container) return;
  const t = document.createElement('div');
  t.className = `toast ${type}`;
  t.innerHTML = `<div class="toast-icon">${icon}</div><div class="toast-body"><div class="toast-title">${escapeHtml(msg)}</div></div>`;
  t.addEventListener('click', () => removeToast(t));
  container.appendChild(t);
  const timer = setTimeout(() => removeToast(t), duration);
  t._timer = timer;
  return t;   // so long-lived toasts can be dismissed by identity, not by position
}
function removeToast(t) {
  clearTimeout(t._timer);
  t.classList.add('removing');
  setTimeout(() => t.remove(), 220);
}

// ===== Drag & Drop files from the PC → the device's storage =====
// Video containers (mp4/mkv/…) must NOT be uploaded raw to the device: the Cardputer has no
// ffmpeg and cannot play a .mkv — they must be converted to .nfv by the Video Studio companion (on the
// PC). Besides, uploading a whole movie over Wi-Fi in a single POST saturates the ESP32 and causes
// ERR_CONNECTION_RESET. So videos open Video Studio; everything else (including the already-
// converted .nfv/.mp3) is uploaded to the SD, streamed (no whole file in RAM).
const VIDEO_SRC = new Set(['mp4', 'mkv', 'mov', 'avi', 'webm', 'm4v', 'wmv', 'flv', 'mpg', 'mpeg', 'ts', 'm2ts', 'mts', '3gp', 'ogv']);
const fileExt = (n) => (n.split('.').pop() || '').toLowerCase();

function wireFileDrop() {
  const overlay = document.getElementById('drop-overlay');
  const destLabel = overlay ? overlay.querySelector('.drop-dest') : null;
  let dragDepth = 0;

  // Only drops on the desktop BACKGROUND become uploads. Over an app window (e.g. the
  // Video Studio) we do NOT intercept: the iframe handles its own drop. The overlay is also
  // pointer-events:none (CSS), so it never covers the windows.
  const overWindow = (e) => !!(e.target && e.target.closest && e.target.closest('.win'));

  // Prevent the browser default (it would open the file) — but not over windows.
  // While a File Commander drag is in flight, the desktop is a drop zone: show the
  // cursore giusto (copia/sposta/collega) in base al modificatore tenuto premuto.
  const fcLive = () => fcDrag && (Date.now() - fcDrag.ts < 30000);   // honour a File Commander drag only while fresh
  document.addEventListener('dragover', (e) => {
    if (overWindow(e)) return;
    e.preventDefault();
    if (fcLive()) { try { e.dataTransfer.dropEffect = e.ctrlKey ? 'copy' : e.shiftKey ? 'move' : 'link'; } catch {} }
  });

  document.addEventListener('dragenter', (e) => {
    if (!e.dataTransfer || !e.dataTransfer.types.includes('Files')) return;
    fcDrag = null;                          // a real file-from-PC drag supersedes any stale FC session
    if (overWindow(e)) { if (overlay) overlay.classList.add('hidden'); return; }
    dragDepth++;
    if (dragDepth === 1 && overlay) overlay.classList.remove('hidden');
  });

  document.addEventListener('dragleave', (e) => {
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0 && overlay) overlay.classList.add('hidden');
  });

  document.addEventListener('drop', async (e) => {
    if (overWindow(e)) return;              // drop over an app window → it handles it, not us
    e.preventDefault();
    dragDepth = 0;
    if (overlay) overlay.classList.add('hidden');
    // A File Commander file dragged onto the desktop → copy/move/shortcut into /data/Desktop,
    // at the drop point. The payload came over postMessage (fcDrag); the modifier + position here.
    if (fcLive()) { const items = fcDrag.items; fcDrag = null; performFcDrop(dropOp(e), items, { x: e.clientX, y: e.clientY }); return; }
    fcDrag = null;                          // drop wasn't an FC drag → drop any stale session
    const files = e.dataTransfer ? Array.from(e.dataTransfer.files) : [];
    if (!files.length) return;

    // Video containers → must be converted: open Video Studio, do NOT upload them raw.
    const videos = files.filter((f) => VIDEO_SRC.has(fileExt(f.name)));
    const others = files.filter((f) => !VIDEO_SRC.has(fileExt(f.name)));
    if (videos.length) {
      const vs = byId('video-studio');
      if (vs) WM.open(vs);
      const names = videos.map((f) => f.name).join(', ');
      showToast(t('toast_video_studio', { count: videos.length, names }), '🎬', 'info', 9000);
    }

    // Everything else goes to the SD. Already-converted .nfv/.mp3 go to /data/Videos (ready to
    // play); the rest to /data/uploads. We pass the File straight to fetch so the
    // browser streams it and does not buffer the whole file in RAM.
    for (const file of others) {
      const ext = fileExt(file.name);
      const dir = (ext === 'nfv' || ext === 'mp3') ? '/data/Videos' : '/data/uploads';
      const targetPath = `${dir}/${file.name}`;
      if (destLabel) destLabel.textContent = targetPath;
      // Keep the long-lived toast's identity: dismissing container.lastElementChild removed whatever
      // toast happened to land LAST during the upload (a WS fault, another file's result) instead.
      const upToast = showToast(t('toast_uploading', { name: file.name }), '📤', 'info', 60000);
      try {
        await fs.write(targetPath, file);      // the File streams (never whole in RAM), atomic, space-checked
        if (upToast) removeToast(upToast);
        showToast(t('toast_upload_ok', { name: file.name }), '✅', 'success');
      } catch (err) {
        if (upToast) removeToast(upToast);
        showToast(t(err && err.code === 'offline' ? 'toast_net_err' : 'toast_upload_err', { name: file.name }), '❌', 'error');
      }
    }
  });
}

// Normalise any stored/received wallpaper value into one canonical descriptor shape so every code
// path (boot cache, device state, live message, another client's sync) is handled uniformly.
//   { type:'gradient', gradient:<css> } | { type:'color', color:<css> } | { type:'image', path, fit }
// A bare string is the legacy "image path" format. Anything unrecognised falls back to the default.
function normalizeWallpaper(w) {
  if (typeof w === 'string' && w) return { type: 'image', path: w, fit: 'cover' };
  if (w && typeof w === 'object') {
    if (w.type === 'console') return { type: 'console' };
    if (w.type === 'gradient' && w.gradient) return { type: 'gradient', gradient: String(w.gradient) };
    if (w.type === 'color' && w.color) return { type: 'color', color: String(w.color) };
    if (w.type === 'image' && w.path) {
      const fit = ['cover', 'contain', 'center', 'tile'].includes(w.fit) ? w.fit : 'cover';
      return { type: 'image', path: String(w.path), fit };
    }
  }
  return DEFAULT_WALLPAPER;
}

// Paint the desktop background. Colour/gradient are pure CSS (zero network — always work offline /
// in WASM). An image is served via /api/fs/read (the service worker keeps a DURABLE, deploy-surviving
// copy so it loads once and works offline thereafter); an opaque base colour sits UNDER it so an
// uncached image on an unreachable device shows a clean backdrop, never black. The full descriptor is
// cached locally for an instant, correct first paint on the next boot.
function applyWallpaper(w) {
  w = normalizeWallpaper(w);
  try { localStorage.setItem('nucleo.wallpaper.cache', JSON.stringify(w)); } catch {}
  const d = document.getElementById('desktop');
  if (!d) return;
  d.style.backgroundImage = '';
  d.style.backgroundColor = '';
  d.style.backgroundSize = '';
  d.style.backgroundPosition = '';
  d.style.backgroundRepeat = '';
  if (w.type === 'color') { d.style.backgroundColor = w.color; return; }
  if (w.type === 'gradient') { d.style.backgroundImage = w.gradient; return; }
  if (w.type === 'console') {
    // l'ultima immagine nota subito (cache locale), poi quella vera dal device;
    // sotto, sempre il gradiente: offline o senza sfondo il desktop non e' mai nero
    let url = '';
    try { url = localStorage.getItem('nucleo.wallpaper.console') || ''; } catch {}
    paintConsoleWallpaper(d, url);
    syncConsoleWallpaper();
    return;
  }
  // image
  d.style.backgroundColor = '#0a1020';   // underlay so an uncached/offline image never flashes black
  d.style.backgroundImage = `url("${fs.url(w.path)}")`;
  const fit = w.fit || 'cover';
  if (fit === 'tile') { d.style.backgroundSize = 'auto'; d.style.backgroundPosition = 'top left'; d.style.backgroundRepeat = 'repeat'; }
  else { d.style.backgroundSize = fit === 'center' ? 'auto' : fit; d.style.backgroundPosition = 'center'; d.style.backgroundRepeat = 'no-repeat'; }
}

// Lo sfondo della console sul desktop. url '' = la console non ne ha uno (o non
// risponde): resta il gradiente. L'URL porta la versione (v=), quindi un cambio in
// SISTEMA e' un URL nuovo e la cache del browser non mostra mai quello vecchio.
function paintConsoleWallpaper(d, url) {
  d.style.backgroundColor = '#0a1020';
  d.style.backgroundImage = url ? `url("${url}"), ${GRADIENT_WALLPAPER.gradient}` : GRADIENT_WALLPAPER.gradient;
  d.style.backgroundSize = 'cover'; d.style.backgroundPosition = 'center'; d.style.backgroundRepeat = 'no-repeat';
}
var consoleWpBusy = false;   // var: applyWallpaper gira gia' al boot, prima di questa riga (niente TDZ)
async function syncConsoleWallpaper() {
  if (consoleWpBusy || normalizeWallpaper(state.wallpaper).type !== 'console') return;
  consoleWpBusy = true;
  try {
    const r = await fetch('/api/wallpaper', { cache: 'no-store' });
    if (!r.ok) return;
    const url = (await r.json()).url || '';
    let old = ''; try { old = localStorage.getItem('nucleo.wallpaper.console') || ''; } catch {}
    if (url !== old) {
      try { localStorage.setItem('nucleo.wallpaper.console', url); } catch {}
      const d = document.getElementById('desktop'); if (d) paintConsoleWallpaper(d, url);
    }
  } catch {} finally { consoleWpBusy = false; }
}
// Cambiato sulla console mentre il browser e' aperto: lo si ricontrolla quando la
// scheda torna in primo piano e ogni minuto (una GET di poche decine di byte).
document.addEventListener('visibilitychange', () => { if (!document.hidden) syncConsoleWallpaper(); });
setInterval(() => { if (!document.hidden) syncConsoleWallpaper(); }, 60000);

// ===== Display controls — real, persisted Action Center (were dead placeholders) =====
// The Cardputer's TFT backlight is firmware-owned, so the brightness slider here dims the
// OPERATOR CONSOLE view itself — a genuine per-browser display setting (easy on the eyes at
// night, zero firmware round-trip). Eco trims the cosmetic animations to save the client GPU.
let dimEl = null;
function applyBrightness(v) {
  v = Math.max(20, Math.min(100, Number(v) || 100));         // never fully black the console out
  if (!dimEl) { dimEl = document.createElement('div'); dimEl.id = 'screen-dim'; document.body.appendChild(dimEl); }
  dimEl.style.opacity = String((100 - v) / 100 * 0.7);       // 100% → no dim, 20% → ~0.56 dim
  try { localStorage.setItem('nucleo.brightness', String(v)); } catch {}
}
function applyEco(on) {
  document.documentElement.classList.toggle('eco', !!on);
  try { localStorage.setItem('nucleo.eco', on ? '1' : '0'); } catch {}
}

// ── Toggles as FUNCTIONS, not click handlers ──────────────────────────────────────────────────
// Each of these is now reachable from two places (the Action Center tile and the search "actions"
// provider), so the state change and the tile repaint live together — otherwise toggling from
// search would leave the tile showing the old state.
function acTile(id, on) { const el = document.getElementById(id); if (el) el.classList.toggle('active', !!on); }
function toggleTheme() {
  const next = document.documentElement.dataset.theme !== 'light' ? 'light' : 'dark';
  applyTheme(next);
  acTile('ac-theme', next === 'dark');
  persistTheme(next);                                  // → /system/config/settings.json on the device
  return next;
}
function toggleEco() {
  const on = localStorage.getItem('nucleo.eco') !== '1';
  applyEco(on); acTile('ac-eco', on);
  return on;
}
function toggleNight() {
  if (!SysUI) return false;
  const on = SysUI.toggleNight();
  acTile('ac-night', on);
  return on;
}

// Resolve a desktop item to its display glyph + label (apps may be renamed/removed in the registry).
function itemGlyph(item) {
  if (item.type === 'app') { const a = byId(item.target); return a ? a.glyph : '❓'; }
  if (item.type === 'url') return '🔗';
  if (/\.lnk$/i.test(item.target)) return '🔗';     // a real .lnk shortcut file
  // file: borrow the associated app's glyph, else a generic document.
  const ext = (item.target.split('.').pop() || '').toLowerCase();
  const a = byId(state.assoc.default_open[ext]);
  return a ? a.glyph : '📄';
}
function isDefaultAppLabel(label, a) {
  const l = String(label).trim().toLowerCase();
  return l === String(a.name || '').toLowerCase() || l === String(a.id).replace(/[-_]+/g, ' ').toLowerCase();
}
function itemLabel(item) {
  if (item.type === 'app') {
    const a = byId(item.target);
    // Desktops seeded before app names were localised carry the manifest name as `label` — or, from an
    // older shell, the id title-cased ("Ir Remote", "Dosbox", seen on a real device). Both are defaults,
    // not renames, so they localise too. Any other label is the user's own and wins.
    if (item.label && !(a && isDefaultAppLabel(item.label, a))) return item.label;
    return a ? appName(a) : item.target;
  }
  if (item.label) return item.label;
  // a .lnk shows its name WITHOUT the extension (Windows shows the shortcut's display name).
  if (item.type === 'file') return item.target.split('/').pop().replace(/\.lnk$/i, '');
  return item.target;
}
// Open a desktop item according to its type.
function openItem(item) {
  if (item.type === 'app') { const a = byId(item.target); if (a) WM.open(a); return; }
  if (item.type === 'file') { openFile(item.target); return; }
  if (item.type === 'url') openUrlTarget(item.target, itemLabel(item));
}
// A URL shortcut (desktop item or .lnk) opens a web page in a NEW TAB, or a page of this device inside a
// window. Nothing else: a .lnk is a file any app with shared storage can write, so its target is
// untrusted — a javascript:/data: "route" in an unsandboxed iframe would run with the shell's origin
// (pairing cookie, key vault). Same-origin targets must be plain /apps/… paths.
// The page also INHERITS the trust of the app it belongs to: /apps/<id>/… runs exactly as sandboxed as app
// <id> does. A link window used to carry no created_by at all, so an agent app could write
// /data/Desktop/x.lnk → /apps/<itself>/www/index.html and be opened with the shell's origin. An id that is
// not installed, or not vouched for, gets the sandbox.
const SAME_ORIGIN_LINK = /^\/apps\/[A-Za-z0-9._~\/-]*(\?[A-Za-z0-9._~%&=+-]*)?$/;
async function openUrlTarget(target, label) {
  const tg = String(target || '').trim();
  if (/^https?:\/\//i.test(tg)) { window.open(tg, '_blank', 'noopener'); return; }
  const route = SAME_ORIGIN_LINK.test(tg) && !/(^|\/)\.\.(\/|\?|$)/.test(tg) ? tg : '';
  if (!route) { showToast(t('lnk_broken'), '⚠️', 'error'); return; }
  if (permsReady) { try { await permsReady; } catch {} }   // provenance first, then the frame
  const m = /^\/apps\/([^/?]+)/.exec(route);
  const owner = m ? byId(m[1]) : null;
  const trusted = !!owner && owner.trust === 'trusted' && !WM.isSandboxed(owner);
  WM.open({ permissions: [], id: 'link:' + route, name: label, route, glyph: '🔗', trust: trusted ? 'trusted' : 'sandbox',
    ...(owner && owner.created_by ? { created_by: owner.created_by } : {}) });
}

// Remember a freshly-opened file so it surfaces under Start → "Consigliati" (newest first,
// deduped, bounded). Persisted with the rest of the UI state so it follows the user across clients.
function pushRecent(path) {
  if (!path || typeof path !== 'string') return;
  state.recent = [{ path, ts: Date.now() }, ...state.recent.filter((r) => r.path !== path)].slice(0, RECENT_CAP);
  saveUiState();
  renderRecommended();
}

// The file each app was last opened with, by the shell (file.launch hands it over to sandboxed apps).
const launchGrants = new Map();
let fileSheetInst = null;
fs.onChange(() => { try { FsIndex.invalidate(); } catch {} });   // every write of this page, the broker's included
function fileSheet() {
  if (!fileSheetInst) fileSheetInst = createFileDialog({
    t,
    remember: (k, v) => { try { localStorage.setItem('nucleo.files.' + k, v); } catch {} },
    recall: (k) => { try { return localStorage.getItem('nucleo.files.' + k); } catch { return null; } },
  });
  return fileSheetInst;
}

// Launch `app` on `path`: the window opens with ?path=, and a sandboxed app may then read that one file
// (file.launch). opts.folder: `path` is a folder to show (File Commander), not a file to open.
function launchWith(app, path, opts = {}) {
  // A sandboxed app gets a file only where the Open sheet could have given it one (appbroker.js launchable): a
  // shortcut or an "open with" pointing into the OS's private folders opens nothing.
  if (!opts.folder && WM.isSandboxed(app) && !launchable(path)) { warnToast('lnk_protected'); return; }
  if (!opts.folder) {
    launchGrants.set(app.id, path);
    try { localStorage.setItem('nucleo.files.open.' + app.id, path.replace(/\/[^/]*$/, '') || '/data'); } catch {}   // Save as starts next to it
  }
  WM.open(app, 'path=' + encodeURIComponent(path));
}
// Which app opens which file (docs/files.md, "Opening files"): the apps' own declarations, the OS table, the user's
// choices, the "Open with" sheet — open-with.js and nucleo-assoc.js. One door for the desktop, File Commander,
// Recent, shortcuts and every app's os.openFile.
let openWithInst = null;
const OpenWithDeps = () => ({
  apps: () => state.apps,
  table: () => state.assoc.default_open,
  byId,
  appName,
  glyph,
  t,
  caps: () => Caps.info(),
  fallback: () => byId(state.assoc.fallback),
  launch: launchWith,
});
// Made on first use: refreshApps() may run before this part of the module has been evaluated.
var OpenWith = {   // var: hoisted, so an early refreshApps() finds it undefined instead of throwing
  get i() { if (!openWithInst) openWithInst = createOpenWith(OpenWithDeps()); return openWithInst; },
  openFile: (p, o) => OpenWith.i.openFile(p, o),
  handlers: (p) => OpenWith.i.handlers(p),
  invalidate: () => { if (openWithInst) openWithInst.invalidate(); },
};

// An app's icon as a URL an app window can show (same origin), or '' — for os.handlers.
function iconUrlOf(app) {
  if (!app || typeof app.icon !== 'string' || !app.icon) return '';
  if (app.icon.startsWith('data:image/') || app.icon.startsWith('/')) return app.icon;
  const base = (app.web_route || app.path || app.route || '/apps/' + app.id + '/').replace(/\/?$/, '/');
  return base + app.icon;
}
// Open a file with its app (opts.with: that app; opts.choose: the "Open with" sheet).
function openFile(path, opts = {}) {
  if (/\.lnk$/i.test(path) && !opts.choose) { openLnk(path); return; }   // a shortcut → resolve + open its target
  pushRecent(path);
  OpenWith.openFile(path, opts).catch((err) => { console.warn('[shell] open failed', err); return false; })
    .then((ok) => { if (!ok && !opts.choose) showToast(t('toast_no_app'), '⚠️', 'error'); });
}

// ===== Shortcut (.lnk) files — real Windows-style links that live on the SD =======================
// A NucleoOS shortcut is a small JSON file with a .lnk extension:
//   { schema:1, type:'app'|'file'|'url', target:<app-id | /sd/path | url>, label?, createdAt }
// The shell intercepts opening a .lnk and resolves it. The desktop MIRRORS the real /data/Desktop
// folder, so every file or .lnk placed there shows up as an icon — the Windows model where the
// Desktop is a real folder. Shortcuts created via drag/menus are written there as real files.
const DESKTOP_DIR = '/data/Desktop';
const PROTECTED_TARGET = /^\/(system|www|apps)(\/|$)|^\/data\/anima(\/|$)|(^|\/)\.\.(\/|$)/i;   // never link/copy/move these
const safeLnkBase = (s) => (String(s || 'Collegamento').replace(/\.lnk$/i, '').replace(/[\\/:*?"<>|]+/g, ' ').replace(/\s+/g, ' ').trim() || 'Collegamento');
function defaultLnkLabel(p) {
  if (p.type === 'app') { const a = byId(p.target); return a ? appName(a) : p.target; }
  if (p.type === 'url') { try { return new URL(p.target).hostname || p.target; } catch { return p.target; } }
  return (p.target.split('/').pop() || p.target);
}
const serializeLnk = (p) => JSON.stringify({ schema: 1, type: p.type, target: p.target, label: p.label || undefined, createdAt: Date.now() });
async function readLnk(path) {
  try {
    const j = await fs.readJSON(path, null);
    if (j && (j.type === 'app' || j.type === 'file' || j.type === 'url') && typeof j.target === 'string') return j;
  } catch {}
  return null;
}
// Resolve + open a .lnk. `depth` guards against a shortcut-to-shortcut chain or self-reference loop.
const warnToast = (key) => showToast(t(key), '⚠️', 'error');
async function openLnk(path, depth = 0) {
  if (depth > 4) { warnToast('lnk_broken'); return; }
  const l = await readLnk(path);
  if (!l) { warnToast('lnk_broken'); return; }
  if (l.type === 'app') { const a = byId(l.target); a ? WM.open(a) : warnToast('lnk_broken'); return; }
  if (l.type === 'url') { openUrlTarget(l.target, l.label || l.target); return; }
  // the same rule as making a shortcut: nothing that points into the system, an app's code or ANIMA's memory
  if (PROTECTED_TARGET.test(String(l.target || ''))) { warnToast('lnk_protected'); return; }
  if (/\.lnk$/i.test(l.target)) return openLnk(l.target, depth + 1);   // shortcut chain
  openFile(l.target);
}
// Mirror the real /data/Desktop folder onto the desktop: every file there becomes an icon, and an
// icon whose backing file vanished is pruned. Returns true if state.desktop changed. Safe when the
// folder doesn't exist yet (list returns empty).
async function reconcileDesktopFolder() {
  let entries = [];
  try {
    // Ensure the folder exists first, so the list is an empty 200 instead of a 404 the browser logs
    // as a red console error on every fresh-SD boot. mkdir is idempotent and the firmware only emits
    // fs.changed when it actually creates the dir (so this can't loop); on an unpaired session it just
    // 401s harmlessly and we fall through. Mirrors createDesktopShortcut's mkdir-then-use.
    await fs.mkdirp(DESKTOP_DIR).catch(() => {});
    entries = await fs.list(DESKTOP_DIR);                // never lists the layer's own temporary files
  } catch { return false; }
  const want = new Set(entries.filter((e) => e.type === 'file').map((e) => DESKTOP_DIR + '/' + e.name));
  const isFolderIcon = (it) => it.type === 'file' && typeof it.target === 'string' && it.target.startsWith(DESKTOP_DIR + '/');
  const before = state.desktop.length;
  state.desktop = state.desktop.filter((it) => !(isFolderIcon(it) && !want.has(it.target)));   // prune vanished
  let changed = state.desktop.length !== before;
  const have = new Set(state.desktop.filter((it) => it.type === 'file').map((it) => it.target));
  const taken = occupiedCells();
  for (const p of want) {
    if (have.has(p)) continue;
    const cell = firstFreeCell(taken); taken.add(cell.x + ',' + cell.y);
    state.desktop.push({ uid: uniqueUid('desk-' + p), type: 'file', target: p, x: cell.x, y: cell.y });
    changed = true;
  }
  return changed;
}
// Write a shortcut into /data/Desktop and surface it as an icon at `pos` (a {x,y} or null). The
// device's fs.changed echo also reconciles, but we add it immediately so the icon appears at once.
async function createDesktopShortcut(payload, pos) {
  if (payload.type === 'file' && PROTECTED_TARGET.test(payload.target)) { showToast(t('lnk_protected'), '⚠️', 'error'); return null; }
  const base = safeLnkBase(payload.label || defaultLnkLabel(payload));
  let path;
  // The write must have SUCCEEDED: a 500 (oom) / 504 (device busy) used to still add the icon and say "linked".
  try {
    path = await fs.uniquePath(DESKTOP_DIR, base + '.lnk');
    await fs.write(path, serializeLnk(payload), { overwrite: false });
  } catch { showToast(t('lnk_create_fail'), '⚠️', 'error'); return null; }
  const cell = pos ? nearestFreeCell(pos.x, pos.y, occupiedCells()) : firstFreeCell(occupiedCells());
  state.desktop.push({ uid: uniqueUid('desk-' + path), type: 'file', target: path, x: cell.x, y: cell.y });
  saveUiState(); renderDesktop();
  return path;
}
// A free destination path in `dir` for `name` (dedupes "file.txt" → "file (2).txt").
const uniqueDestPath = (dir, name) => fs.uniquePath(dir, name).catch(() => fs.joinPath(dir, name));

// ---- cross-window drag: a drag from the File Commander iframe dropped on the desktop ----
// The browser sandbox stops the iframe's dataTransfer from crossing the frame boundary, so the
// File Commander announces its drag payload over postMessage (fcDrag); the shell's own drop handler
// supplies the modifier (op) and the drop position. op: 'copy' (Ctrl) / 'move' (Shift) / 'shortcut'
// (Alt or no modifier — the desktop is a launcher surface, so the safe default is a link).
let fcDrag = null;        // { items:[{path,name,isDir}] } while a File Commander drag is in flight
const dropOp = (e) => e.ctrlKey ? 'copy' : e.shiftKey ? 'move' : 'shortcut';   // Alt or none → shortcut
async function performFcDrop(op, items, pos) {
  await fs.mkdirp(DESKTOP_DIR).catch(() => {});
  let cellSeed = pos, ok = 0;
  for (const it of (items || [])) {
    if (!it || !it.path) continue;
    if (PROTECTED_TARGET.test(it.path)) { showToast(t('lnk_protected'), '⚠️', 'error'); continue; }
    const cell = cellSeed ? nearestFreeCell(cellSeed.x, cellSeed.y, occupiedCells()) : firstFreeCell(occupiedCells());
    cellSeed = { x: cell.x + CELL, y: cell.y };                       // stagger multiple drops
    if (op === 'shortcut' || it.isDir) {                             // folders can only be linked, not byte-copied
      if (await createDesktopShortcut({ type: 'file', target: it.path, label: (it.name || '').replace(/\.lnk$/i, '') }, cell)) ok++;
      continue;
    }
    const dst = await uniqueDestPath(DESKTOP_DIR, it.name);
    try {
      // copy: on-device where the edition has /api/fs/copy, else read + write (nucleo-fs.js decides)
      if (op === 'move') await fs.move(it.path, dst);
      else await fs.copy(it.path, dst);
      state.desktop.push({ uid: uniqueUid('desk-' + dst), type: 'file', target: dst, x: cell.x, y: cell.y });
      ok++;
    } catch { showToast(t('drop_failed'), '⚠️', 'error'); }
  }
  if (ok) { saveUiState(); renderDesktop(); showToast(t(op === 'copy' ? 'drop_copied' : op === 'move' ? 'drop_moved' : 'drop_linked'), '✅', 'success'); }
}

// Desktop icons are freely positioned (Windows-style) and snap to a grid. Every icon
// gets a STABLE {x,y} the first time it is placed and that position is persisted to the
// device — so icons never silently reflow again (the old auto-flow recomputed layout from
// the live desktop height on every render, which made icons jump when the window resized,
// when another client with a different screen synced, or when a neighbour was dragged).
// Grid metrics scale with the user's icon size (View ▸ submenu). PAD (margin from the edges) is
// fixed; CELL/ICON_W/ICON_H are `let` so applyIconSize() can retune them — snap() and every helper
// read the live values. CSS vars on #desktop scale the actual icon boxes + glyph to match.
const ICON_SIZES = { sm: { cell: 84, w: 72, h: 76, glyph: 24 }, md: { cell: 98, w: 84, h: 92, glyph: 30 }, lg: { cell: 120, w: 104, h: 112, glyph: 42 } };
const PAD = 14;
let CELL = 98, ICON_W = 84, ICON_H = 92;
const snap = (v) => Math.max(0, Math.round((v - PAD) / CELL)) * CELL + PAD;
function applyIconSize() {
  const s = ICON_SIZES[state.iconSize] || ICON_SIZES.md;
  CELL = s.cell; ICON_W = s.w; ICON_H = s.h;
  const d = document.getElementById('desktop');
  if (d) { d.style.setProperty('--icon-w', s.w + 'px'); d.style.setProperty('--icon-h', s.h + 'px'); d.style.setProperty('--glyph-size', s.glyph + 'px'); }
}

// Desktop dimensions, with a sane fallback before first layout (clientHeight may be 0).
function desktopBox() {
  const d = document.getElementById('desktop');
  return { w: d.clientWidth || window.innerWidth, h: d.clientHeight || (window.innerHeight - 44) };
}
// Snapped cells already occupied by positioned items (optionally excluding some uids).
function occupiedCells(exclude) {
  const skip = exclude instanceof Set ? exclude : new Set(exclude ? [exclude] : []);
  const s = new Set();
  for (const it of state.desktop) {
    if (skip.has(it.uid) || it.x == null || it.y == null || !isShown(it)) continue;
    s.add(snap(it.x) + ',' + snap(it.y));
  }
  return s;
}
// First free grid cell, filling top-to-bottom then left-to-right (column-first), like Windows.
function firstFreeCell(taken) {
  const rows = Math.max(1, Math.floor((desktopBox().h - PAD) / CELL));
  for (let slot = 0; slot < 5000; slot++) {
    const x = PAD + Math.floor(slot / rows) * CELL, y = PAD + (slot % rows) * CELL;
    if (!taken.has(x + ',' + y)) return { x, y };
  }
  return { x: PAD, y: PAD };
}
// Nearest free cell to a desired position (ring search) — used on drop to avoid stacking.
function nearestFreeCell(px, py, taken) {
  const x0 = snap(px), y0 = snap(py);
  if (!taken.has(x0 + ',' + y0)) return { x: x0, y: y0 };
  for (let r = 1; r < 40; r++) {
    for (let dx = -r; dx <= r; dx++) for (let dy = -r; dy <= r; dy++) {
      if (Math.max(Math.abs(dx), Math.abs(dy)) !== r) continue;     // ring perimeter only
      const x = Math.max(PAD, x0 + dx * CELL), y = Math.max(PAD, y0 + dy * CELL);
      if (!taken.has(x + ',' + y)) return { x, y };
    }
  }
  return { x: x0, y: y0 };
}
// Clamp a position into the visible desktop for DISPLAY only (stored x/y stays authoritative,
// so a small screen never rewrites the shared layout used by a larger one).
function clampPos(x, y) {
  const { w, h } = desktopBox();
  if (w < ICON_W || h < ICON_H) return { x, y };          // not laid out yet
  return { x: Math.min(Math.max(0, x), w - ICON_W), y: Math.min(Math.max(0, y), h - ICON_H) };
}
// Assign a stable cell to every icon that lacks one; returns true if anything changed.
// A desktop item is SHOWN unless it is a shortcut to an app that is not installed/enabled right now
// (disabled services like Swarm, an uninstalled test app). Those used to render as a red "?" that did
// nothing on double-click. They are hidden, not deleted: re-enable the app and the icon is back in place.
function isShown(it) { return !(it && it.type === 'app' && !byId(it.target)); }
function assignMissingPositions() {
  const taken = occupiedCells();
  let changed = false;
  for (const it of state.desktop) {
    if (it.x != null && it.y != null) continue;
    const cell = firstFreeCell(taken);
    it.x = cell.x; it.y = cell.y; taken.add(cell.x + ',' + cell.y);
    changed = true;
  }
  return changed;
}

const selIcons = new Set();   // selected desktop item uids (Windows-style multi-select)
let iconAnchor = -1;          // anchor index for Shift-range

// A change of selection only: the icons stay as they are and only their highlight follows. Rebuilding the whole
// desktop for it (as every click on it did) made every icon blink back from empty, and replaced the icon under the
// pointer between the two clicks of a double click.
function paintSelection() {
  document.querySelectorAll('#desktop .icon').forEach((el) => el.classList.toggle('sel', selIcons.has(el.dataset.uid)));
}
function renderDesktop() {
  const d = document.getElementById('desktop');
  d.innerHTML = '';
  // Pin down any icon that has no position yet, then persist once. After this an icon's
  // position is fixed until the user drags it — renders, resizes and cross-client syncs
  // no longer move it.
  if (assignMissingPositions()) saveUiState();
  if (state.autoArrange && layoutGrid()) saveUiState();   // auto-arrange: re-flow into a clean grid
  for (const uid of [...selIcons]) if (!state.desktop.some((i) => i.uid === uid)) selIcons.delete(uid);  // drop stale
  const visualTaken = new Set();
  
  state.desktop.forEach((item, idx) => {
    if (!isShown(item)) return;
    let px = snap(item.x), py = snap(item.y);
    const { w, h } = desktopBox();
    if (w >= ICON_W && h >= ICON_H) {
      // Visual clamp: maxPx/maxPy computed with Math.floor (not snap/round) to guarantee
      // the icon ALWAYS fits in the viewport. snap() with round can exceed w-ICON_W by
      // a few pixels, which made the anti-overlap loop break immediately without
      // the de-overlap ever running, leaving several icons in the same cell (visual overlap).
      const maxPx = PAD + Math.max(0, Math.floor((w - PAD - ICON_W) / CELL)) * CELL;
      const maxPy = PAD + Math.max(0, Math.floor((h - PAD - ICON_H) / CELL)) * CELL;
      px = Math.min(snap(item.x), maxPx);
      py = Math.min(snap(item.y), maxPy);
      // Anti-overlap: advance row→column without ever stopping on px > viewport.
      // Excess icons (viewport too small) go off-screen and disappear via
      // overflow:hidden — never overlapped. On the next renderDesktop (window grows)
      // the original coordinates from state.desktop.{x,y} are restored.
      let guard = 0;
      while (visualTaken.has(px + ',' + py) && ++guard < 2000) {
        py += CELL;
        if (py > maxPy) { py = PAD; px += CELL; }
      }
    }
    visualTaken.add(px + ',' + py);
    const pos = { x: px, y: py };
    
    const el = document.createElement('div');
    el.className = 'icon' + (selIcons.has(item.uid) ? ' sel' : ''); el.tabIndex = 0;
    el.dataset.uid = item.uid;
    el.style.left = pos.x + 'px'; el.style.top = pos.y + 'px';
    const label = itemLabel(item);
    el.title = label;                                  // full name on hover (long labels are clamped to 2 lines)
    el.setAttribute('role', 'button'); el.setAttribute('aria-label', label);
    el.innerHTML = `<div class="glyph">${itemGlyph(item)}</div><div class="label">${escapeHtml(label)}</div>`;
    el.addEventListener('click', (e) => iconClick(e, item, idx));
    el.addEventListener('dblclick', () => openItem(item));
    el.addEventListener('keydown', (e) => {
      // Handle these on the focused icon and stop them here, so the global osKeydown /
      // desktopNavKey don't ALSO act on the same key (e.g. opening the item twice on Enter).
      if (e.key === 'Enter') { e.stopPropagation(); openItem(item); }
      else if (e.key === 'Delete') { e.stopPropagation(); removeSelectedIcons(); }
      else if (e.key === 'F2') { e.preventDefault(); e.stopPropagation(); beginRename(item.uid); }
    });
    el.addEventListener('contextmenu', (e) => {
      e.preventDefault(); e.stopPropagation();
      if (!selIcons.has(item.uid)) { selIcons.clear(); selIcons.add(item.uid); iconAnchor = idx; paintSelection(); }
      iconMenu(e, item);
    });
    dragIcon(el, item);
    d.appendChild(el);
  });
  d.querySelectorAll('.icon .label').forEach(fitLabel);
}

// Shrink-to-fit for desktop labels (the smartwatch trick): a single word wider than the label has no
// break point left but the letter it hits ("Systemmonit|or") — and hyphens:auto only helps where the
// browser happens to ship that language's dictionary. Pick the LARGEST of 12/11/10 px at which every
// word fits on its line (a soft hyphen in the catalog name offers a break) and the name fits two lines.
let fitCtx = null;
function fitLabel(el) {
  el.style.fontSize = '';
  const maxW = el.clientWidth - 8;                 // .label has 4px side padding
  if (maxW <= 0) return;
  const cs = getComputedStyle(el);
  fitCtx = fitCtx || document.createElement('canvas').getContext('2d');
  const pieces = el.textContent.split(/[ \t\n]+/).flatMap((w) => {   // not \s: a no-break space keeps "À proximité" together
    const p = w.split('­');
    return p.map((s, i) => (i < p.length - 1 ? s + '-' : s));
  });
  for (const px of [12, 11, 10]) {
    fitCtx.font = `${cs.fontWeight} ${px}px ${cs.fontFamily}`;
    const widest = Math.max(0, ...pieces.map((s) => fitCtx.measureText(s).width));
    if (widest > maxW && px > 10) continue;
    if (px !== 12) el.style.fontSize = px + 'px';
    if (el.scrollHeight <= el.clientHeight + 1 || px === 10) return;   // fits the 2-line clamp
  }
}

// Click an icon: plain = select only it; Ctrl = toggle; Shift = range from the anchor.
function iconClick(e, item, idx) {
  if (draggedRecently) return;                // a drag just moved the group; don't reset selection
  if (e.ctrlKey || e.metaKey) {
    selIcons.has(item.uid) ? selIcons.delete(item.uid) : selIcons.add(item.uid); iconAnchor = idx;
  } else if (e.shiftKey && iconAnchor >= 0) {
    const [a, b] = [Math.min(iconAnchor, idx), Math.max(iconAnchor, idx)];
    selIcons.clear(); for (let k = a; k <= b; k++) selIcons.add(state.desktop[k].uid);
  } else { selIcons.clear(); selIcons.add(item.uid); iconAnchor = idx; }
  paintSelection();
}
function selectAllIcons() { state.desktop.forEach((i) => selIcons.add(i.uid)); paintSelection(); }
// Remove desktop icons. A folder-backed icon (a file or .lnk living in /data/Desktop) IS the real
// thing on the SD, so removing it deletes that file: a .lnk (just a pointer) goes silently; a real
// FILE asks first, since deleting it loses data. App icons / legacy entries only drop their ui-state.
async function removeIcons(uids) {
  const items = uids.map((u) => state.desktop.find((x) => x.uid === u)).filter((it) => it && !isFixed(it));
  if (!items.length) return;
  const backed = (it) => it.type === 'file' && typeof it.target === 'string' && it.target.startsWith(DESKTOP_DIR + '/');
  const realFiles = items.filter((it) => backed(it) && !/\.lnk$/i.test(it.target));
  if (realFiles.length) {
    const name = realFiles.length === 1 ? realFiles[0].target.split('/').pop() : realFiles.length + '';
    if (!await osConfirm({ title: t('del_file_title'), body: t('del_file_body', { name }), okText: t('delete'), danger: true })) return;
  }
  const removable = new Set();
  for (const it of items) {
    if (backed(it)) {
      // a real file goes to the Recycle Bin (fs.trash), never straight off the device
      try { await (/\.lnk$/i.test(it.target) ? fs.remove(it.target) : fs.trash(it.target)); }
      catch (e) { showToast(e && e.code === 'denied' ? t('lnk_protected') : t('del_trash_failed'), '⚠️', 'error'); continue; }
    }
    removable.add(it.uid);
  }
  state.desktop = state.desktop.filter((x) => !removable.has(x.uid));
  selIcons.clear(); saveUiState(); renderDesktop();
}
function removeSelectedIcons() { if (selIcons.size) removeIcons([...selIcons]); }

// Drag an icon to reposition it; on drop, snap to the grid and persist {x,y} to the device.
// If the icon is part of a multi-selection, the whole group moves together (Windows-style). A
// dashed "drop ghost" tracks the primary icon's target cell so the landing spot is always clear.
let draggedRecently = false;       // suppress the click that fires right after a drag
function dropGhost() {
  let g = document.getElementById('drop-ghost');
  if (!g) { g = document.createElement('div'); g.id = 'drop-ghost'; g.className = 'drop-ghost'; }
  return g;
}
function dragIcon(el, item) {
  let sx, sy, down = false, moving = false, group = [], ghost = null;
  el.addEventListener('pointerdown', (e) => {
    if (e.button !== 0 || state.autoArrange) return;   // auto-arrange locks icons to the grid
    down = true; moving = false; sx = e.clientX; sy = e.clientY;
    const uids = selIcons.has(item.uid) && selIcons.size > 1 ? [...selIcons] : [item.uid];
    group = uids.map((uid) => {
      const g = document.querySelector(`#desktop .icon[data-uid="${CSS.escape(uid)}"]`);
      return g && { uid, el: g, ox: g.offsetLeft, oy: g.offsetTop };
    }).filter(Boolean);
    try { el.setPointerCapture(e.pointerId); } catch {}   // best-effort; not required for the drag to work
  });
  el.addEventListener('pointermove', (e) => {
    if (!down) return;
    if (!moving && Math.abs(e.clientX - sx) + Math.abs(e.clientY - sy) < 5) return;  // ignore micro-moves (it's a click)
    if (!moving) { moving = true; ghost = dropGhost(); document.getElementById('desktop').appendChild(ghost); }
    const dx = e.clientX - sx, dy = e.clientY - sy;
    const { w, h } = desktopBox();
    for (const g of group) {
      g.el.classList.add('dragging');
      // Clamp the box fully inside the desktop on BOTH axes so it can't be dropped off-screen.
      g.el.style.left = Math.max(0, Math.min(g.ox + dx, w - ICON_W)) + 'px';
      g.el.style.top = Math.max(0, Math.min(g.oy + dy, h - ICON_H)) + 'px';
    }
    if (ghost && group[0]) {                              // preview the primary icon's landing cell
      const taken = occupiedCells(new Set(group.map((g) => g.uid)));
      const cell = nearestFreeCell(group[0].el.offsetLeft, group[0].el.offsetTop, taken);
      ghost.style.left = cell.x + 'px'; ghost.style.top = cell.y + 'px';
    }
  });
  const end = () => {
    if (!down) return;
    down = false;
    if (ghost) { ghost.remove(); ghost = null; }
    if (!moving) return;
    draggedRecently = true; setTimeout(() => { draggedRecently = false; }, 0);   // don't let the click reset selection
    // Drop each dragged icon onto the nearest free cell so they never stack on a neighbour.
    const taken = occupiedCells(new Set(group.map((g) => g.uid)));
    for (const g of group) {
      const it = state.desktop.find((x) => x.uid === g.uid);
      if (!it) continue;
      const cell = nearestFreeCell(g.el.offsetLeft, g.el.offsetTop, taken);
      it.x = cell.x; it.y = cell.y; taken.add(cell.x + ',' + cell.y);
    }
    saveUiState(); renderDesktop();              // persist final positions + repaint
  };
  el.addEventListener('pointerup', end);
  el.addEventListener('pointercancel', end);
}

// ---- desktop shortcut management (deletable icons + Windows-style shortcuts) ----
const uniqueUid = (base) => { let u = base, i = 2; while (state.desktop.some((x) => x.uid === u)) u = base + '-' + i++; return u; };

function addItem(item) {
  item.uid = uniqueUid(item.uid || (item.type + '-' + item.target));
  state.desktop = [...state.desktop, item];
  saveUiState(); renderDesktop();
}
function removeItem(uid) { removeIcons([uid]); }
// Inline rename (F2 / context menu): the label turns into an input in place — no jarring native
// prompt(). Enter or blur commits, Esc cancels; an empty value falls back to the item's default name.
function beginRename(uid) {
  const item = state.desktop.find((x) => x.uid === uid); if (!item) return;
  const el = document.querySelector(`#desktop .icon[data-uid="${CSS.escape(uid)}"]`); if (!el) return;
  const labelEl = el.querySelector('.label'); if (!labelEl || el.querySelector('.rename')) return;
  const input = document.createElement('input');
  input.className = 'rename'; input.value = itemLabel(item); input.spellcheck = false;
  labelEl.replaceWith(input);
  input.focus(); input.select();
  const backed = item.type === 'file' && typeof item.target === 'string' && item.target.startsWith(DESKTOP_DIR + '/');
  let done = false;
  const commit = async (save) => {
    if (done) return; done = true;
    const v = save ? input.value.trim() : '';
    // A folder-backed icon IS a real file: renaming it renames the file on the SD (keeping its
    // extension), so File Commander and the desktop stay in agreement. Others just relabel.
    if (save && v && backed) {
      const cur = item.target.split('/').pop();
      const ext = (cur.match(/\.[^.]+$/) || [''])[0];                 // preserve .lnk / .txt / …
      const base = safeLnkBase(v);
      if (base && base + ext !== cur) {
        const dst = await uniqueDestPath(DESKTOP_DIR, base + ext);
        try {
          await fs.move(item.target, dst);
          item.target = dst; item.uid = uniqueUid('desk-' + dst); item.label = undefined; saveUiState();
        } catch (e) { if (e && e.code === 'denied') showToast(t('lnk_protected'), '⚠️', 'error'); }
      }
    } else if (save) {
      // Committing an app icon's own default name (F2 → Enter) is not a rename: keep it unlabelled so
      // it goes on following the UI language.
      const a = item.type === 'app' ? byId(item.target) : null;
      item.label = (v && !(a && (v === appName(a) || v === a.name))) ? v : undefined;
      saveUiState();
    }
    renderDesktop();
  };
  input.addEventListener('keydown', (e) => {                // swallow OS shortcuts while typing a name
    e.stopPropagation();
    if (e.key === 'Enter') { e.preventDefault(); commit(true); }
    else if (e.key === 'Escape') { e.preventDefault(); commit(false); }
  });
  input.addEventListener('blur', () => commit(true));
  input.addEventListener('pointerdown', (e) => e.stopPropagation());   // don't start a drag from the field
}

// Re-flow icons into a clean column-first grid in their current order (mutates x/y only; no save/
// render). Returns true if anything moved — callers decide when to persist + repaint.
function layoutGrid() {
  const taken = new Set(); let changed = false;
  for (const it of state.desktop) {
    if (!isShown(it)) continue;                  // a hidden (uninstalled-app) icon must not hold a grid cell
    const cell = firstFreeCell(taken);
    if (it.x !== cell.x || it.y !== cell.y) { it.x = cell.x; it.y = cell.y; changed = true; }
    taken.add(cell.x + ',' + cell.y);
  }
  return changed;
}
function arrangeIcons() { if (layoutGrid()) saveUiState(); renderDesktop(); }
// Sort the desktop order then re-flow into the grid (Windows "Sort by ▸"). 'date' keeps the array's
// natural insertion order (≈ when each shortcut was added) and just re-aligns it.
function sortDesktop(by) {
  const coll = new Intl.Collator(I18N.locale());
  const typeRank = { app: 0, file: 1, url: 2 };
  const arr = [...state.desktop];
  if (by === 'name') arr.sort((a, b) => coll.compare(itemLabel(a), itemLabel(b)));
  else if (by === 'type') arr.sort((a, b) => ((typeRank[a.type] ?? 9) - (typeRank[b.type] ?? 9)) || coll.compare(itemLabel(a), itemLabel(b)));
  // Giochi per primi: le app da gioco in testa, nell'ordine in cui servono, poi
  // tutto il resto per nome. Un gesto del menu, mai automatico: le icone le mette
  // l'utente.
  else if (by === 'games') {
    const G = ['library', 'console', 'games', 'roms', 'store', 'dosbox', 'dos-importer', 'cast'];
    const rank = (i) => { const k = i.type === 'app' ? G.indexOf(i.target) : -1; return k < 0 ? 99 : k; };
    arr.sort((a, b) => (rank(a) - rank(b)) || coll.compare(itemLabel(a), itemLabel(b)));
  }
  state.desktop = arr;
  layoutGrid(); saveUiState(); renderDesktop();
}
// Change icon scale (View ▸). A different cell size needs a re-flow so nothing overlaps on the new grid.
function setIconSize(sz) {
  if (state.iconSize === sz) return;
  state.iconSize = sz; applyIconSize(); layoutGrid(); saveUiState(); renderDesktop();
}
function toggleAutoArrange() {
  state.autoArrange = !state.autoArrange;
  if (state.autoArrange) layoutGrid();
  saveUiState(); renderDesktop();
}
function openSelected() {
  for (const uid of selIcons) { const it = state.desktop.find((x) => x.uid === uid); if (it) openItem(it); }
}
// Read-only properties sheet for a desktop item.
function itemProperties(item) {
  const typeLbl = item.type === 'app' ? t('type_app') : item.type === 'file' ? t('type_file') : t('type_url');
  const rows = [[t('name'), itemLabel(item)], [t('type'), typeLbl], [t('prop_target'), item.target]];
  if (item.x != null) rows.push([t('prop_position'), `${snap(item.x)}, ${snap(item.y)}`]);
  if (item.type === 'file') {
    const ext = (item.target.split('.').pop() || '').toLowerCase();
    const a = byId(state.assoc.default_open[ext]); rows.push([t('prop_app'), a ? appName(a) : t('none')]);
  }
  osInfo({ title: itemLabel(item), glyph: itemGlyph(item), rows });
}
async function newFileShortcut() {
  const p = await osPrompt({ title: t('dlg_newfile_title'), glyph: '📄', label: t('prompt_new_file_path'), okText: t('dlg_create') });
  if (p && p.trim()) createDesktopShortcut({ type: 'file', target: p.trim() }, null);
}
async function newLinkShortcut() {
  const u = await osPrompt({ title: t('dlg_newlink_title'), glyph: '🔗', label: t('prompt_link_url'), okText: t('dlg_create') });
  if (u && u.trim()) createDesktopShortcut({ type: 'url', target: u.trim() }, null);
}
// "New ▸ Shortcut…" — one field that accepts an app id, an SD path, or a URL; the type is detected.
async function newShortcut() {
  const v = (await osPrompt({ title: t('dlg_shortcut_title'), glyph: '🔗', label: t('dlg_shortcut_label'), okText: t('dlg_create') }) || '').trim();
  if (!v) return;
  const type = /^https?:\/\//i.test(v) ? 'url' : v.startsWith('/') ? 'file' : byId(v) ? 'app' : 'url';
  createDesktopShortcut({ type, target: v }, null);
}
async function confirmReset() {
  if (await osConfirm({ title: t('reset_title'), body: t('reset_body'), okText: t('reset_ok'), danger: true })) {
    state.desktop = seedDesktop(); selIcons.clear(); saveUiState(); renderDesktop();
  }
}

// Context menu on an icon: Open / Rename / Properties / Remove (the app stays installed). On a
// multi-selection it collapses to bulk actions (open all / remove all).
function iconMenu(e, item) {
  if (selIcons.size > 1) {
    return showCtx(e.clientX, e.clientY, [
      { label: t('ctx_open_all', { n: selIcons.size }), glyph: '📂', fn: () => openSelected() },
      { sep: true },
      { label: t('ctx_remove_multi', { n: selIcons.size }), glyph: '🗑️', danger: true, fn: () => removeSelectedIcons() },
    ]);
  }
  const isApp = item.type === 'app';
  const isWebUrl = item.type === 'url' && /^https?:\/\//i.test(item.target);
  const isDoc = item.type === 'file' && !/\.lnk$/i.test(item.target);
  showCtx(e.clientX, e.clientY, [
    { label: t('open'), glyph: '↗', fn: () => openItem(item) },
    isDoc ? { label: t('ow_title') + '…', glyph: '', fn: () => openFile(item.target, { choose: true }) } : null,
    isWebUrl ? { label: t('ctx_open_new'), glyph: '🔗', fn: () => window.open(item.target, '_blank', 'noopener') } : null,
    isApp ? { label: state.pins.includes(item.target) ? t('ctx_unpin_taskbar') : t('ctx_pin_taskbar'), glyph: '📌', fn: () => togglePin(item.target) } : null,
    { label: t('ctx_rename'), glyph: '✏️', fn: () => beginRename(item.uid) },
    { label: t('ctx_properties'), glyph: 'ℹ️', fn: () => itemProperties(item) },
    isFixed(item) ? null : { sep: true },
    isFixed(item) ? null : { label: t('ctx_remove_desktop'), glyph: '🗑️', danger: true, fn: () => removeItem(item.uid) },
    // Solo le app venute dallo Store: quelle di sistema non hanno questa voce
    isApp && byId(item.target) && byId(item.target).store
      ? { label: t('ctx_uninstall'), glyph: '🧹', danger: true, fn: () => uninstallApp(byId(item.target)) } : null,
  ].filter(Boolean));
}

// Context menu on the empty desktop: View / Sort / Refresh / New / Reset, with nested submenus.
function desktopMenu(e) {
  const onDesktop = new Set(state.desktop.filter((x) => x.type === 'app').map((x) => x.target));
  const addable = state.apps.filter((a) => !onDesktop.has(a.id));
  showCtx(e.clientX, e.clientY, [
    { label: t('ctx_view'), glyph: '🖼', sub: [
      { label: t('ctx_view_sm'), check: state.iconSize === 'sm', fn: () => setIconSize('sm') },
      { label: t('ctx_view_md'), check: state.iconSize === 'md', fn: () => setIconSize('md') },
      { label: t('ctx_view_lg'), check: state.iconSize === 'lg', fn: () => setIconSize('lg') },
      { sep: true },
      { label: t('ctx_autoarrange'), check: state.autoArrange, fn: () => toggleAutoArrange() },
      { label: t('ctx_align_grid'), fn: () => arrangeIcons() },
    ] },
    { label: t('ctx_sort'), glyph: '↕', sub: [
      { label: t('ctx_sort_name'), fn: () => sortDesktop('name') },
      { label: t('ctx_sort_type'), fn: () => sortDesktop('type') },
      { label: t('ctx_sort_date'), fn: () => sortDesktop('date') },
      // "Games first" only where the edition ships the game apps (Handheld: library / console).
      ...((byId('library') || byId('console')) ? [{ label: t('ctx_sort_games'), fn: () => sortDesktop('games') }] : []),
    ] },
    { label: t('ctx_refresh'), glyph: '🔄', fn: () => renderDesktop() },
    { label: t('ac_keys_title'), glyph: '⌨', fn: () => { if (SysUI) SysUI.showShortcuts(); } },
    { sep: true },
    { label: t('ctx_new'), glyph: '✚', sub: [
      { label: t('ctx_new_shortcut'), glyph: '🔗', fn: () => newShortcut() },
      { label: t('ctx_new_app_shortcut'), glyph: '▦', disabled: !addable.length, fn: () => pickAppMenu(e, addable) },
      { label: t('ctx_new_file_shortcut'), glyph: '📄', fn: () => newFileShortcut() },
      { label: t('ctx_new_link'), glyph: '🔗', fn: () => newLinkShortcut() },
    ] },
    { sep: true },
    { label: t('ctx_reset_apps'), glyph: '♻', danger: true, fn: () => confirmReset() },
  ]);
}
function pickAppMenu(e, apps) {
  showCtx(e.clientX, e.clientY, apps.map((a) => ({
    label: appName(a), glyph: a.glyph, fn: () => addItem({ type: 'app', target: a.id }),
  })));
}

// ---- context-menu widget: nested submenus + checkmarks + full keyboard navigation ----
// Entry shape (all back-compatible — old callers pass a flat list and still work):
//   { label, glyph?, fn, sep?, danger?, disabled?, sub?:[entries], check? }
let ctxLayers = [];                 // open menus, root first; submenus are <body>-appended siblings
let ctxKeyBound = false;

function ctxItemHTML(en) {
  const g = `<span class="g">${en.glyph || ''}</span>`;
  const tail = en.sub ? '<span class="chev">›</span>' : (en.check ? '<span class="ck">✓</span>' : '');
  return g + `<span class="lbl">${escapeHtml(en.label)}</span>` + tail;
}
function buildLayer(el, entries, depth) {
  el.innerHTML = ''; el.setAttribute('role', 'menu');
  const layer = { el, depth, items: [], focus: -1 };
  for (const en of entries) {
    if (en.sep) { const s = document.createElement('div'); s.className = 'ctx-sep'; el.appendChild(s); continue; }
    const it = document.createElement('div');
    it.className = 'ctx-item' + (en.danger ? ' danger' : '') + (en.disabled ? ' disabled' : '') + (en.sub ? ' has-sub' : '');
    it.setAttribute('role', 'menuitem'); if (en.sub) it.setAttribute('aria-haspopup', 'true');
    it.innerHTML = ctxItemHTML(en);
    const idx = layer.items.length;
    it.addEventListener('mouseenter', () => { setFocus(layer, idx); if (en.sub) openSub(layer, layer.items[idx]); else closeDeeperThan(depth); });
    it.addEventListener('click', (ev) => { ev.stopPropagation(); activate(layer, layer.items[idx]); });
    el.appendChild(it);
    layer.items.push({ el: it, en, idx });
  }
  return layer;
}
function placeMenu(el, x, y) {
  el.classList.remove('hidden');
  const r = el.getBoundingClientRect();
  el.style.left = Math.max(6, Math.min(x, window.innerWidth - r.width - 6)) + 'px';
  el.style.top = Math.max(6, Math.min(y, window.innerHeight - r.height - 6)) + 'px';
}
function showCtx(x, y, entries) {
  hideCtx();                                  // reset any previous menu + submenus
  const root = document.getElementById('ctxmenu');
  ctxLayers = [buildLayer(root, entries, 0)];
  placeMenu(root, x, y);
  if (!ctxKeyBound) { document.addEventListener('keydown', ctxKey, true); ctxKeyBound = true; }
}
function hideCtx() {
  ctxLayers = [];
  // Remove EVERY body-level submenu, including any that a hover/event race left untracked, so
  // layers can never accumulate. The root #ctxmenu is excluded — it's a permanent node we just hide.
  document.querySelectorAll('body > .ctx:not(#ctxmenu)').forEach((el) => el.remove());
  const root = document.getElementById('ctxmenu');
  if (root) { root.classList.add('hidden'); root.innerHTML = ''; }
  if (ctxKeyBound) { document.removeEventListener('keydown', ctxKey, true); ctxKeyBound = false; }
}
function closeDeeperThan(depth) {
  while (ctxLayers.length && ctxLayers[ctxLayers.length - 1].depth > depth) ctxLayers.pop().el.remove();
}
function openSub(layer, item) {
  if (!item.en.sub) return null;
  closeDeeperThan(layer.depth);               // collapse any sibling submenu first
  const el = document.createElement('div'); el.className = 'ctx'; document.body.appendChild(el);
  const child = buildLayer(el, item.en.sub, layer.depth + 1);
  const r = item.el.getBoundingClientRect();
  el.classList.remove('hidden');
  const w = el.getBoundingClientRect().width;
  let x = r.right - 4; if (x + w > window.innerWidth - 6) x = r.left - w + 4;   // flip to the left if no room
  placeMenu(el, x, r.top - 6);
  ctxLayers.push(child);
  return child;
}
function setFocus(layer, idx) { layer.items.forEach((it, i) => it.el.classList.toggle('focus', i === idx)); layer.focus = idx; }
function moveFocus(layer, dir) {
  const n = layer.items.length; if (!n) return;
  let i = layer.focus;
  for (let k = 0; k < n; k++) { i = (i + dir + n) % n; if (!layer.items[i].en.disabled) return setFocus(layer, i); }
}
function activate(layer, item) {
  const en = item && item.en; if (!en || en.disabled) return;
  if (en.sub) { const child = openSub(layer, item); if (child) moveFocus(child, 1); return; }
  hideCtx(); en.fn();
}
// Keyboard model: ↑/↓ (+ Tab) move, Home/End jump, →/Enter open submenu or activate, ←/Esc step back.
// Bound in capture phase so it pre-empts the global osKeydown (e.g. its own Escape handler).
function ctxKey(e) {
  if (!ctxLayers.length) return;
  const layer = ctxLayers[ctxLayers.length - 1], k = e.key;
  const stop = () => { e.preventDefault(); e.stopPropagation(); };
  if (k === 'ArrowDown' || (k === 'Tab' && !e.shiftKey)) { stop(); moveFocus(layer, 1); }
  else if (k === 'ArrowUp' || (k === 'Tab' && e.shiftKey)) { stop(); moveFocus(layer, -1); }
  else if (k === 'Home') { stop(); layer.focus = -1; moveFocus(layer, 1); }
  else if (k === 'End') { stop(); layer.focus = 0; moveFocus(layer, -1); }
  else if (k === 'ArrowRight') { const it = layer.items[layer.focus]; if (it && it.en.sub) { stop(); const c = openSub(layer, it); if (c) moveFocus(c, 1); } }
  else if (k === 'ArrowLeft') { if (ctxLayers.length > 1) { stop(); closeDeeperThan(layer.depth - 1); } }
  else if (k === 'Enter' || k === ' ') { const it = layer.items[layer.focus]; if (it) { stop(); activate(layer, it); } }
  else if (k === 'Escape') { stop(); if (ctxLayers.length > 1) closeDeeperThan(layer.depth - 1); else hideCtx(); }
}

// ---- generic OS modal: styled prompt / confirm / properties (replaces native prompt()/confirm()) ----
// Resolves to the input string (prompt), true/false (confirm), or true (info). Enter = OK, Esc /
// backdrop = cancel. One modal at a time; the scrim element is reused. A modal opened while another is up
// CANCELS the older one first: its DOM was replaced but its capture-phase keydown listener lived on, so the
// next Enter — meant for the new box — resolved the hidden one as confirmed ("reset the desktop?").
let osModalCancel = null;
function osModal({ title, glyph, bodyHTML = '', withInput, value, placeholder, okText, cancelText, danger, okOnly, password }) {
  if (osModalCancel) { const c = osModalCancel; osModalCancel = null; c(); }
  return new Promise((resolve) => {
    const scrim = document.getElementById('os-modal-scrim');
    const box = document.createElement('div');
    box.className = 'os-modal'; box.setAttribute('role', 'dialog'); box.setAttribute('aria-modal', 'true');
    box.innerHTML =
      (title ? `<h3>${glyph ? `<span class="g">${glyph}</span>` : ''}<span>${escapeHtml(title)}</span></h3>` : '') +
      bodyHTML +
      (withInput ? `<input type="${password ? 'password' : 'text'}" id="os-modal-input" autocomplete="${password ? 'new-password' : 'off'}" spellcheck="false">` : '') +
      `<div class="row">` +
        (okOnly ? '' : `<button class="os-dialog-btn" data-act="cancel">${escapeHtml(cancelText || t('cancel'))}</button>`) +
        `<button class="os-dialog-btn ${danger ? 'danger' : 'primary'}" data-act="ok">${escapeHtml(okText || t('ok'))}</button>` +
      `</div>`;
    scrim.innerHTML = ''; scrim.appendChild(box);
    scrim.classList.add('show'); scrim.setAttribute('aria-hidden', 'false');
    const input = box.querySelector('#os-modal-input');
    if (input) { input.value = value || ''; if (placeholder) input.placeholder = placeholder; setTimeout(() => { input.focus(); input.select(); }, 30); }
    let closed = false;
    const close = (result) => {
      if (closed) return; closed = true;
      if (osModalCancel === cancelThis) osModalCancel = null;
      scrim.classList.remove('show'); scrim.setAttribute('aria-hidden', 'true');
      setTimeout(() => { if (!scrim.classList.contains('show')) scrim.innerHTML = ''; }, 160);
      document.removeEventListener('keydown', onKey, true);
      resolve(result);
    };
    const onKey = (e) => {
      if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); close(okOnly ? true : null); }
      else if (e.key === 'Enter') { e.preventDefault(); e.stopPropagation(); close(input ? input.value : true); }
    };
    const cancelThis = () => close(okOnly ? true : null);
    osModalCancel = cancelThis;
    document.addEventListener('keydown', onKey, true);
    box.querySelector('[data-act="ok"]').addEventListener('click', () => close(input ? input.value : true));
    const cancelBtn = box.querySelector('[data-act="cancel"]');
    if (cancelBtn) cancelBtn.addEventListener('click', () => close(okOnly ? true : null));
    scrim.onclick = (e) => { if (e.target === scrim) close(okOnly ? true : null); };
  });
}
function osPrompt({ title, glyph, label, value, okText }) {
  return osModal({ title, glyph, bodyHTML: label ? `<p>${escapeHtml(label)}</p>` : '', withInput: true, value, placeholder: label, okText })
    .then((v) => (v == null ? null : String(v)));
}
function osConfirm({ title, body, okText, danger }) {
  return osModal({ title, glyph: danger ? '⚠️' : 'ℹ️', bodyHTML: body ? `<p>${escapeHtml(body)}</p>` : '', okText, danger })
    .then((v) => v != null && v !== false);
}
function osInfo({ title, glyph, rows }) {
  const dl = `<dl class="props">${rows.map(([k, v]) => `<dt>${escapeHtml(k)}</dt><dd>${escapeHtml(String(v))}</dd>`).join('')}</dl>`;
  return osModal({ title, glyph, bodyHTML: dl, okOnly: true, okText: t('close') });
}

// Spatial keyboard navigation on the desktop (arrows move the selection to the nearest icon in that
// direction; Home/End jump to first/last; F2 renames; Enter opens). Active only when the desktop
// itself "has focus": no window, no open chrome/modal, and the event isn't in a text field. Returns
// true when it consumed the key.
function desktopNavKey(e) {
  if (WM.active() || isEditable(e.target) || e.ctrlKey || e.altKey || e.metaKey) return false;
  const hidden = (id) => { const el = document.getElementById(id); return !el || el.classList.contains('hidden'); };
  const modalUp = document.getElementById('os-modal-scrim').classList.contains('show');
  const dlgUp = !!(fileSheetInst && fileSheetInst.isOpen);
  const copilotUp = Copilot && Copilot.isOpen && Copilot.isOpen();
  if (!hidden('ctxmenu') || !hidden('start-menu') || !hidden('action-center') || modalUp || dlgUp || copilotUp) return false;
  const k = e.key;
  if (k === 'F2') { const uid = [...selIcons][0]; if (uid) { e.preventDefault(); beginRename(uid); return true; } return false; }
  if (k === 'Enter') {
    if (selIcons.size === 1) { const it = state.desktop.find((x) => x.uid === [...selIcons][0]); if (it) { e.preventDefault(); openItem(it); return true; } }
    return false;
  }
  if (!/^Arrow(Left|Right|Up|Down)$|^Home$|^End$/.test(k)) return false;
  const els = [...document.querySelectorAll('#desktop .icon')];
  if (!els.length) return false;
  const mid = (el) => { const r = el.getBoundingClientRect(); return { x: r.left + r.width / 2, y: r.top + r.height / 2 }; };
  const curUid = [...selIcons][selIcons.size - 1] || null;
  const curEl = curUid ? els.find((el) => el.dataset.uid === curUid) : null;
  let next = null;
  if (k === 'Home') next = els[0];
  else if (k === 'End') next = els[els.length - 1];
  else if (!curEl) next = els[0];
  else {
    const c = mid(curEl), dir = k.slice(5).toLowerCase();
    let bestScore = Infinity;
    for (const el of els) {
      if (el === curEl) continue;
      const m = mid(el), dx = m.x - c.x, dy = m.y - c.y;
      const ok = dir === 'left' ? dx < -2 : dir === 'right' ? dx > 2 : dir === 'up' ? dy < -2 : dy > 2;
      if (!ok) continue;
      const horiz = dir === 'left' || dir === 'right';
      const score = (horiz ? Math.abs(dx) : Math.abs(dy)) + (horiz ? Math.abs(dy) : Math.abs(dx)) * 2;   // prefer same row/column
      if (score < bestScore) { bestScore = score; next = el; }
    }
  }
  e.preventDefault();
  if (!next) return true;                       // nothing that way — swallow so the page doesn't scroll
  selIcons.clear(); selIcons.add(next.dataset.uid);
  iconAnchor = state.desktop.findIndex((x) => x.uid === next.dataset.uid);
  paintSelection();
  const f = document.querySelector(`#desktop .icon[data-uid="${CSS.escape(next.dataset.uid)}"]`); if (f) f.focus();
  return true;
}

// ===== Start menu (Windows-11 style: pinned grid, recommended, all-apps, in-menu search) =====
function renderStartMenu() {
  renderStartGames();
  renderStartPinned();
  renderRecommended();
  renderStartCategories();
  renderAllApps();
}

// "Apps by category" (Windows 11's category view): one card per category that has apps, four icons each, the name and
// how many; a card opens "All apps" on that category.
function renderStartCategories() {
  const g = document.getElementById('sm-catgrid');
  if (!g) return;
  g.innerHTML = '';
  const coll = new Intl.Collator(I18N.locale());
  const groups = new Map(START_CATS.map((c) => [c, []]));
  for (const a of state.apps) groups.get(appCat(a)).push(a);
  for (const c of CATEGORIES) {
    const apps = groups.get(c.id);
    if (!apps.length) continue;
    apps.sort((x, y) => coll.compare(appName(x), appName(y)));
    const card = document.createElement('button');
    card.type = 'button'; card.className = 'sm-catcard'; card.dataset.cat = c.id;
    const name = t(categoryKey(c.id));
    card.title = name;
    card.setAttribute('aria-label', name + ' (' + apps.length + ')');
    const icons = apps.slice(0, 4).map((a) => `<span class="ci">${a.glyph}</span>`).join('');
    card.innerHTML = `<span class="sm-catgl">${icons}</span>` +
      `<span class="sm-catn">${escapeHtml(name)}</span><span class="sm-catc">${apps.length}</span>`;
    card.addEventListener('click', () => { startCat = c.id; renderAllApps(); showStartView('sm-allapps'); });
    g.appendChild(card);
  }
}

// Pinned apps grid (the "Aggiunte" section). Drag-free, but right-click toggles pin/taskbar.
function renderStartPinned() {
  const g = document.getElementById('sm-pinned');
  if (!g) return;
  g.innerHTML = '';
  const pinned = state.startPins.map(byId).filter(Boolean);
  if (!pinned.length) { g.innerHTML = `<div class="sm-empty">${escapeHtml(t('start_empty_pinned'))}</div>`; return; }
  for (const a of pinned) g.appendChild(startAppTile(a));
}

function startAppTile(a) {
  const el = document.createElement('button');
  el.className = 'sm-item'; el.type = 'button';
  el.innerHTML = `<span class="glyph">${a.glyph}</span><span class="label">${escapeHtml(appName(a))}</span>`;
  el.title = appName(a);
  el.addEventListener('click', () => { WM.open(a); closeStart(); });
  el.addEventListener('contextmenu', (e) => { e.preventDefault(); startAppMenu(e, a); });
  return el;
}

// All apps, by category (a chip shows one), alphabetical inside each, shown when the user taps "All apps".
let startCat = '';         // '' = every category
function renderAllApps() {
  const list = document.getElementById('sm-all');
  if (!list) return;
  list.innerHTML = '';
  const coll = new Intl.Collator(I18N.locale());   // sort by the name shown, in the UI language
  const groups = new Map(START_CATS.map((c) => [c, []]));
  for (const a of state.apps) groups.get(appCat(a)).push(a);
  const present = START_CATS.filter((c) => groups.get(c).length);
  if (startCat && !present.includes(startCat)) startCat = '';
  // The chips are rebuilt only when the categories (or the language) change: a chip replaced under the pointer is
  // outside Start by the time its click reaches the document, and the document closes Start on an outside click.
  const chips = document.getElementById('sm-cats');
  const key = [I18N.lang, ...present].join(',');
  if (chips && chips.dataset.key !== key) {
    chips.dataset.key = key;
    chips.innerHTML = '';
    for (const c of ['', ...present]) {
      const b = document.createElement('button');
      b.type = 'button'; b.className = 'sm-chip'; b.dataset.cat = c;
      b.textContent = t(c ? categoryKey(c) : 'start_cat_all');
      b.addEventListener('click', () => { startCat = c; renderAllApps(); startNavReset(); });
      chips.appendChild(b);
    }
  }
  if (chips) for (const b of chips.children) { const on = b.dataset.cat === startCat; b.classList.toggle('on', on); b.setAttribute('aria-pressed', String(on)); }
  for (const c of present) {
    if (startCat && c !== startCat) continue;
    const head = document.createElement('div');
    head.className = 'sm-cathead'; head.textContent = t(categoryKey(c));
    list.appendChild(head);
    for (const a of groups.get(c).sort((x, y) => coll.compare(appName(x), appName(y)))) list.appendChild(allAppsRow(a));
  }
}
function allAppsRow(a) {
  const pinned = state.startPins.includes(a.id);
  const row = document.createElement('button');
  row.className = 'sm-row'; row.type = 'button';
  row.innerHTML = `<span class="g">${a.glyph}</span><span class="n">${escapeHtml(appName(a))}</span>` +
    (pinned ? `<span class="sm-rowtag">${escapeHtml(t('start_pinned_tag'))}</span>` : '');
  row.title = appName(a);
  row.addEventListener('click', () => { WM.open(a); closeStart(); });
  row.addEventListener('contextmenu', (e) => { e.preventDefault(); startAppMenu(e, a); });
  return row;
}

// Recommended: the most recently opened files (Windows-11 "Consigliati"). Falls back to a
// friendly hint when nothing has been opened yet.
function renderRecommended() {
  const r = document.getElementById('sm-reco');
  if (!r) return;
  r.innerHTML = '';
  applyRecoCollapsed();
  const recents = state.recent.filter((x) => x && x.path).slice(0, 6);
  if (!recents.length) {
    r.innerHTML = `<div class="sm-empty">${escapeHtml(t('start_empty_reco'))}</div>`;
    return;
  }
  for (const it of recents) {
    const name = it.path.split('/').pop();
    const dir = it.path.slice(0, it.path.length - name.length - 1) || '/';
    const card = document.createElement('button');
    card.className = 'sm-reco-item'; card.type = 'button';
    card.innerHTML = `<span class="g">${itemGlyph({ type: 'file', target: it.path })}</span>` +
      `<span class="t"><span class="n">${escapeHtml(name)}</span><span class="p">${escapeHtml(dir)} · ${relTime(it.ts)}</span></span>`;
    card.title = it.path;
    card.addEventListener('click', () => { openFile(it.path); closeStart(); });
    card.addEventListener('contextmenu', (e) => {
      e.preventDefault();
      showCtx(e.clientX, e.clientY, [
        { label: t('open'), glyph: '📂', fn: () => { openFile(it.path); closeStart(); } },
        { label: t('ctx_show_in_folder'), glyph: '🗂️', fn: () => { WM.open(byId('file-commander'), 'path=' + encodeURIComponent(dir)); closeStart(); } },
        { sep: true },
        { label: t('ctx_remove_reco'), danger: true, fn: () => { state.recent = state.recent.filter((x) => x.path !== it.path); saveUiState(); renderRecommended(); } },
      ]);
    });
    r.appendChild(card);
  }
}

// Compact relative time ("ora", "5 min fa", "3 h fa", "2 g fa") for recommended subtitles.
function relTime(ts) {
  if (!ts) return '';
  const s = Math.max(0, Math.round((Date.now() - ts) / 1000));
  if (s < 60) return t('rel_now');
  const m = Math.round(s / 60); if (m < 60) return t('rel_min', { n: m });
  const h = Math.round(m / 60); if (h < 24) return t('rel_hour', { n: h });
  return t('rel_day', { n: Math.round(h / 24) });
}

// Right-click on a Start app: pin/unpin to Start, pin/unpin to taskbar, open.
function startAppMenu(e, a) {
  const inStart = state.startPins.includes(a.id);
  const onDesk = state.desktop.find((it) => it.type === 'app' && it.target === a.id);
  showCtx(e.clientX, e.clientY, [
    { label: t('open'), glyph: '📂', fn: () => { WM.open(a); closeStart(); } },
    onDesk && isFixed(onDesk) ? null
      : { label: onDesk ? t('ctx_remove_desktop') : t('ctx_add_desktop'), glyph: '+',
        fn: () => (onDesk ? removeItem(onDesk.uid) : addItem({ uid: 'app-' + a.id, type: 'app', target: a.id })) },
    { label: inStart ? t('ctx_unpin') : t('ctx_pin'), glyph: '📌', fn: () => toggleStartPin(a.id) },
    { label: state.pins.includes(a.id) ? t('ctx_unpin_taskbar') : t('ctx_pin_taskbar'), glyph: '📎', fn: () => togglePin(a.id) },
    { label: t('ctx_category'), glyph: '🗂️', sub: categoryMenu(a) },
    a.store ? { sep: true } : null,
    a.store ? { label: t('ctx_uninstall'), glyph: '🧹', danger: true, fn: () => { closeStart(); uninstallApp(a); } } : null,
  ].filter(Boolean));
}

// The category submenu of an app: every category (the current one ticked) and "As the app says" (its own / the
// store's category). The choice follows the person on every client (ui-state.json, appCats).
function categoryMenu(a) {
  const cur = appCat(a), own = !!state.appCats[a.id];
  const set = (c) => {
    if (c) state.appCats[a.id] = c; else delete state.appCats[a.id];
    saveUiState(); renderStartCategories(); renderAllApps();
  };
  return [
    ...CATEGORIES.map((c) => ({ label: t(categoryKey(c.id)), glyph: c.id === cur ? '✓' : '', fn: () => set(c.id) })),
    { sep: true },
    { label: t('ctx_category_default'), glyph: own ? '↺' : '✓', fn: () => set('') },
  ];
}

// Disinstallare un'app dello Store dal desktop o da Start, senza aprire lo Store.
// Le app di sistema non hanno la voce, e il client comunque toglie SOLO i file del
// suo registro (nucleos-store remove): un'app di NucleoOS non si puo' cancellare.
async function uninstallApp(a) {
  if (!a || !a.store) return;
  const ok = await osConfirm({ title: t('uninstall_title', { n: a.name }), body: t('uninstall_body'),
                               okText: t('uninstall_ok'), danger: true });
  if (!ok) return;
  const fail = () => showToast(t('uninstall_fail', { n: a.name }), '⚠️', 'error', 5000);
  try {
    const r = await fetch('/api/store', { method: 'POST', headers: { 'Content-Type': 'application/json' },
                                          body: JSON.stringify({ action: 'remove', ids: [a.id] }) });
    const j = await r.json().catch(() => ({}));
    if (!r.ok || !j.ok) return fail();
    for (let i = 0; i < 90; i++) {                 // il lavoro gira sulla console: si aspetta l'esito
      await new Promise((res) => setTimeout(res, 1000));
      const st = await fetch('/api/store/job', { cache: 'no-store' }).then((x) => x.json()).catch(() => null);
      if (st && st.state && st.state !== 'running') {
        if (st.state !== 'done') return fail();
        state.desktop = state.desktop.filter((x) => !(x.type === 'app' && x.target === a.id));
        state.pins = state.pins.filter((x) => x !== a.id);
        state.startPins = state.startPins.filter((x) => x !== a.id);
        saveUiState();
        await refreshApps();
        renderDesktop();
        showToast(t('uninstall_done', { n: a.name }), '🧹', 'success');
        return;
      }
    }
    fail();
  } catch { fail(); }
}
function toggleStartPin(id) {
  state.startPins = state.startPins.includes(id) ? state.startPins.filter((x) => x !== id) : [...state.startPins, id];
  saveUiState();
  renderStartPinned();
  renderAllApps();
}

// ---- Start view switching (home ↔ all-apps ↔ search results) ----
function showStartView(name) {
  for (const v of ['sm-home', 'sm-allapps', 'sm-results']) {
    const el = document.getElementById(v);
    if (el) el.classList.toggle('hidden', v !== name);
  }
  startNavReset();                                 // each view starts with a clean keyboard selection
}
function resetStartView() {
  const inp = document.getElementById('sm-search-input');
  if (inp) inp.value = '';
  showStartView('sm-home');
}

// ---- Collapsible "Consigliati" (declutter, persisted on the device, synced across clients) ----
function applyRecoCollapsed() {
  const on = !!state.recoCollapsed;
  const reco = document.getElementById('sm-reco');
  const head = document.querySelector('.sm-reco-head');
  const btn = document.getElementById('sm-reco-toggle');
  if (reco) reco.classList.toggle('collapsed', on);
  if (head) head.classList.toggle('collapsed', on);
  if (btn) { btn.setAttribute('aria-expanded', String(!on)); btn.title = on ? t('reco_show') : t('reco_hide'); }
}

// ---- Start menu keyboard navigation (the Cardputer is keyboard-first) ----
// Open Start and the arrows move a highlight across the visible region — the pinned grid
// (6-wide, grid-aware) on Home, or the all-apps list — Enter launches, Home/End jump, and
// ArrowUp off the top row hands focus back to the search box. Typing letters still goes to the
// search field; once a query is present the existing search-results keys take over.
const StartNav = { sel: -1 };
function startNavItems() {
  const inp = document.getElementById('sm-search-input');
  if (inp && inp.value.trim()) return { els: [], cols: 1 };     // searching → results keys own it
  const all = document.getElementById('sm-allapps');
  if (all && !all.classList.contains('hidden')) return { els: [...document.querySelectorAll('#sm-all .sm-row')], cols: 1 };
  const home = document.getElementById('sm-home');
  if (home && !home.classList.contains('hidden')) return { els: [...document.querySelectorAll('#sm-pinned .sm-item')], cols: 6 };
  return { els: [], cols: 1 };
}
function startNavPaint(els) {
  for (let i = 0; i < els.length; i++) els[i].classList.toggle('kbsel', i === StartNav.sel);
  if (StartNav.sel >= 0 && els[StartNav.sel]) els[StartNav.sel].scrollIntoView({ block: 'nearest' });
}
function startNavReset() {
  StartNav.sel = -1;
  document.querySelectorAll('#start-menu .kbsel').forEach((el) => el.classList.remove('kbsel'));
}
function onStartKey(e) {
  const inp = document.getElementById('sm-search-input');
  const searching = !!(inp && inp.value.trim());
  if (e.key === 'Escape') { if (!searching) { e.preventDefault(); closeStart(); } return; }
  if (searching) return;                            // onSearchKey drives the results list
  if (e.key === 'Enter') {
    const { els } = startNavItems();
    if (StartNav.sel >= 0 && els[StartNav.sel]) { e.preventDefault(); e.stopPropagation(); els[StartNav.sel].click(); }
    return;
  }
  if (!['ArrowLeft', 'ArrowRight', 'ArrowUp', 'ArrowDown', 'Home', 'End'].includes(e.key)) return;
  const { els, cols } = startNavItems();
  const n = els.length;
  if (!n) return;
  e.preventDefault(); e.stopPropagation();
  if (StartNav.sel < 0) { StartNav.sel = 0; startNavPaint(els); return; }
  let i = StartNav.sel;
  if (e.key === 'Home') i = 0;
  else if (e.key === 'End') i = n - 1;
  else if (e.key === 'ArrowRight') i = Math.min(n - 1, i + 1);
  else if (e.key === 'ArrowLeft') i = Math.max(0, i - 1);
  else if (e.key === 'ArrowDown') { const ni = i + cols; i = ni < n ? ni : n - 1; }
  else if (e.key === 'ArrowUp') {
    const ni = i - cols;
    if (ni >= 0) i = ni;
    else { startNavReset(); if (inp) inp.focus(); return; }   // off the top → back to search
  }
  StartNav.sel = i; startNavPaint(els);
}

let prevOpen = new Set();                          // ids open at the last render → animate only new launches
function renderTaskbar() {
  const pinned = document.getElementById('task-pinned');
  const running = document.getElementById('task-running');
  const openIds = new Set(WM.list().map((w) => w.app.id));
  pinned.innerHTML = '';
  for (const id of state.pins) {
    const a = byId(id); if (!a) continue;
    pinned.appendChild(taskBtn(a, openIds.has(id), openIds.has(id) && !prevOpen.has(id)));
  }
  running.innerHTML = '';
  for (const w of WM.list()) {
    if (state.pins.includes(w.app.id)) continue; // already shown as pinned
    running.appendChild(taskBtn(w.app, true, !prevOpen.has(w.app.id)));
  }
  // The divider only makes sense when there's at least one app button after the search box.
  const div = document.querySelector('.tb-divider');
  if (div) div.classList.toggle('hidden', pinned.childElementCount + running.childElementCount === 0);
  prevOpen = openIds;
}

function taskBtn(a, isOpen, isNew) {
  const b = document.createElement('button');
  b.className = 'task-btn' + (isOpen ? ' running' : '') + (isNew ? ' launching' : '');
  if (WM.list().some((w) => w.app.id === a.id && w.el.classList.contains('active') && !w.min)) b.classList.add('focus');
  b.innerHTML = `<span class="glyph">${a.glyph}</span><span class="label">${escapeHtml(appName(a))}</span>`;
  b.title = appName(a);                            // native fallback tooltip too
  b.addEventListener('click', () => (isOpen ? WM.toggle(a.id) : WM.open(a)));
  // Right-click = a REAL taskbar menu (it used to silently toggle the pin — surprising and
  // undiscoverable). Middle-click closes the window, like every desktop taskbar/tab strip.
  b.addEventListener('contextmenu', (e) => {
    e.preventDefault();
    showCtx(e.clientX, e.clientY, [
      { label: appName(a), glyph: a.glyph, fn: () => (isOpen ? WM.toggle(a.id) : WM.open(a)) },
      isOpen ? { label: t('tb_close_win'), glyph: '✕', fn: () => WM.close(a.id) } : null,
      { sep: true },
      { label: state.pins.includes(a.id) ? t('ctx_unpin_taskbar') : t('ctx_pin_taskbar'), glyph: '📌', fn: () => togglePin(a.id) },
    ].filter(Boolean));
  });
  b.addEventListener('auxclick', (e) => { if (e.button === 1 && isOpen) { e.preventDefault(); WM.close(a.id); } });
  return b;
}

function togglePin(id) {
  state.pins = state.pins.includes(id) ? state.pins.filter((x) => x !== id) : [...state.pins, id];
  saveUiState();
  renderTaskbar();
}

// ---- unified search (apps + SD files), shared by the taskbar box and the Start menu ----
// Both inputs drive ONE engine. File results come from the in-memory FsIndex (crawled once,
// cached, refreshed on fs.changed) — so every keystroke filters RAM, never the network. The
// engine renders into whichever surface is active: the taskbar popover or the Start results view.
const SEARCH = { results: [], sel: 0, q: '', target: null, userMoved: false };   // target: 'taskbar' | 'start'
let searchTimer = null;

// Friendly headings + order for grouping file results (folders first, then by kind). Labels are
// resolved live via the catalog so they follow the OS language.
const CAT_KEY = {
  folder: 'folders', doc: 'cat_doc', image: 'cat_image', audio: 'cat_audio',
  video: 'cat_video', code: 'cat_code', game: 'cat_game', other: 'cat_other',
};
const catLabel = (cat) => t(CAT_KEY[cat] || 'file');
const CAT_ORDER = ['folder', 'doc', 'image', 'audio', 'video', 'code', 'game', 'other'];

const searchActive = () => SEARCH.target != null;
const resultsContainer = () => document.getElementById(SEARCH.target === 'start' ? 'sm-results' : 'search-panel');

// ── Settings & system actions provider ─────────────────────────────────────────────────────────
// The Start search box has always promised "apps, files AND settings"; it only ever searched the
// first two. These are the OS commands themselves — the same handlers the Action Center and Start
// menu already run, reachable by name. Entirely browser-side: searching them costs the PSRAM-less
// device ZERO requests. Labels/keywords come from the catalog, so they follow the OS language.
function sysActions() {
  return [
    { id: 'settings',   glyph: '⚙️',  run: () => openSettings() },
    { id: 'theme',      glyph: '🌗',  run: () => toggleTheme() },
    { id: 'wallpaper',  glyph: '🖼️',  run: () => openSettings('personalization') },
    { id: 'language',   glyph: '🌐',  run: () => openSettings('personalization') },
    { id: 'lock',       glyph: '🔒',  run: () => { if (SysUI) SysUI.lock(); } },
    { id: 'shortcuts',  glyph: '⌨️',  run: () => { if (SysUI) SysUI.showShortcuts(); } },
    { id: 'night',      glyph: '🌙',  run: () => toggleNight() },
    { id: 'eco',        glyph: '🍃',  run: () => toggleEco() },
    { id: 'clipboard',  glyph: '📋',  run: () => toggleClipHistory() },
    { id: 'notif',      glyph: '🔔',  run: () => { if (Notify) Notify.toggle(); } },
    { id: 'desktop',    glyph: '🖥️',  run: () => WM.showDesktop() },
    { id: 'reboot',     glyph: '🔄',  run: () => rebootAsked() },
  ].map((a) => ({ ...a, name: t('act_' + a.id), kw: t('act_' + a.id + '_kw') }));
}

// ---- the answering search row (zero device traffic) ----------------------------------------
// The "Ask ANIMA" row (always result 0) upgrades IN PLACE when the browser already knows the
// answer: the learned-web store (IndexedDB, filled by the copilot's browser-direct indexer) is
// probed asynchronously per repaint — pure IndexedDB, no /api, no WASM — and on a hit the row
// shows the ANSWER itself instead of an invitation. On a miss nothing changes: no loading state,
// no empty lane, the new-user experience is exactly the old one. Commit semantics are untouched
// (click → copilot, which answers instantly from the same store), and indices never shift
// because the row is upgraded, not inserted.
let _ansMods, _ansSeq = 0;
async function answerMods() {
  if (_ansMods === undefined) {
    try {
      const wi = await import('/apps/anima/local/webindex.js');
      const ws = await import('/apps/anima/local/webstore.js');
      _ansMods = (wi.detectIntent && wi.slug && ws.webStore) ? { detectIntent: wi.detectIntent, slug: wi.slug, store: ws.webStore } : null;
    } catch { _ansMods = null; }
  }
  return _ansMods;
}
async function probeSearchAnswer(q) {
  const my = ++_ansSeq;
  q = String(q || '').trim();
  if (q.length < 3) return;
  const m = await answerMods();
  if (!m || my !== _ansSeq) return;
  let intent = null;
  try { intent = m.detectIntent(q, { bare: true }); } catch {}
  if (!intent || !intent.entity) return;
  let card = null;
  try { card = await m.store.get(m.slug(intent.entity), I18N.lang); } catch {}
  if (!card || !card.reply || my !== _ansSeq) return;
  if (!searchActive() || SEARCH.q.trim() !== q) return;           // the user has already typed on
  const row = resultsContainer() && resultsContainer().querySelector('.sp-anima');
  if (!row) return;
  row.classList.add('answer');
  row.querySelector('.n').textContent = clipAnswer(card.reply, 140);
  row.querySelector('.p').textContent = '✻ ' + (card.title || intent.entity) + ' · ' + t('search_anima');
}

// Build the flat, ranked result list for a query: apps, then OS settings/actions, then indexed files.
// The ranking rules themselves live in search-rank.js (pure, host-tested in tests/suite/shell-search-rank.test.mjs).
function buildResults(q) {
  const apps = rankApps(state.apps, q, appName, appSearchNames).map((r) => ({ kind: 'app', ...r }));
  const actions = rankActions(sysActions(), q).map((r) => ({ kind: 'action', ...r }));
  const files = FsIndex.search(q, 40).map((f) => ({ kind: 'file', path: f.path, name: f.name, isDir: f.isDir, cat: f.cat }));
  return { apps, actions, files };
}
function runSearch(q, target) {
  SEARCH.q = q; SEARCH.target = target; SEARCH.sel = 0; SEARCH.userMoved = false;
  loadAppAliases();                // once: app names in every language, so any of them finds the app
  // Make sure the index is warm; results repaint via FsIndex.onUpdate when the crawl lands.
  FsIndex.warm();
  refreshSearchView();
}

// Re-render the current query into the active surface (called on input and when the index updates).
function refreshSearchView() {
  if (!searchActive()) return;
  const { apps, actions, files } = buildResults(SEARCH.q);
  // Result 0 is always the "Ask ANIMA" action — the unified search→AI bridge. It fires NO network
  // per keystroke (the /api/anima cascade runs only on commit), so file search stays instant.
  SEARCH.results = [{ kind: 'anima', q: SEARCH.q }, ...apps, ...actions, ...files];
  const OFF = 1;                                   // index offset the anima row introduces
  const ACT_OFF = OFF + apps.length;
  const FILE_OFF = ACT_OFF + actions.length;

  let html = animaRow(SEARCH.q);
  if (apps.length) {
    html += `<div class="sp-cat">${escapeHtml(t('apps'))}</div>`;
    apps.forEach((r, i) => { html += spRow(OFF + i, r.app.glyph, r.name, '', SEARCH.q); });
  }
  if (actions.length) {
    html += `<div class="sp-cat">${escapeHtml(t('cat_actions'))}</div>`;
    actions.forEach((r, i) => { html += spRow(ACT_OFF + i, r.act.glyph, r.name, t('cat_actions_sub'), SEARCH.q); });
  }
  if (files.length) {
    const grouped = {};
    files.forEach((r, i) => { (grouped[r.cat] = grouped[r.cat] || []).push({ r, i: FILE_OFF + i }); });
    for (const cat of CAT_ORDER) {
      const items = grouped[cat]; if (!items) continue;
      html += `<div class="sp-cat">${escapeHtml(catLabel(cat))}</div>`;
      for (const { r, i } of items) {
        const g = r.isDir ? '📁' : itemGlyph({ type: 'file', target: r.path });
        const dir = r.path.slice(0, Math.max(0, r.path.length - r.name.length - 1)) || '/';
        html += spRow(i, g, r.name, dir, SEARCH.q);
      }
    }
  }
  if (!apps.length && !actions.length && !files.length && !FsIndex.isReady()) {
    html += `<div class="sp-empty"><span class="sp-spin"></span> ${escapeHtml(t('search_indexing'))}</div>`;
  }
  // Default selection: the top app/action/file hit for short keyword lookups, the ANIMA row for questions.
  if (!SEARCH.userMoved) SEARCH.sel = (apps.length + actions.length + files.length && !looksLikeNL(SEARCH.q)) ? OFF : 0;
  if (SEARCH.sel >= SEARCH.results.length) SEARCH.sel = 0;

  const panel = resultsContainer();
  panel.innerHTML = html;
  if (SEARCH.target === 'taskbar') panel.classList.remove('hidden');
  else showStartView('sm-results');
  [...panel.querySelectorAll('.sp-item')].forEach((el) => {
    el.addEventListener('click', () => openResult(SEARCH.results[+el.dataset.i]));
    el.addEventListener('mousemove', () => setSel(+el.dataset.i));
  });
  highlightSel();
  probeSearchAnswer(SEARCH.q);                     // may upgrade the ANIMA row in place (async, no /api)
}

// Bold the matched part of a name (Windows-11-style match highlighting).
function highlightMatch(name, q) {
  const esc = escapeHtml(name);
  const term = (q || '').trim().split(/\s+/)[0];
  if (!term) return esc;
  const i = name.toLowerCase().indexOf(term.toLowerCase());
  if (i < 0) return esc;
  return escapeHtml(name.slice(0, i)) + '<b>' + escapeHtml(name.slice(i, i + term.length)) + '</b>' + escapeHtml(name.slice(i + term.length));
}
const spRow = (i, g, name, sub, q) =>
  `<div class="sp-item" data-i="${i}"><span class="g">${g}</span><span class="t"><div class="n">${highlightMatch(name, q)}</div>${sub ? `<div class="p">${escapeHtml(sub)}</div>` : ''}</span></div>`;
// The "Ask ANIMA" row that bridges search → the AI copilot (always result index 0).
const animaRow = (q) =>
  `<div class="sp-item sp-anima" data-i="0"><span class="g">✻</span><span class="t"><div class="n">${escapeHtml(t('search_anima'))}</div><div class="p">${escapeHtml(q)}</div></span></div>`;
function setSel(i) { SEARCH.sel = i; highlightSel(); }
function moveSel(d) {
  if (!SEARCH.results.length) return;
  SEARCH.userMoved = true;
  SEARCH.sel = (SEARCH.sel + d + SEARCH.results.length) % SEARCH.results.length;
  highlightSel(true);
}
function highlightSel(scroll) {
  const panel = resultsContainer();
  if (!panel) return;
  const items = panel.querySelectorAll('.sp-item');
  items.forEach((el, i) => el.classList.toggle('sel', i === SEARCH.sel));
  if (scroll && items[SEARCH.sel]) items[SEARCH.sel].scrollIntoView({ block: 'nearest' });
}
function openResult(r) {
  if (!r) return;
  // The "Ask ANIMA" row hands the query to the OS-wide copilot (closing search first).
  if (r.kind === 'anima') {
    const q = r.q;
    if (SEARCH.target === 'start') closeStart(); else closeSearch();
    if (Copilot) Copilot.ask(q); else WM.open(byId('anima'), 'q=' + encodeURIComponent(q));
    return;
  }
  // Run an OS command. Close the search surface FIRST: several actions (lock, clipboard history,
  // the shortcuts sheet) put up their own overlay, and leaving the popover under it looks broken.
  if (r.kind === 'action') {
    if (SEARCH.target === 'start') closeStart(); else closeSearch();
    document.getElementById('action-center').classList.add('hidden');
    try { r.act.run(); } catch (e) { console.warn('[search] action failed', r.act.id, e); }
    return;
  }
  if (r.kind === 'app') WM.open(r.app);
  else if (r.isDir) WM.open(byId('file-commander'), 'path=' + encodeURIComponent(r.path));
  else openFile(r.path);
  if (SEARCH.target === 'start') closeStart(); else closeSearch();
}
// Close the taskbar search popover and clear its box.
function closeSearch() {
  document.getElementById('search-panel').classList.add('hidden');
  const i = document.getElementById('search-input'); if (i) { i.value = ''; i.blur(); }
  SEARCH.results = []; SEARCH.sel = 0; SEARCH.target = null;
}

function wireSearch() {
  // Taskbar search box → taskbar popover.
  const input = document.getElementById('search-input');
  input.addEventListener('input', () => {
    clearTimeout(searchTimer);
    const q = input.value.trim();
    if (!q) { document.getElementById('search-panel').classList.add('hidden'); SEARCH.target = null; return; }
    searchTimer = setTimeout(() => runSearch(q, 'taskbar'), 120);
  });
  input.addEventListener('focus', () => { const q = input.value.trim(); if (q) runSearch(q, 'taskbar'); });
  input.addEventListener('keydown', (e) => onSearchKey(e, () => { closeSearch(); }));

  // Start menu search box → in-menu results view.
  const sInput = document.getElementById('sm-search-input');
  if (sInput) {
    sInput.addEventListener('input', () => {
      clearTimeout(searchTimer);
      startNavReset();                              // clear any grid highlight when the query changes
      const q = sInput.value.trim();
      if (!q) { SEARCH.target = null; showStartView('sm-home'); return; }
      searchTimer = setTimeout(() => runSearch(q, 'start'), 120);
    });
    sInput.addEventListener('keydown', (e) => onSearchKey(e, () => { sInput.value = ''; SEARCH.target = null; showStartView('sm-home'); }));
  }
}

// Shared arrow/enter/escape handling for both search inputs.
function onSearchKey(e, onEscape) {
  if (e.key === 'ArrowDown') { e.preventDefault(); moveSel(1); }
  else if (e.key === 'ArrowUp') { e.preventDefault(); moveSel(-1); }
  else if (e.key === 'Enter') { e.preventDefault(); openResult(SEARCH.results[SEARCH.sel]); }
  else if (e.key === 'Escape') { e.preventDefault(); onEscape(); }
}

// The companion apps (Windows, Android) only where the device serves them (downloads.companion): a link to a 404 elsewhere.
Caps.has('downloads.companion').then((on) => { if (on) document.querySelectorAll('.sm-dl').forEach((a) => { a.style.display = ''; }); }).catch(() => {});
// The Start power button: lock, sign out where there are accounts, restart where the device can (power).
// Lock and Sign out, the same in the power and account menus. Behind a hosting server's sign-in (host.session) Lock
// is a real lock and Sign out ends the server session and clears this browser; on a device with accounts Sign out
// is the account's; elsewhere there is nothing to sign out of.
async function sessionItems() {
  const [me, hosted] = await Promise.all([
    import('./nucleo-user.js').then((m) => m.default.current()).catch(() => null),
    Host.available(),
  ]);
  return [
    { label: t('start_lock'), glyph: '🔒', fn: () => { closeStart(); if (SysUI) SysUI.lock(); } },
    hosted ? { label: t('start_signout'), glyph: '↩', fn: hostSignOut }
      : me && me.multi ? { label: t('start_signout'), glyph: '↩', fn: async () => {
        const { default: User } = await import('./nucleo-user.js');
        await User.signOut().catch(() => {}); location.reload();
      } } : null,
  ].filter(Boolean);
}
async function hostSignOut() {
  closeStart();
  const ok = await osConfirm({ title: t('signout_title'), body: t('signout_body'), okText: t('signout_ok'), danger: true });
  if (!ok) return;
  showToast(t('signout_going'), '↩', 'info', 8000);
  if (!(await Host.signOut().catch(() => false))) showToast(t('signout_fail'), '⚠️', 'error');
}
async function powerMenu() {
  const [items, canReboot] = await Promise.all([sessionItems(), Caps.has('power').catch(() => false)]);
  if (canReboot) items.push({ sep: true }, rebootItem());
  const r = document.getElementById('sm-power').getBoundingClientRect();
  showCtx(r.left - 150, r.top - 12 - items.length * 38, items);
}
async function accountMenu() {
  const acct = document.getElementById('sm-account');
  // Behind a hosting server's sign-in the account (password, passkeys, the people it manages) lives on the server's
  // own page, not in Settings: it opens there, in a tab of its own.
  const host = await Host.session();
  const own = host && typeof host.signin_url === 'string' && host.signin_url.startsWith('/') && !host.signin_url.startsWith('//')
    ? () => { closeStart(); window.open(host.signin_url, '_blank', 'noopener'); }
    : () => openSettings(acct.dataset.user ? 'accounts' : '');
  const items = [
    { label: t('start_account_settings'), glyph: '👤', fn: own },
    { sep: true },
    ...(await sessionItems()),
  ];
  const r = acct.getBoundingClientRect();
  showCtx(r.left, r.top - 12 - items.length * 38, items);
}
function rebootItem() {
  return { label: t('start_power_title'), glyph: '🔄', danger: true, fn: async () => {
        showToast(t('reboot_starting'), '🔄', 'info', 6000);
        try {
          const r = await fetch('/api/reboot', { method: 'POST' });
          if (!r.ok) throw new Error(r.status);
          showToast(t('reboot_reconnect'), '⏻', 'success', 6000);
        } catch { showToast(t('reboot_fail'), '⚠️', 'error'); }
      } };
}
// "Restart" typed in the search: asked first, and only where the device can restart (power).
async function rebootAsked() {
  if (!(await Caps.has('power').catch(() => false))) { showToast(t('reboot_fail'), '⚠️', 'error'); return; }
  if (await osConfirm({ title: t('reboot_confirm'), okText: t('start_power_title'), danger: true })) rebootItem().fn();
}
// Settings from Start, at a given tab (one-shot hint Settings reads on open and while open).
function openSettings(tab) {
  const s = byId('settings');
  if (!s) return;
  if (tab) try { localStorage.setItem('nucleo.settings.tab', tab); } catch {}
  WM.open(s); closeStart();
}

// Make a non-<button> element a genuine keyboard-operable control. The tray items were <span>s with a
// click listener: mouse-only. That put the Action Center out of reach from the keyboard — and with it
// the lock screen, Eco, night light, brightness and the keyboard-shortcuts sheet, whose ONLY entry
// point is that panel. An OS whose accessibility panel is itself inaccessible is the wrong shape.
function asButton(el, onActivate) {
  if (!el) return;
  el.setAttribute('role', 'button');
  el.setAttribute('tabindex', '0');
  el.style.cursor = 'pointer';
  el.addEventListener('click', onActivate);
  el.addEventListener('keydown', (e) => {
    if (e.key !== 'Enter' && e.key !== ' ' && e.key !== 'Spacebar') return;
    e.preventDefault();                 // Space must not scroll the desktop
    e.stopPropagation();                // ...and Enter must not ALSO reach desktopNavKey and open an icon
    onActivate(e);
  });
}

function wireChrome() {
  document.getElementById('start-btn').addEventListener('click', toggleStart);
  
  const toggleAc = () => { document.getElementById('action-center').classList.toggle('hidden'); closeStart(); closeSearch(); };
  const closeAc = () => document.getElementById('action-center').classList.add('hidden');
  const trayNet = document.getElementById('tray-net');
  const trayStorage = document.getElementById('tray-storage');
  asButton(trayNet, toggleAc);
  asButton(trayStorage, toggleAc);

  // Action Center: Theme toggle — persisted on the device (shared with search ▸ actions)
  const acTheme = document.getElementById('ac-theme');
  if (acTheme) acTheme.addEventListener('click', () => toggleTheme());

  // Action Center: Wi-Fi tile reflects the REAL connection (driven by renderNetwork) and opens
  // Settings to manage it — no more fake on/off toggle.
  const acWifi = document.getElementById('ac-wifi');
  if (acWifi) {
    acWifi.classList.remove('active');           // honest until refreshStatus reports a link
    acWifi.addEventListener('click', () => { const s = byId('settings'); if (s) { WM.open(s); closeAc(); } });
  }

  // Action Center: Eco Mode — really trims cosmetic animations (persisted per console).
  const acEco = document.getElementById('ac-eco');
  if (acEco) {
    acEco.classList.toggle('active', localStorage.getItem('nucleo.eco') === '1');
    acEco.addEventListener('click', () => toggleEco());
  }

  // Action Center: Night light — warm veil over the console, per browser (system-ui.js).
  const acNight = document.getElementById('ac-night');
  if (acNight) {
    acNight.classList.toggle('active', SysUI && SysUI.nightOn());
    acNight.addEventListener('click', () => toggleNight());
  }
  // Action Center: Lock — the privacy veil (also Ctrl+Alt+L).
  const acLock = document.getElementById('ac-lock');
  if (acLock) acLock.addEventListener('click', () => { if (SysUI) { closeAc(); closeStart(); SysUI.lock(); } });
  // Action Center: keyboard shortcuts cheat-sheet.
  const acKeys = document.getElementById('ac-keys');
  if (acKeys) acKeys.addEventListener('click', () => { if (SysUI) { closeAc(); SysUI.showShortcuts(); } });

  // Brightness slider — really dims the operator console (persisted per browser).
  const slider = document.getElementById('ac-brightness');
  if (slider) {
    const saved = parseInt(localStorage.getItem('nucleo.brightness') || '100', 10);
    slider.value = String(isFinite(saved) ? saved : 100);
    slider.addEventListener('input', () => applyBrightness(slider.value));
  }


  // Far-right sliver minimizes everything (and restores on a second click), like Windows.
  document.getElementById('show-desktop').addEventListener('click', () => WM.showDesktop());
  // Clicking the clock opens the Calendar app (Win11-style), if it's installed.
  asButton(document.getElementById('clock'), () => { const cal = byId('calendar'); if (cal) WM.open(cal); });

  // Start menu navigation: All apps / Back / Power / Account.
  const allBtn = document.getElementById('sm-allapps-btn');
  if (allBtn) allBtn.addEventListener('click', () => showStartView('sm-allapps'));
  const backBtn = document.getElementById('sm-back-btn');
  if (backBtn) backBtn.addEventListener('click', () => showStartView('sm-home'));
  const powerBtn = document.getElementById('sm-power');
  if (powerBtn) powerBtn.addEventListener('click', (e) => { e.stopPropagation(); powerMenu(); });
  const setBtn = document.getElementById('sm-settings');
  if (setBtn) setBtn.addEventListener('click', () => openSettings());
  const acct = document.getElementById('sm-account');
  if (acct) acct.addEventListener('click', (e) => { e.stopPropagation(); accountMenu(); });
  for (const [id, path] of [['sm-docs', '/data/Documents'], ['sm-pics', '/data/Pictures']]) {
    const b = document.getElementById(id);
    const fc = byId('file-commander');
    if (b && fc) { b.hidden = false; b.addEventListener('click', () => { WM.open(fc, 'path=' + encodeURIComponent(path)); closeStart(); }); }
  }
  showStartPerson();
  // Collapsible "Consigliati": persist on the device so the choice follows the user across clients.
  const recoToggle = document.getElementById('sm-reco-toggle');
  if (recoToggle) recoToggle.addEventListener('click', () => { state.recoCollapsed = !state.recoCollapsed; applyRecoCollapsed(); saveUiState(); });
  // Keyboard navigation over the menu (capture phase so it runs before the search box's own keys).
  const smEl = document.getElementById('start-menu');
  if (smEl) smEl.addEventListener('keydown', onStartKey, true);

  wireSearch();
  document.addEventListener('click', (e) => {
    const sm = document.getElementById('start-menu');
    const ac = document.getElementById('action-center');
    if (!sm.contains(e.target) && !document.getElementById('start-btn').contains(e.target)) closeStart();
    if (!ac.contains(e.target) && (!trayNet || !trayNet.contains(e.target)) && (!trayStorage || !trayStorage.contains(e.target))) closeAc();
    if (!document.getElementById('ctxmenu').contains(e.target)) hideCtx();
    if (!document.getElementById('search').contains(e.target) && !document.getElementById('search-panel').contains(e.target)) closeSearch();
  });
  // Right-click on the empty desktop opens the "new shortcut" menu.
  const desktop = document.getElementById('desktop');
  desktop.addEventListener('contextmenu', (e) => {
    if (e.target !== desktop) return;            // icon menus handle their own right-click
    e.preventDefault(); desktopMenu(e);
  });
  wireMarquee(desktop);                          // rubber-band multi-select on the empty desktop
  window.addEventListener('blur', hideCtx);
  let resizeTimer = null;
  window.addEventListener('resize', () => {
    hideCtx();
    // Re-clamp icons into the new bounds for display (stored positions are untouched, so
    // resizing never permanently moves an icon — it just stays on-screen).
    clearTimeout(resizeTimer);
    resizeTimer = setTimeout(() => { renderDesktop(); WM.clampIntoView(); }, 150);   // windows must never end up unreachable off-screen
  });
}

// Rubber-band selection: drag a rectangle over the empty desktop to select icons within it
// (hold Ctrl to add to the current selection), exactly like the Windows desktop.
function wireMarquee(desktop) {
  let box = null, x0 = 0, y0 = 0, addMode = false;
  desktop.addEventListener('pointerdown', (e) => {
    if (e.target !== desktop || e.button !== 0) return;
    addMode = e.ctrlKey || e.metaKey;
    if (!addMode && selIcons.size) { selIcons.clear(); paintSelection(); }
    x0 = e.clientX; y0 = e.clientY;
    box = document.createElement('div'); box.className = 'marquee';
    desktop.appendChild(box);
    try { desktop.setPointerCapture(e.pointerId); } catch {}
  });
  desktop.addEventListener('pointermove', (e) => {
    if (!box) return;
    const x = Math.min(x0, e.clientX), y = Math.min(y0, e.clientY), w = Math.abs(e.clientX - x0), h = Math.abs(e.clientY - y0);
    Object.assign(box.style, { left: x + 'px', top: y + 'px', width: w + 'px', height: h + 'px' });
    const r = { left: x, top: y, right: x + w, bottom: y + h };
    desktop.querySelectorAll('.icon').forEach((el) => {
      const b = el.getBoundingClientRect();
      const hit = b.left < r.right && b.right > r.left && b.top < r.bottom && b.bottom > r.top;
      el.classList.toggle('sel', hit || (addMode && selIcons.has(el.dataset.uid)));
    });
  });
  const finish = (e) => {
    if (!box) return;
    desktop.querySelectorAll('.icon.sel').forEach((el) => selIcons.add(el.dataset.uid));
    box.remove(); box = null;
    try { desktop.releasePointerCapture(e.pointerId); } catch {}
    paintSelection();
  };
  desktop.addEventListener('pointerup', finish);
  desktop.addEventListener('pointercancel', finish);
}
function toggleStart() {
  const sm = document.getElementById('start-menu');
  const opening = sm.classList.contains('hidden');
  sm.classList.toggle('hidden');
  document.getElementById('start-btn').setAttribute('aria-expanded', String(opening));  // drives the lit Start button
  if (opening) {
    closeSearch();                                   // don't leave the taskbar popover open behind Start
    resetStartView();
    showStartPerson();
    // Focus the in-menu search after the open animation so typing immediately searches (Win11).
    const inp = document.getElementById('sm-search-input');
    if (inp) setTimeout(() => inp.focus(), 60);
  }
}
function closeStart() {
  const sm = document.getElementById('start-menu');
  const wasOpen = sm && !sm.classList.contains('hidden');
  sm.classList.add('hidden');
  const btn = document.getElementById('start-btn');
  btn.setAttribute('aria-expanded', 'false');
  resetStartView();
  if (SEARCH.target === 'start') { SEARCH.results = []; SEARCH.target = null; }
  // Give the focus back to the control that opened the menu. Without this, closing Start with Esc
  // dropped focus on <body> and the next Tab restarted from the top of the document — a keyboard user
  // was thrown out of the taskbar every time. Only when the menu really was open, and only if the
  // focus is still inside it (a click elsewhere already moved it deliberately).
  if (wasOpen && btn && (!document.activeElement || document.activeElement === document.body || sm.contains(document.activeElement))) {
    try { btn.focus(); } catch {}
  }
}

function tickClock() {
  const d = new Date();
  const time = String(d.getHours()).padStart(2, '0') + ':' + String(d.getMinutes()).padStart(2, '0');
  // Honour the OS regional-format setting (Settings ▸ Language & Region), not the browser locale.
  const loc = I18N.locale();
  const date = d.toLocaleDateString(loc, { day: '2-digit', month: '2-digit', year: 'numeric' });
  const c = document.getElementById('clock');
  const t = c.querySelector('.ck-time'), dt = c.querySelector('.ck-date');
  if (t) t.textContent = time; if (dt) dt.textContent = date;
  c.title = d.toLocaleDateString(loc, { weekday: 'long', day: 'numeric', month: 'long', year: 'numeric' });
}

// La batteria della console nel vassoio. Il web OS pilota un handheld che sta
// dall'altra parte della stanza: un cast, una partita in NucleoLink o un
// trasferimento da 1,5 GB muoiono senza preavviso se nessuno puo' vedere quanto
// resta, e finora l'unico modo di saperlo era alzarsi e guardare lo schermo.
// L'avviso scatta UNA volta per discesa, non a ogni sondaggio.
let _battWarned = false;
function battTime(m) {
  if (m < 58) { const r = m < 5 ? Math.max(1, m) : Math.round(m / 5) * 5; return t('batt_min', { m: r }); }
  const r10 = Math.round(m / 10) * 10, h = Math.floor(r10 / 60), mm = r10 % 60;
  return mm ? t('batt_hm', { h, m: String(mm).padStart(2, '0') }) : t('batt_h', { h });
}
function renderBattery(b) {
  const el = document.getElementById('tray-batt');
  if (!el) return;
  if (!b || b.present === false || !(b.pct >= 0)) { el.hidden = true; return; }
  el.hidden = false;
  // Quanto resta, quando la console lo sa (la corrente vera: server.py
  // api_battery, la stessa regola di Core). Arrotondato come sulla console: a 5
  // minuti sotto l'ora, a 10 sopra - una stima al minuto prometterebbe troppo.
  const left = (!b.charging && !b.plugged && b.minutes >= 0) ? battTime(b.minutes) : '';
  el.querySelector('.v').textContent = b.pct + '%' + (b.charging ? ' ⚡' : '') + (left ? ' · ' + left : '');
  el.title = left ? t('tray_batt_left', { time: left }) : t('tray_batt_title');
  const fill = el.querySelector('.bfill');
  if (fill) fill.setAttribute('width', String(Math.max(0.5, 8 * b.pct / 100)));
  const onPower = b.charging || b.plugged;      // col cavo attaccato la batteria bassa non e' un allarme
  el.classList.toggle('low', b.pct <= 15 && !onPower);
  if (b.pct <= 10 && !onPower) {
    if (!_battWarned) {
      _battWarned = true;
      showToast(t('batt_low', { pct: b.pct }), '🪫', 'warn', 8000);
    }
  } else if (b.pct > 20 || onPower) {
    _battWarned = false;
  }
}

let _statusTimer = null;
function refreshStatus() {
  clearTimeout(_statusTimer);
  _statusTimer = setTimeout(doRefreshStatus, 400);
}

// ── Device link: one honest answer to "is the device there?" ──────────────────────────────────
// Before, a device that dropped off Wi-Fi showed up only as a small dot turning pink ~40 s later (the
// status poll retried 5× with 6 s timeouts), while apps failed with raw "504"/"cannot read directory".
// Now any failure triggers ONE cheap probe (any HTTP answer, even a 503, means "reachable but busy");
// if nothing answers, a clear banner says so and a single probe retries with backoff (3 s → 30 s) until
// the device is back — then pending saves are flushed and the live link is re-attached.
let linkOnline = true, linkProbeTimer = null, linkProbeDelay = 3000;
async function probeLink() {
  try {
    const opts = { cache: 'no-store' };
    if (typeof AbortSignal !== 'undefined' && AbortSignal.timeout) opts.signal = AbortSignal.timeout(4000);
    const r = await fetch('/api/status', opts);
    return r.status > 0;
  } catch { return false; }
}
function setLink(online) {
  if (online === linkOnline) return;
  linkOnline = online;
  renderLinkBanner();
  if (online) {
    clearTimeout(linkProbeTimer); linkProbeTimer = null; linkProbeDelay = 3000;
    showToast(t('link_back'), '✅', 'success');
    retryPendingConfigNow();
    refreshStatus();
    if (!wsSock && !wsEvicted) { wsBackoff = 3000; connectWS(); }
  } else {
    // Don't leave yesterday's Wi-Fi name and SD space in the tray while the device is gone.
    try { document.querySelector('#tray-storage .v').textContent = t('tray_offline'); renderNetwork(null); } catch {}
    scheduleLinkProbe();
  }
  // Apps that show live device data (Settings, System Monitor) hear it too: same {t,d} envelope as the bus.
  for (const f of curatedFrames()) try { f.contentWindow.postMessage({ t: 'link.state', d: { online } }, '*'); } catch {}
}
function scheduleLinkProbe() {
  if (linkProbeTimer || linkOnline || document.hidden) return;
  linkProbeTimer = setTimeout(async () => {
    linkProbeTimer = null;
    if (linkOnline) return;
    if (await probeLink()) setLink(true);
    else { linkProbeDelay = Math.min(linkProbeDelay * 2, 30000); scheduleLinkProbe(); }
  }, linkProbeDelay);
}
// Something failed: find out whether it is the device or just this request.
async function suspectLink() { setLink(await probeLink()); }
function renderLinkBanner() {
  let bar = document.getElementById('link-down');
  if (!bar) {
    bar = document.createElement('div');
    bar.id = 'link-down'; bar.setAttribute('role', 'status'); bar.setAttribute('aria-live', 'polite');
    document.body.appendChild(bar);
  }
  if (linkOnline) { bar.classList.remove('show'); return; }
  bar.innerHTML = `<span class="ld-ic" aria-hidden="true">\u{1F4E1}</span><span class="ld-tx"><b>${escapeHtml(t('link_down_title'))}</b> ${escapeHtml(t('link_down_body'))}</span>`
    + `<button class="ld-btn" type="button">${escapeHtml(t('link_retry'))}</button>`;
  bar.querySelector('.ld-btn').addEventListener('click', async (e) => {
    const b = e.currentTarget; b.disabled = true;
    const ok = await probeLink();
    b.disabled = false;
    if (ok) setLink(true);
  });
  bar.classList.add('show');
}
document.addEventListener('visibilitychange', () => { if (!document.hidden && !linkOnline) { linkProbeDelay = 3000; scheduleLinkProbe(); } });

async function doRefreshStatus() {
  try {
    // Background poll: two quick tries, not five slow ones — a failure goes to suspectLink(), which
    // settles "device gone" vs "device busy" with one probe instead of 30 s of retries.
    const s = await fetchJSON('/api/status', { tries: 2, timeout: 5000 });
    const _prevVer = lastStatusSnap && lastStatusSnap.version;
    lastStatusSnap = s;                    // kept for newly-opened windows (see setOnFrameLoad)
    if (UpdateCtl && s && s.version && s.version !== _prevVer) UpdateCtl.refresh(s.version);   // clear the update pill right after an install
    setLink(true);
    const txt = t('tray_sd_free', { free: fmtSize(s.storage.free_bytes) });
    document.querySelector('#tray-storage .v').textContent = txt;
    const smStorage = document.getElementById('sm-storage');
    if (smStorage) smStorage.textContent = txt;
    renderNetwork(s.network);
    offerUsbInternet(s.network);             // Handheld USB-gadget internet offer; self-disables elsewhere
    renderBattery(s.battery);                // hidden when the edition reports no battery reading
    // The device was updated under this tab (an OTA): what it can do may have changed, ask again.
    if (s.version) Caps.info().then((c) => { if (c.version && c.version !== s.version) Caps.reset(); }).catch(() => {});
    sdContentChanged(s.sdc);
    // Push browser clock to device once if it hasn't synced with NTP yet. Runs from the post-pairing
    // status loop, so the same-origin pairing cookie rides along automatically (the route is paired-only);
    // costs zero device heap — just sets the RTC. Harmless if it 401s on a degraded/unpaired session.
    if (!s.network.time_synced && !_timePushed) {
      _timePushed = true;
      fetch('/api/time/set', { method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ts: Math.floor(Date.now() / 1000) }) }).catch(() => {});
    }
    // Rebroadcast the snapshot to every open app so they don't each poll /api/status themselves
    // (the shell already fetches it every 15 s; N embedded apps doing the same hammered the
    // single httpd task). Same {t,d} envelope as the WS forward below, so an app consumes it
    // through the same message listener. Apps keep their own fetch only when run standalone.
    for (const f of curatedFrames()) try { f.contentWindow.postMessage({ t: 'status.snapshot', d: s }, '*'); } catch {}
    return true;
  } catch {
    document.querySelector('#tray-storage .v').textContent = t('tray_offline');
    renderNetwork(null);
    suspectLink();
    return false;
  }
}

// Adaptive /api/status polling: pause entirely while the tab is hidden (a background tab learns nothing
// and just hammers the single-task device), and back off 15s→60s on error so a struggling device isn't
// poll-stormed. Base stays 15s (SSID/IP/battery have no bus event, so the poll is their only live source).
// Revived instantly on visibilitychange (see the handler below). Modeled on the WS reconnect discipline.
const STATUS_BASE = 15000, STATUS_MAX = 60000;
let _statusInt = STATUS_BASE, _statusTick = null, _timePushed = false, lastStatusSnap = null;
function scheduleStatus(ms) {
  clearTimeout(_statusTick);
  if (document.hidden) return;
  _statusTick = setTimeout(runStatus, ms ?? _statusInt);
}
async function runStatus() {
  const ok = await doRefreshStatus();
  _statusInt = ok ? STATUS_BASE : Math.min(_statusInt * 2, STATUS_MAX);
  scheduleStatus();
}

// Network indicator in the tray: connected SSID in STA mode, the setup AP name (ESP32 boards), the USB
// cable (Handheld USB gadget, mode 'usb') or no network (Handheld, mode 'none').
function renderNetwork(net) {
  const el = document.getElementById('tray-net');
  if (!el) return;
  let icon, label, title;
  if (!net) { icon = ICONS.offline; label = t('tray_offline'); title = t('net_unreachable'); }
  else if (net.mode === 'sta' && net.ssid) {
    icon = ICONS.wifi; label = net.ssid; title = t('net_wifi_title', { ssid: net.ssid }) + (net.ip ? ` · ${net.ip}` : '');
  } else if (net.mode === 'usb') {
    icon = ICONS.offline; label = 'USB'; title = 'USB' + (net.ip ? ` · ${net.ip}` : '');
  } else if (net.mode === 'none' || net.mode === 'offline') {
    icon = ICONS.offline; label = t('tray_offline'); title = t('tray_offline');
  } else {
    icon = ICONS.ap; label = net.ssid || 'AP'; title = t('net_ap_title', { ssid: net.ssid || '' });
  }
  el.innerHTML = icon + `<span class="v">${escapeHtml(label)}</span>`;
  el.title = title;
  // Keep the Action Center Wi-Fi tile honest: lit only when actually linked in station mode.
  const acWifi = document.getElementById('ac-wifi');
  if (acWifi) acWifi.classList.toggle('active', !!(net && net.mode === 'sta' && net.ssid));
}

// Remote-control indicator: shown when the device has handed its screen over to web
// clients (the firmware publishes system.remote). Mirrors the on-device "Remote session"
// screen so both ends agree on who is in control.
function renderRemote(active, clients) {
  const el = document.getElementById('tray-remote');
  if (!el) return;
  el.hidden = !active;
  if (!active) return;
  const n = Number.isFinite(clients) ? clients : null;
  el.innerHTML = `🎮<span class="v">${escapeHtml(t('remote_controlling'))}${n && n > 1 ? ` (${n})` : ''}</span>`;
  el.title = n && n > 1 ? t('remote_title_many', { n }) : t('remote_title_one');
}

// Device-busy indicator. The firmware's heavy-work arbiter publishes system.busy when it serializes a
// heavy job (outbound TLS, transcribe, model pull) so two can't both OOM the PSRAM-less heap. We show a
// subtle, debounced tray pill — informative only (the arbiter degrades gracefully on its own). The job
// label is mapped to a friendly, LOCALIZED word (was hardcoded Italian in a 5-language OS); we NEVER
// inject the raw event string into innerHTML (XSS-safe).
const BUSY_JOB_KEYS = { proxy: 'busy_job_proxy', llm: 'busy_job_llm', 'anima-get': 'busy_job_anima',
  'anima-post': 'busy_job_anima', transcribe: 'busy_job_transcribe' };
function renderBusy(busy, job) {
  const el = document.getElementById('tray-busy');
  if (!el) return;
  el.hidden = !busy;
  if (!busy) { el.classList.remove('pulse'); return; }
  const label = t(BUSY_JOB_KEYS[job] || 'busy_generic');   // mapped (safe) label only — never the raw job
  el.innerHTML = `⚙️<span class="v">${escapeHtml(label)}</span>`;
  el.title = t('busy_tip');
  el.classList.add('pulse');
}
// debounceMs: short TLS fetches flap busy on/off fast; coalesce them so the pill doesn't flicker.
// Tune this once the real device's busy cadence is observed (proxy fetches vs long model pulls).
const busyCtl = createBusyController({
  show: (job) => renderBusy(true, job),
  hide: () => renderBusy(false),
  debounceMs: 600,
});

// Register the SW for offline caching. We deliberately do NOT auto-reload on controllerchange:
// that reloads the page mid-boot during an update and can trap the user on the splash. The cache
// version bump in sw.js already drops stale caches on activate; new content lands on the next load.
if ('serviceWorker' in navigator) navigator.serviceWorker.register('sw.js').catch(() => {});
boot();

// Optional first-boot pre-copy of ANIMA Local (the ~88 MB offline WASM brain). OFF by default:
// NucleoOS never starts a download on its own — the device is a single-task server, so it pulls one
// thing at a time (see dlgate.js) and only when the user asks. The brain is provisioned explicitly
// from ANIMA ▸ Impostazioni ▸ Modelli. A power user can opt back into background pre-copy by setting
// localStorage 'nucleo.autoDownload'='1'; even then it funnels through the gate with {ifAvailable}, so
// it yields to (never queues ahead of) any user-initiated download and stays self-healing/error-safe.
function warmAnimaLocal() {
  if (localStorage.getItem('nucleo.autoDownload') !== '1') return;        // default: no automatic download
  try {
    import('/apps/anima/local/engine.js').then(async (m) => {
      if (await m.packCached()) return;                                   // already provisioned
      const a = await fetch('/api/auth/status').then((r) => r.json()).catch(() => ({ paired: false }));
      if (pairingRequired(a) && !a.paired) return;                        // not paired yet -> retry next boot
      await m.prefetchPack(null, null, { ifAvailable: true });            // gated; yields to user downloads
    }).catch(() => {});
  } catch {}
}
if ('requestIdleCallback' in window) requestIdleCallback(() => warmAnimaLocal(), { timeout: 8000 });
else setTimeout(warmAnimaLocal, 4000);

// --- OS file dialog for system apps (the 'os-file-dialog' message): the same sheet as file.open/file.save,
// in its "where" mode — the app gets a path and reads or writes it itself through /nucleo-fs.js. One sheet for
// the whole OS: it used to be a second, older dialog here with its own listing code.
async function openOsFileDialog(sourceWindow, opts) {
  const mode = opts.mode === 'save' ? 'save' : 'open';
  const w = WM.list().find((x) => { const f = x.el.querySelector('iframe'); return f && f.contentWindow === sourceWindow; });
  const types = (Array.isArray(opts.filter) ? opts.filter : []).map((x) => String(x).replace(/^\./, ''));
  const got = await fileSheet().pickPath({ appId: w ? w.app.id : '', appName: w ? appName(w.app) : '', mode, types,
    name: opts.defaultName || (mode === 'save' ? 'untitled.txt' : ''), dir: opts.defaultPath, title: opts.title });
  const path = mode === 'save' ? got : (got && got[0]) || null;
  if (opts.id) {
    try { sourceWindow.postMessage({ type: 'os-file-dialog-result', id: opts.id, action: path ? mode : 'cancel', path }, '*'); } catch {}
  }
}
