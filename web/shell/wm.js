/* SPDX-License-Identifier: AGPL-3.0-or-later */
// Minimal window manager: open/focus/drag/minimize/close app windows.
// No dependencies. Apps are hosted in an <iframe> pointed at their web route.
// Real-OS extras: per-app geometry memory (via a provider the shell wires up) and
// Windows-11-style snapping — drag to edges/corners, or use the Snap Layouts flyout.
import { brokerToken, withToken } from './appbroker.js';

const layer = document.getElementById('windows');
let z = 10;
// A window may be PINNED above a fixed z (the blocking model installer floats above its OS-wide scrim).
// While pinned, focus() must NOT demote it to the normal counter — otherwise a click to reach its Cancel
// button would drop it under the scrim mid-gesture and the click would miss. null = no pin.
let pinnedTopId = null, pinnedTopZ = '';
const windows = new Map(); // id -> { el, app, min, max, snap, prev, ro }
let onChange = () => {};
let onFrameLoad = () => {};
let onTrustHold = () => {};   // shell-supplied: a window was built frameless because its app's provenance is still pending
let verifier = null;          // shell-supplied: (app) => Promise<true | 'failed' | 'offline'> for apps whose files are served from elsewhere
let geomFor = () => null;  // shell-supplied: last-known geometry for an app id (survives close)
let labelFor = (app) => (app && app.name) || '';   // shell-supplied: the app's name in the active UI language
// Shell-supplied translator for the window chrome (tooltips, the no-route placeholder): this module has no
// i18n of its own. The English fallbacks only show if the shell never wires one.
const CHROME_EN = { win_minimize: 'Minimize', win_maximize: 'Maximize', win_restore: 'Restore', win_close: 'Close', win_no_route: 'No web route declared.',
  win_check_failed: 'This app does not match the signed package it was installed from, so it was not opened.',
  win_check_offline: 'This app cannot be checked right now: the store is not answering. Try again shortly.' };
let tr = (k) => CHROME_EN[k] || k;

export function setOnChange(fn) { onChange = fn; }
// The shell localises app names (i18n catalog, manifest name as fallback) and hands the resolver here,
// so the title bar and the iframe's accessible title follow the OS language.
export function setLabeler(fn) { labelFor = fn; }
// The shell hands in its catalog lookup for the window chrome strings (keys win_*). Re-applied by relabel().
export function setTranslator(fn) { if (typeof fn === 'function') tr = (k) => { const v = fn(k); return v && v !== k ? v : (CHROME_EN[k] || k); }; }
// Called with (iframe, app) each time an app's iframe finishes loading, so the shell can
// inject OS-wide keyboard shortcuts into the app document (same-origin apps only).
export function setOnFrameLoad(fn) { onFrameLoad = fn; }
// Called with (app) when a window opens HELD (its app's trust still 'pending'): the shell can retry the
// provenance read right away instead of leaving the user on a placeholder until its next backoff tick.
export function setOnTrustHold(fn) { if (typeof fn === 'function') onTrustHold = fn; }
// Apps that carry `verify` (a store app whose files the frame loads from the network, e.g. the cloud's store
// proxy) get their frame only after the shell re-checked those files against the signed package, each load.
export function setVerifier(fn) { verifier = typeof fn === 'function' ? fn : null; }
const needsCheck = (app) => !!(app && app.verify && verifier);
// The shell remembers each app's window geometry across closes/reboots and hands it back here.
export function setGeomProvider(fn) { geomFor = fn; }
export function list() { return [...windows.values()]; }
export function active() { return [...windows.values()].find((w) => w.el.classList.contains('active') && !w.min) || null; }

// Tell an app whether its window is currently visible. A minimized window is just CSS-hidden, so
// page-level document.hidden never fires inside the iframe — apps that poll the device (system
// monitor, Wi-Fi scan) would keep hammering it while invisible. This OS primitive lets them pause.
function notifyVis(w, visible) {
  const f = w && w.el.querySelector('iframe');
  if (f) try { f.contentWindow.postMessage({ t: 'os-visibility', d: { visible } }, '*'); } catch {}
}

// ── Feature Policy from the manifest ──────────────────────────────────────────────────────────
// This is the FIRST place a declared `permissions` entry actually constrains an app. Until now the
// field was decorative — nothing in the shell or the firmware ever read it — and because every app
// runs SAME-ORIGIN, the browser's default allowlist of `self` silently handed the microphone, the
// camera and geolocation to all 47 of them, including any app the agent writes and installs.
// Now a device capability is granted only if the manifest asked for it, and the others are DENIED
// explicitly ('none') rather than merely left unused. Scope is honest: this covers exactly the
// capabilities the BROWSER can mediate. `/api/*` capabilities (storage, IR, Wi-Fi) still need the
// broker described in docs — an iframe attribute cannot police them.
const FEATURE_BY_CAP = { 'device.mic': 'microphone', 'device.location': 'geolocation' };
const GATED_FEATURES = ['microphone', 'camera', 'geolocation'];   // camera: no app uses it — deny for all
export function allowAttr(app) {
  const declared = Array.isArray(app && app.permissions) ? app.permissions : null;
  // permissions unknown (registry unreadable) → keep the pre-existing behaviour rather than break
  // dictation/recorder/ANIMA's voice. Failing OPEN here is the status quo, not a new hole; failing
  // closed would silently mute the OS on a transient read error. shell.js logs it loudly.
  const parts = ['fullscreen', 'gamepad', 'autoplay'];
  if (!declared) return parts.join('; ');
  const granted = new Set(declared.map((c) => FEATURE_BY_CAP[c]).filter(Boolean));
  for (const f of GATED_FEATURES) parts.push(granted.has(f) ? f : `${f} 'none'`);
  return parts.join('; ');
}

// The window body: the app's iframe, or a placeholder when the manifest declares no web route.
// Extracted so the Feature-Policy wiring is host-testable — asserting that a declared `device.mic`
// really reaches the rendered `allow` attribute, without needing a browser.
// NB: no `pointer-lock` in the allow list. Chrome does not implement it as a Permissions-Policy
// feature and logs "Unrecognized feature" for every window opened; pointer lock in a same-origin,
// unsandboxed iframe (which this is) is allowed anyway, so the token only ever produced noise.
// Escape for an HTML ATTRIBUTE value. Not decoration: frameHtml built the tag by concatenation and
// interpolated app.name straight into title="…" BEFORE the allow attribute. A name containing a
// double quote closes the title and injects arbitrary attributes — including an `allow` of its own,
// which by the HTML duplicate-attribute rule (the FIRST wins) overrides the computed policy entirely.
// The agent can publish apps with names it chooses, so this was a self-service bypass of the very
// gate this file added. Also used for the window title bar, which is innerHTML too.
export const attr = (v) => String(v == null ? '' : v)
  .replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;').replace(/>/g, '&gt;');

// Apps written by the AGENT run with NO ORIGIN. `sandbox` without allow-same-origin gives the frame an
// opaque origin: the pairing cookie does not ride along, the shell's localStorage is invisible, and
// /api/* is unreachable — which is the half of the boundary the Feature Policy above cannot cover.
// They reach the OS only through the postMessage broker (web/shell/appbroker.js), which grants exactly
// what their manifest declared. allow-forms + allow-modals keep ordinary UI working; popups, top-level
// navigation and downloads stay off. Curated apps are untouched: they are vetted code, and revoking
// their origin would break every one of them at once.
//
// Provenance is FAIL-CLOSED. The shell stamps every installed app with `trust`: 'pending' until the registry
// (or, if that read fails, the shipped built-in list) has vouched for it, then 'trusted' or 'sandbox'. A
// pending app is never given a frame — its window waits (see open/materialise/settleTrust) — and anything
// marked 'sandbox' runs without an origin even when the registry never said created_by:'agent'.
export function isSandboxed(app) { return !!(app && (app.created_by === 'agent' || app.trust === 'sandbox' || app.trust === 'pending')); }
const trustPending = (app) => !!(app && app.trust === 'pending');

export function frameHtml(app, src) {
  const token = isSandboxed(app) ? brokerToken() : '';
  const sandbox = token ? ` sandbox="allow-scripts allow-forms allow-modals" data-nb="${token}"` : '';
  return app && app.route
    ? `<iframe src="${attr(withToken(src, token))}"${sandbox} title="${attr(labelFor(app))}" allow="${attr(allowAttr(app))}"></iframe>`
    : `<div class="placeholder">${glyph(app)}<br><br>${attr(app && labelFor(app))}<br><small>${attr(tr('win_no_route'))}</small></div>`;
}

// An app renaming its own window (postMessage `set-window-title`: "Paint — foto.png", a dirty-dot
// editor). Remembered so a language change does not overwrite it with the plain app name — the app
// re-posts its own title when IT relabels. An empty title hands the bar back to the app name.
export function setTitle(id, title) {
  const w = windows.get(id);
  if (!w) return;
  w.title = title ? String(title) : null;
  const t = w.el.querySelector('.bar .t');
  if (t) t.textContent = w.title || labelFor(w.app);
}

// Repaint every window's name in the current language (the shell calls this on I18N.onChange).
export function relabel() {
  for (const w of windows.values()) {
    const name = labelFor(w.app);
    const t = w.el.querySelector('.bar .t');
    if (t && !w.title) t.textContent = name;
    const f = w.el.querySelector('iframe');
    if (f) f.title = name;
    chromeTitles(w);
  }
}
// The title-bar buttons' tooltips, in the current language and for the current max/restore state.
function chromeTitles(w) {
  const q = (s) => w.el.querySelector('.bar ' + s);
  const mn = q('.min'), mx = q('.max'), cl = q('.close');
  if (mn) mn.title = tr('win_minimize');
  if (mx) mx.title = tr(w.max ? 'win_restore' : 'win_maximize');
  if (cl) cl.title = tr('win_close');
}

// An app window lost one of its own scripts/stylesheets while loading (the Cardputer's single-task httpd
// resets a connection under a burst, and on http:// no service worker retries it): a lost module leaves the
// app dead until it is reopened. The app reports it (the inline guard first in every app's <head>); reload
// that window ONCE per materialisation, after a short pause for the device to drain. Never a loop: a
// resource that keeps failing is left alone. → true when a reload was scheduled.
// Only while the frame is still LOADING: once its 'load' event has fired, a failed script/stylesheet is
// one the app added itself, lazily (Dictation's local vosk.js before its CDN fallback, ANIMA voice, Video
// Studio's ffmpeg) — the app handles that, and reloading the window would throw away the dictation, the
// chat or the project the user is in the middle of.
const RESOURCE_RETRY_MS = 800;
// The iframe's 'load' event reaches the shell a moment BEFORE a report the guard posted during that very
// load (measured: ~2 ms — the report is still queued as a posted message). So "loaded" is flagged through
// the same queue: a MessageChannel hop lands behind every message the frame posted before it finished.
function flagLoaded(w) {
  const gen = w.loadGen = (w.loadGen || 0) + 1;
  const set = () => { if (w.loadGen === gen) w.frameLoaded = true; };
  // A sandboxed frame may live in another process: its report and its 'load' reach the shell by two roads, in any order.
  if (isSandboxed(w.app)) { setTimeout(set, 300); return; }
  try {
    const ch = new MessageChannel();
    ch.port1.onmessage = () => { set(); ch.port1.close(); };
    ch.port2.postMessage(0);
  } catch { set(); }
}
// A new document is about to load in this window's frame (a fresh materialisation, a navigation the caller
// asked for): it gets its own one retry, accepted only while it loads.
function frameLoading(w) { w.loadGen = (w.loadGen || 0) + 1; w.frameLoaded = false; w.resourceRetried = false; }
// A sandboxed frame has no origin: the shell cannot call its reload(), and assigning the same src is no reload either
// (nucleo-app.js took the broker token out of the address, so the two differ only by the fragment: the browser just
// scrolls). It gets a new frame, with a new token; the window keeps the retry it has used.
function reloadFrame(w, f) {
  if (!f.dataset.nb) { try { f.contentWindow.location.reload(); } catch { f.src = f.src; } return; }
  const src = f.getAttribute('src').replace(/[#&]nucleo-broker=[0-9a-f]{32}$/, '');
  w.loadGen = (w.loadGen || 0) + 1; w.frameLoaded = false;
  mountFrame(w, src);
}
export function retryFrame(source) {
  for (const w of windows.values()) {
    const f = w.el.querySelector('iframe');
    if (!f || f.contentWindow !== source) continue;
    if (w.resourceRetried || w.frameLoaded) return false;
    w.resourceRetried = true;
    setTimeout(() => { if (windows.get(w.app.id) === w && f.isConnected) reloadFrame(w, f); }, RESOURCE_RETRY_MS);
    return true;
  }
  return false;
}

// Build the iframe of a deferred window, once, on demand. Everything that reads the frame already
// guards on null (notifyVis, the status broadcast, the shortcut injection), so a pending window is
// simply a window whose app has not loaded yet.
function materialise(w) {
  if (!w || !w.pending || w.holdDeferred || trustPending(w.app)) return;   // provenance unknown: no frame yet
  if (needsCheck(w.app) && w.checked !== w.pending) { check(w); return; }   // served files: checked first
  const src = w.pending;
  w.pending = null;
  frameLoading(w);                                                         // a new frame gets its own one retry, while it loads
  mountFrame(w, src);
}
function mountFrame(w, src) {
  const host = w.el.querySelector('.body');
  if (!host) return;
  host.innerHTML = frameHtml(w.app, src);
  const frame = host.querySelector('iframe');
  if (frame) frame.addEventListener('load', () => {
    flagLoaded(w);
    try { onFrameLoad(frame, w.app); } catch {}
    try { const d = frame.contentDocument; if (d) d.addEventListener('pointerdown', () => focus(w.app.id), true); } catch {}
  });
}

// The check of a served app, once per pending load. Passed: the frame loads (unless the window was minimised
// meanwhile: then on focus, like any deferred window). Failed: the window says why and never gets a frame.
function check(w) {
  if (w.checking) return;
  w.checking = true;
  const src = w.pending;
  Promise.resolve().then(() => verifier(w.app)).catch(() => 'offline').then((res) => {
    w.checking = false;
    if (windows.get(w.app.id) !== w || w.pending !== src) return;          // closed or retargeted meanwhile
    if (res === true) { w.checked = src; if (!w.min) materialise(w); return; }
    w.pending = null;
    const host = w.el.querySelector('.body');
    if (host) host.innerHTML = `<div class="placeholder">${glyph(w.app)}<br><br>${attr(labelFor(w.app))}<br><small>${attr(tr(res === 'failed' ? 'win_check_failed' : 'win_check_offline'))}</small></div>`;
  });
}

// Load a deferred window's app WITHOUT bringing it forward. Resolves once its frame has loaded (or at
// once when there is nothing to load), so the caller can start the next load only after this one:
// session restore walks the restored windows through here one at a time instead of N frames at once.
export function preload(id, timeoutMs = 15000) {
  const w = windows.get(id);
  if (!w || !w.pending || w.min) return Promise.resolve(false);
  // A background load must not steal focus: many apps autofocus an input on load, which would move the
  // keyboard into this window (typing lands in the wrong app) and, through the blur safety net below,
  // raise it over the window the user is actually working in. Hold it "quiet" and hand focus back.
  const prev = document.activeElement;
  w.quiet = true;
  materialise(w);
  const f = w.el.querySelector('iframe');
  if (!f) { w.quiet = false; return Promise.resolve(false); }
  return new Promise((resolve) => {
    // Give focus back if the app grabbed it. Checked twice: right after load, and again once apps that
    // autofocus only after an async init (i18n catalogs, a first fetch) have had time to do so. The user
    // clicking into the window still raises it at any time (its own pointerdown listener).
    const giveBack = () => { try { if (document.activeElement === f && prev && prev !== f && typeof prev.focus === 'function') prev.focus(); } catch {} };
    const done = () => {
      clearTimeout(t);
      setTimeout(() => { giveBack(); resolve(true); }, 150);
      setTimeout(() => { giveBack(); w.quiet = false; }, 1500);
    };
    const t = setTimeout(done, timeoutMs);
    f.addEventListener('load', done, { once: true });
  });
}

// The shell learned (or re-learned) each app's provenance: swap in the fresh app records and load every
// window that was held only because its app's trust was still pending. Minimised ones stay deferred and
// load when focused, like any other deferred window.
export function settleTrust(lookup) {
  for (const w of windows.values()) {
    const fresh = typeof lookup === 'function' ? lookup(w.app.id) : null;
    if (fresh) w.app = fresh;
    if (w.trustHold && !trustPending(w.app)) {
      w.trustHold = false;
      if (!w.min) materialise(w);
    }
  }
}

function focus(id) {
  for (const w of windows.values()) w.el.classList.remove('active');
  const w = windows.get(id);
  if (!w) return;
  materialise(w);                 // a deferred window loads its app the moment it is actually wanted
  const wasMin = w.min;
  w.min = false;
  w.el.classList.remove('hidden');
  w.el.classList.add('active');
  w.el.style.zIndex = (id === pinnedTopId) ? pinnedTopZ : String(++z);   // never demote a pinned-top window
  if (wasMin) notifyVis(w, true);
  onChange();
}

// Click-to-front for APP CONTENT. Mouse events don't bubble out of an <iframe>, so a click on an
// app's body never reaches the outer .win mousedown (which only catches the chrome). When focus
// crosses into an iframe, the top window blurs and that iframe becomes document.activeElement — use
// that to raise its window, so clicking anywhere in any window brings it to the front like a real
// OS. This safety net also covers cross-origin frames; same-origin frames also get a direct
// pointerdown listener (below) for an instant, blur-independent raise.
window.addEventListener('blur', () => {
  setTimeout(() => {
    const ae = document.activeElement;
    if (!ae || ae.tagName !== 'IFRAME') return;
    for (const w of windows.values()) {
      if (w.quiet) continue;                      // a background preload autofocusing is not the user choosing it
      if (w.el.querySelector('iframe') === ae && !w.el.classList.contains('active')) { focus(w.app.id); break; }
    }
  }, 0);
});

// Pin a window above a fixed z-index (e.g. the installer above its scrim) so focus() can't demote it.
// setPinnedTop(null) clears the pin. Idempotent; the shell pairs it with the install block lifecycle.
export function setPinnedTop(id, zIndex) { pinnedTopId = id || null; pinnedTopZ = String(zIndex || ''); }

export function toggle(id) {
  const w = windows.get(id);
  if (!w) return;
  if (w.el.classList.contains('active') && !w.min) { w.min = true; w.el.classList.add('hidden'); notifyVis(w, false); onChange(); }
  else focus(id);
}

// opts.deferred = build the window WITHOUT its iframe. The frame is materialised the first time the
// window is focused. Session restore uses it for windows that were minimised: they belong in the
// taskbar, but creating their iframe at boot means N simultaneous app loads on a device with 4-6
// sockets — for windows the user cannot even see.
//
// opts.reload = reload an ALREADY-OPEN window (to its route, plus `query` if given) — for a caller that has
// just changed the app under it (the agent after updating an app, DOS Importer after installing a game).
// Without it a re-open only focuses the window.
export function open(app, query, opts = {}) {
  const src = app.route ? app.route + (query ? '?' + query : '') : '';
  if (windows.has(app.id)) {                       // already open: optionally navigate, then focus
    const w = windows.get(app.id);
    const iframe = w.el.querySelector('iframe');
    // Navigate ONLY when the caller asked for something (a file, a query, an explicit reload). A bare
    // re-open — a Start/taskbar click, open-app without a query — used to reassign the plain route, which
    // RELOADS the app: Notepad lost its unsaved text just because the user clicked its icon again.
    if (iframe && src && (query || opts.reload)) { frameLoading(w); iframe.src = withToken(src, iframe.dataset.nb || ''); }
    // A DEFERRED window has no iframe yet, so setting .src silently did nothing and it later
    // materialised its OLD pending URL: double-clicking a file with that app minimised opened
    // yesterday's document, with no error to explain it. Retarget the pending load instead.
    else if (!iframe && src && (query || opts.reload || !w.pending)) w.pending = src;
    focus(app.id);
    return;
  }
  const el = document.createElement('div');
  el.className = 'win';
  // Cascade new windows, wrapping back to the top-left before they would start below the work area
  // (with many windows open the 12th+ used to open off-screen and drag the whole page down).
  const A0 = workArea();
  const steps = Math.max(1, Math.floor(Math.max(0, Math.min(A0.w - 380, A0.h - 260)) / 28));
  const n = windows.size % steps;
  el.style.left = (60 + n * 28) + 'px';
  el.style.top = (40 + n * 28) + 'px';

  // A deferred window shows its app glyph until the app is loaded (on focus, or by preload()). So does a
  // window whose app's provenance is still pending: it is built and shown, but gets its frame only once
  // the shell knows whether to sandbox it (settleTrust) — never a guessed-trusted frame first.
  const hold = !opts.deferred && trustPending(app) && !!app.route;
  const served = !opts.deferred && needsCheck(app) && !!app.route;        // its frame waits for check()
  const body = (opts.deferred || hold || served) ? `<div class="placeholder pending" aria-busy="true">${glyph(app)}</div>` : frameHtml(app, src);
  el.innerHTML =
    `<div class="bar"><span class="glyph">${glyph(app)}</span>` +
    `<span class="t">${attr(labelFor(app))}</span>` +
    `<button class="min" title="${attr(tr('win_minimize'))}"><svg viewBox="0 0 11 11" width="11" height="11" fill="none" stroke="currentColor" stroke-width="1.3"><line x1="2" y1="6" x2="9" y2="6" stroke-linecap="round"/></svg></button>` +
    `<button class="max" title="${attr(tr('win_maximize'))}"><svg viewBox="0 0 11 11" width="11" height="11" fill="none" stroke="currentColor" stroke-width="1.2"><rect x="2" y="2" width="7" height="7" rx="1.2"/></svg></button>` +
    `<button class="close" title="${attr(tr('win_close'))}"><svg viewBox="0 0 11 11" width="11" height="11" fill="none" stroke="currentColor" stroke-width="1.3"><line x1="2.6" y1="2.6" x2="8.4" y2="8.4" stroke-linecap="round"/><line x1="8.4" y1="2.6" x2="2.6" y2="8.4" stroke-linecap="round"/></svg></button></div>` +
    `<div class="body">${body}</div>` +
    `<div class="win-resizer n" data-dir="n"></div><div class="win-resizer s" data-dir="s"></div>` +
    `<div class="win-resizer e" data-dir="e"></div><div class="win-resizer w" data-dir="w"></div>` +
    `<div class="win-resizer nw" data-dir="nw"></div><div class="win-resizer ne" data-dir="ne"></div>` +
    `<div class="win-resizer sw" data-dir="sw"></div><div class="win-resizer se" data-dir="se"></div>`;

  layer.appendChild(el);
  const rec = { el, app, min: false, max: false, snap: null, prev: null, pending: (opts.deferred || hold || served) ? src : null, trustHold: hold, frameLoaded: false };
  windows.set(app.id, rec);
  if (hold) { try { onTrustHold(app); } catch {} }

  const frame = el.querySelector('iframe');
  if (frame) frame.addEventListener('load', () => {
    flagLoaded(rec);
    try { onFrameLoad(frame, app); } catch {}
    // Raise this window the instant the user touches its (same-origin) content. Capture phase so it
    // fires even if the app stops propagation; re-added per navigation since the document is fresh.
    try { const d = frame.contentDocument; if (d) d.addEventListener('pointerdown', () => focus(app.id), true); } catch {}
  });

  const bar = el.querySelector('.bar');
  const maxBtn = el.querySelector('.max');
  el.addEventListener('pointerdown', () => focus(app.id));   // click-to-front on touch too
  el.querySelector('.min').addEventListener('click', (e) => { e.stopPropagation(); toggle(app.id); });
  maxBtn.addEventListener('click', (e) => { e.stopPropagation(); maximize(app.id); });
  el.querySelector('.close').addEventListener('click', (e) => { e.stopPropagation(); close(app.id); });
  bar.addEventListener('dblclick', (e) => { if (!e.target.closest('button')) maximize(app.id); });
  attachSnapFlyout(maxBtn, app.id);                // Windows-11 Snap Layouts on hover
  // NOTE: no ResizeObserver here. The explicit resize handles (attachResize) call onChange()
  // once on pointerup; observing every frame floods renderTaskbar()+serialize() and freezes
  // the device mid-drag (esp. the heavy browser iframe).
  drag(el, bar, app.id);
  attachResize(el, app.id);

  const saved = geomFor(app.id);                   // restore this app's last geometry, if any
  if (saved) applyGeom(app.id, saved);
  // A deferred window must NOT be focused here: focus() materialises the frame, which is exactly the
  // load we are deferring. It is being restored minimised, so there is nothing to bring forward —
  // it just needs to exist in the taskbar until the user opens it.
  // opts.visible keeps a deferred window ON SCREEN (session restore of a window that was not minimised):
  // it sits in place with its glyph and loads when preload() reaches it or the user touches it.
  if (opts.deferred) { const w = windows.get(app.id); if (w && !opts.visible) { w.min = true; w.el.classList.add('hidden'); } onChange(); return; }
  focus(app.id);
}

// Bring every floating window back inside the work area. A window dragged to the right edge of a
// wide screen simply VANISHED when the viewport shrank (a resize, a rotation, a smaller monitor):
// its saved left/top were still valid numbers, just off-screen, with no way to reach the title bar
// and drag it back. Called by the shell on resize. Maximized/snapped windows re-derive their own
// rectangle, so they are left alone.
export function clampIntoView() {
  let moved = false;
  // Always leave a grabbable strip of title bar on screen, never a fully off-screen window.
  for (const w of windows.values()) if (!w.max && !w.snap && placeInView(w, false)) moved = true;
  // Deliberately NOT onChange(): this is a DISPLAY correction for the current viewport. Persisting it
  // would let one session on a small screen (a projector, a rotated tablet) permanently collapse a
  // layout built on a large one — the user never asked to move those windows. serialize() reports the
  // remembered place for as long as the window stays where the correction put it (w.viewFix).
  return moved;
}

// Move one floating window into the work area: `full` fits the whole window when it can (a window being
// OPENED), otherwise only a grabbable strip of title bar is guaranteed (a viewport that shrank under open
// windows). Records the correction in w.viewFix so it is never saved as the user's own choice.
function placeInView(w, full) {
  const A = workArea(), el = w.el;
  // Read the STYLE, not the layout: a minimised window is display:none, so offsetLeft/offsetWidth
  // are 0 — and those are exactly the windows that reappear off-screen when they are restored.
  const curLeft = parseInt(el.style.left) || 0, curTop = parseInt(el.style.top) || 0;
  const width = parseInt(el.style.width) || el.offsetWidth || 320;
  const height = parseInt(el.style.height) || el.offsetHeight || 240;
  const maxLeft = Math.max(0, A.w - (full ? width : Math.min(width, 120)));
  const maxTop = Math.max(0, A.h - (full ? height : 34));
  const left = Math.min(Math.max(0, curLeft), maxLeft);
  const top = Math.min(Math.max(0, curTop), maxTop);
  if (left === curLeft && top === curTop) return false;
  const from = w.viewFix ? w.viewFix.from : { x: curLeft, y: curTop };
  w.viewFix = { from, to: { x: left, y: top } };
  el.style.left = left + 'px'; el.style.top = top + 'px';
  return true;
}

// ---- geometry helpers --------------------------------------------------------------------
function curGeom(w) {
  return { left: w.el.style.left, top: w.el.style.top,
    width: w.el.style.width || w.el.offsetWidth + 'px', height: w.el.style.height || w.el.offsetHeight + 'px' };
}
// The desktop work area: the viewport minus the taskbar. (The #windows layer has no intrinsic
// height — its children are absolutely positioned — so we measure the viewport directly, which
// is the same origin window left/top use and matches the CSS `.win.max` rectangle.)
function workArea() {
  const tb = document.getElementById('taskbar');
  const th = tb ? tb.offsetHeight : 44;
  return { w: window.innerWidth, h: window.innerHeight - th };
}
// Pixel rectangle for a snap zone within the work area.
function zoneRect(zone, A) {
  const hw = Math.round(A.w / 2), hh = Math.round(A.h / 2);
  switch (zone) {
    case 'full':  return { left: 0,  top: 0,  width: A.w, height: A.h };
    case 'left':  return { left: 0,  top: 0,  width: hw,  height: A.h };
    case 'right': return { left: hw, top: 0,  width: A.w - hw, height: A.h };
    case 'tl':    return { left: 0,  top: 0,  width: hw,  height: hh };
    case 'tr':    return { left: hw, top: 0,  width: A.w - hw, height: hh };
    case 'bl':    return { left: 0,  top: hh, width: hw,  height: A.h - hh };
    case 'br':    return { left: hw, top: hh, width: A.w - hw, height: A.h - hh };
  }
  return null;
}
// Which snap zone (if any) does a pointer at (px,py) in work-area coords land in?
function detectZone(px, py, A) {
  const EDGE = 18;
  const nearTop = py <= EDGE, nearLeft = px <= EDGE, nearRight = px >= A.w - EDGE, nearBottom = py >= A.h - EDGE;
  if (nearTop) return (px < A.w * 0.18) ? 'tl' : (px > A.w * 0.82) ? 'tr' : 'full';
  if (nearLeft) return py < A.h * 0.34 ? 'tl' : py > A.h * 0.66 ? 'bl' : 'left';
  if (nearRight) return py < A.h * 0.34 ? 'tr' : py > A.h * 0.66 ? 'br' : 'right';
  if (nearBottom) return px < A.w * 0.5 ? 'bl' : 'br';
  return null;
}

// Resize callback: if a SNAPPED window is dragged off its zone size via the grip, it stops
// being snapped (it becomes a floating window at the new size, which then persists correctly).
function onWinResized(w) {
  if (!w) return;
  if (w.snap && !w.max) {
    const r = zoneRect(w.snap, workArea());
    if (Math.abs(w.el.offsetWidth - r.width) > 3 || Math.abs(w.el.offsetHeight - r.height) > 3) {
      w.snap = null; w.el.classList.remove('snapped');
    }
  }
  onChange();
}

// Snap a window to a zone, remembering its floating geometry first so it can be restored.
export function applySnap(id, zone) {
  const w = windows.get(id); if (!w || !zone) return;
  if (!w.snap && !w.max) w.prev = curGeom(w);
  w.el.classList.remove('max', 'snapped');
  if (zone === 'full') {
    w.max = true; w.snap = null; w.el.classList.add('max'); chromeTitles(w);
  } else {
    const r = zoneRect(zone, workArea());
    w.max = false; w.snap = zone; w.el.classList.add('snapped');
    Object.assign(w.el.style, { left: r.left + 'px', top: r.top + 'px', width: r.width + 'px', height: r.height + 'px' });
    chromeTitles(w);
  }
  focus(id);
}

// Keyboard snapping (Win/⌘ + arrows), Windows-11 style. The current state is one of
// F(floating) M(maximized) left/right/tl/tr/bl/br; each arrow steps it through this grid,
// so e.g. Win+Left then Win+Up lands a window in the top-left quarter.
const SNAP_NEXT = {
  left:  { F: 'left',  M: 'left',  left: 'F',  right: 'F',  tl: 'F',    bl: 'F',    tr: 'tl',   br: 'bl' },
  right: { F: 'right', M: 'right', right: 'F', left: 'F',   tr: 'F',    br: 'F',    tl: 'tr',   bl: 'br' },
  up:    { F: 'M',     M: 'M',     left: 'tl', right: 'tr', bl: 'left', br: 'right', tl: 'M',   tr: 'M' },
  down:  { F: 'MIN',   M: 'F',     tl: 'left', tr: 'right', left: 'bl', right: 'br', bl: 'F',   br: 'F' },
};
export function snapByKey(id, dir) {
  const w = windows.get(id); if (!w || !SNAP_NEXT[dir]) return;
  const state = w.max ? 'M' : (w.snap || 'F');
  const next = SNAP_NEXT[dir][state];
  if (next === 'MIN') { w.min = true; w.el.classList.add('hidden'); notifyVis(w, false); onChange(); return; }
  if (next === 'M') { applySnap(id, 'full'); return; }       // force-maximize regardless of current snap
  if (next === 'F') { if (w.max || w.snap) maximize(id); return; }  // restore to floating geometry
  applySnap(id, next);                                       // a half/quarter zone
}

// Re-tile snapped windows when the desktop work area changes (resolution/DeX/rotation).
let retileT = null;
window.addEventListener('resize', () => {
  clearTimeout(retileT);
  retileT = setTimeout(() => {
    const A = workArea(); let any = false;
    for (const w of windows.values()) {
      if (!w.snap || w.max) continue;
      const r = zoneRect(w.snap, A);
      Object.assign(w.el.style, { left: r.left + 'px', top: r.top + 'px', width: r.width + 'px', height: r.height + 'px' });
      any = true;
    }
    if (any) onChange();
  }, 120);
});

// Serialize open windows so the device can restore the session (real-OS behaviour).
// The window's CURRENT location, so a restored window comes back with its CONTENT and not blank.
// Only the geometry used to be saved: reopening put File Commander at its default folder, Notepad on
// an empty buffer and the media player on nothing. Prefer the live location (apps navigate with
// query strings), fall back to the src attribute, and keep it same-origin + bounded.
function liveUrl(w) {
  const f = w.el.querySelector('iframe');
  if (!f) return w.pending || '';                 // never materialised: its pending src is the truth
  try {
    const l = f.contentWindow && f.contentWindow.location;
    if (l && l.origin === location.origin) return (l.pathname + l.search).slice(0, 512);
  } catch {}                                       // cross-origin (an external link) → attribute only
  return (f.getAttribute('src') || '').slice(0, 512);
}

export function serialize() {
  const out = [];
  for (const w of windows.values()) {
    const g = ((w.max || w.snap) && w.prev) ? w.prev : curGeom(w);   // floating geom, so restore works
    let x = parseInt(g.left) || 0, y = parseInt(g.top) || 0;
    // Still where a display correction put it (placeInView) → the user did not move it: keep their place.
    if (w.viewFix && x === w.viewFix.to.x && y === w.viewFix.to.y) { x = w.viewFix.from.x; y = w.viewFix.from.y; }
    out.push({ id: w.app.id, x, y,
      w: parseInt(g.width) || 0, h: parseInt(g.height) || 0,
      min: !!w.min, max: !!w.max, snap: w.snap || null, z: parseInt(w.el.style.zIndex) || 0,
      url: liveUrl(w) });
  }
  return out;
}

// Apply a saved geometry to an already-open window (session restore / per-app memory).
export function applyGeom(id, g) {
  const w = windows.get(id);
  if (!w) return;
  // Start from a FLOATING window. open() may already have applied this app's per-app memory — possibly
  // maximised — and maximize() is a toggle: re-applying a saved `max:true` on top of it un-maximised
  // the window (a maximised Settings came back small), and a saved floating rect landed on a maximised one.
  if (w.max || w.snap) {
    w.el.classList.remove('max', 'snapped');
    w.max = false; w.snap = null;
    chromeTitles(w);
  }
  if (g.x != null) w.el.style.left = g.x + 'px';
  if (g.y != null) w.el.style.top = g.y + 'px';
  if (g.w) w.el.style.width = g.w + 'px';
  if (g.h) w.el.style.height = g.h + 'px';
  if (g.z) { w.el.style.zIndex = g.z; if (g.z > z) z = g.z; }
  // A rectangle remembered on a wider screen must not open off this one (seen on a real device: Settings
  // at x=1385 on a 1366-px laptop). Fit it — for display only, see placeInView / serialize.
  w.viewFix = null;
  placeInView(w, true);
  // A window restored MINIMISED must not be materialised on the way in. maximize()/applySnap() both
  // end in focus(), which builds the iframe — precisely the load being deferred — so a
  // minimised-AND-maximised window still paid for its app at boot. Hold materialisation across the
  // geometry restore, then put it back in the taskbar.
  if (g.min || w.pending) w.holdDeferred = true;   // any deferred window: restoring its geometry is not "wanting" it
  if (g.max) maximize(id);                 // re-maximize (stores current floating geom as prev)
  else if (g.snap) applySnap(id, g.snap);   // re-snap to its half/quarter
  w.holdDeferred = false;
  if (g.min) { w.min = true; w.el.classList.add('hidden'); }
}

// Toggle a window between maximized (fills the desktop) and its prior size/position.
export function maximize(id) {
  const w = windows.get(id);
  if (!w) return;
  if (w.max || w.snap) {                     // restore from maximized OR snapped
    w.el.classList.remove('max', 'snapped');
    if (w.prev) Object.assign(w.el.style, w.prev);
    w.max = false; w.snap = null;
  } else {
    w.prev = curGeom(w);
    w.el.classList.add('max');
    w.max = true;
  }
  chromeTitles(w);
  focus(id);
}

// Minimize every window; if they're already all hidden, restore them (Win "show desktop").
export function showDesktop() {
  const vis = [...windows.values()].filter((w) => !w.min);
  if (vis.length) for (const w of vis) { w.min = true; w.el.classList.add('hidden'); notifyVis(w, false); }
  else for (const w of windows.values()) { w.min = false; w.el.classList.remove('hidden'); notifyVis(w, true); }
  onChange();
}

export function close(id) {
  const w = windows.get(id);
  if (!w) return;
  const wasActive = w.el.classList.contains('active');
  if (w.ro) try { w.ro.disconnect(); } catch {}
  w.el.remove();
  windows.delete(id);
  // Promote a successor. Nothing did, so after closing a window active() returned null and every
  // shortcut that targets "the current window" — Ctrl+W, Ctrl+S, Win+arrows, paste-to-app — went dead
  // until the user happened to click another one. Take the topmost window still on screen, exactly
  // like every desktop OS.
  if (wasActive) {
    const next = [...windows.values()].filter((x) => !x.min)
      .sort((a, b) => (parseInt(b.el.style.zIndex) || 0) - (parseInt(a.el.style.zIndex) || 0))[0];
    if (next) { focus(next.app.id); return; }   // focus() already calls onChange()
  }
  onChange();
}

function glyph(app) { return app.glyph || '▦'; }

// ---- snap preview overlay (shown while dragging near an edge) ----------------------------
let preview = null;
function showPreview(zone) {
  if (!preview) { preview = document.createElement('div'); preview.className = 'snap-preview hidden'; layer.appendChild(preview); }
  const r = zoneRect(zone, workArea());
  Object.assign(preview.style, { left: r.left + 'px', top: r.top + 'px', width: r.width + 'px', height: r.height + 'px' });
  preview.classList.remove('hidden');
}
function hidePreview() { if (preview) preview.classList.add('hidden'); }

// Pointer dragging within the desktop, with Windows-11 edge/corner snapping.
// Title-bar drag on POINTER events. The resize handles 80 lines below already use them
// (attachResize), so this was an internal inconsistency with a user-visible cost: on a touch screen
// a window could be resized but never MOVED. Pointer capture also fixes a long-standing mouse bug —
// dragging fast over an app iframe used to drop the gesture; the iframe is only made inert as a
// belt-and-braces.
// The window-level listeners live only for the duration of a gesture: registered on pointerdown,
// removed in endDrag. Registering them once per window leaked all three (plus the closed window's
// DOM they close over) on every open/close cycle — close() never removed them.
// A maximized/snapped window is torn off only once the pointer has really MOVED (TEAR_PX). Tearing off on
// pointerdown un-maximized the window on a plain click of its title bar, and broke double-click-to-restore:
// the first press restored it, the dblclick then maximized it again.
const TEAR_PX = 5;
function drag(win, handle, id) {
  let sx, sy, ox, oy, moving = false, zone = null, dragPid = null, tearPending = false;
  const tearOff = (e) => {
    const w = windows.get(id);
    tearPending = false;
    if (!w || !(w.max || w.snap)) return;
    const rect = win.getBoundingClientRect();
    const ratioX = rect.width ? (sx - rect.left) / rect.width : 0.5;   // where on the bar it was grabbed
    w.el.classList.remove('max', 'snapped'); w.max = false; w.snap = null;
    chromeTitles(w);
    const prev = w.prev || { width: '520px', height: '360px' };
    const fw = parseInt(prev.width) || 520, fh = parseInt(prev.height) || 360;
    win.style.width = fw + 'px'; win.style.height = fh + 'px';
    win.style.left = Math.max(0, e.clientX - fw * ratioX) + 'px';
    win.style.top = Math.max(0, e.clientY - 17) + 'px';
    sx = e.clientX; sy = e.clientY; ox = win.offsetLeft; oy = win.offsetTop;   // keep dragging from here
  };
  const onMove = (e) => {
    if (!moving || (dragPid != null && e.pointerId !== dragPid)) return;   // a second finger must not steer this window
    if (tearPending) {
      if (Math.abs(e.clientX - sx) <= TEAR_PX && Math.abs(e.clientY - sy) <= TEAR_PX) return;   // a click, not a drag (yet)
      tearOff(e);
    }
    const A = workArea();
    win.style.left = Math.max(0, ox + e.clientX - sx) + 'px';
    win.style.top = Math.min(A.h - 34, Math.max(0, oy + e.clientY - sy)) + 'px';
    zone = detectZone(e.clientX, e.clientY, A);     // pointer is already in work-area coords
    if (zone) showPreview(zone); else hidePreview();
  };
  // One exit for EVERY way a pointer gesture can end. With only pointerup, a cancelled pointer (the
  // browser takes it back, a second touch, the tab losing it) left `moving` true and the iframe stuck
  // at pointerEvents:'none' — the window kept following the cursor and its app stopped accepting clicks.
  const endDrag = (e) => {
    if (!moving) return;
    if (e && e.pointerId != null && dragPid != null && e.pointerId !== dragPid) return;   // not our gesture
    const wasClick = tearPending;              // pressed and released a maximized bar without moving
    moving = false; tearPending = false; hidePreview();
    window.removeEventListener('pointermove', onMove);
    window.removeEventListener('pointerup', endDrag);
    window.removeEventListener('pointercancel', endDrag);
    try { if (dragPid != null) handle.releasePointerCapture(dragPid); } catch {}
    dragPid = null;
    const iframe = win.querySelector('iframe');
    if (iframe) iframe.style.pointerEvents = '';
    if (zone) { applySnap(id, zone); zone = null; }
    else if (!wasClick) onChange();
  };
  handle.addEventListener('pointerdown', (e) => {
    if (e.button !== 0) return;
    if (e.target.closest('button')) return;
    const w = windows.get(id);
    // Dragging a maximized/snapped window "tears it off" (restores its floating size under the cursor) —
    // but only once the pointer actually moves; see TEAR_PX.
    tearPending = !!(w && (w.max || w.snap));
    moving = true; sx = e.clientX; sy = e.clientY;
    ox = win.offsetLeft; oy = win.offsetTop;
    e.preventDefault();
    dragPid = e.pointerId;
    try { handle.setPointerCapture(e.pointerId); } catch {}   // keep the gesture even over an iframe
    const iframe = win.querySelector('iframe');
    if (iframe) iframe.style.pointerEvents = 'none';
    window.addEventListener('pointermove', onMove);
    window.addEventListener('pointerup', endDrag);
    window.addEventListener('pointercancel', endDrag);
  });
  handle.addEventListener('lostpointercapture', endDrag);
}

// ---- Snap Layouts flyout (Windows-11: hover the maximize button) -------------------------
let fly = null, flyId = null, flyHideT = null;
function buildFly() {
  fly = document.createElement('div');
  fly.className = 'snap-fly';
  fly.innerHTML =
    `<div class="lay full"><div class="cell" data-z="full"></div></div>` +
    `<div class="lay two"><div class="cell" data-z="left"></div><div class="cell" data-z="right"></div></div>` +
    `<div class="lay quad"><div class="cell" data-z="tl"></div><div class="cell" data-z="tr"></div>` +
      `<div class="cell" data-z="bl"></div><div class="cell" data-z="br"></div></div>`;
  fly.addEventListener('mouseenter', () => clearTimeout(flyHideT));
  fly.addEventListener('mouseleave', hideFly);
  fly.addEventListener('click', (e) => { const c = e.target.closest('.cell'); if (c && flyId) { applySnap(flyId, c.dataset.z); hideFly(); } });
  document.body.appendChild(fly);
}
function showFly(id, btn) {
  if (!fly) buildFly();
  clearTimeout(flyHideT);
  flyId = id;
  fly.style.visibility = 'hidden'; fly.style.display = 'grid';
  const r = btn.getBoundingClientRect();
  const fw = fly.offsetWidth, fh = fly.offsetHeight;
  let left = Math.round(r.left + r.width / 2 - fw / 2);
  left = Math.max(6, Math.min(left, window.innerWidth - fw - 6));
  let top = r.bottom + 6;
  if (top + fh > window.innerHeight - 6) top = r.top - fh - 6;
  fly.style.left = left + 'px'; fly.style.top = top + 'px';
  fly.style.visibility = 'visible';
}
function hideFly() { if (fly) fly.style.display = 'none'; flyId = null; }
function attachSnapFlyout(btn, id) {
  let openT = null, pressT = null;
  btn.addEventListener('mouseenter', () => { openT = setTimeout(() => showFly(id, btn), 350); });
  btn.addEventListener('mouseleave', () => { clearTimeout(openT); flyHideT = setTimeout(hideFly, 250); });
  // Touch has no hover, so the Snap layouts were simply unreachable with a finger.
  // Long-press the maximize button is the same gesture Windows uses for it.
  btn.addEventListener('pointerdown', (e) => {
    if (e.pointerType !== 'touch') return;
    pressT = setTimeout(() => { showFly(id, btn); pressT = null; }, 500);
  });
  const cancelPress = () => { clearTimeout(pressT); pressT = null; };
  btn.addEventListener('pointerup', cancelPress);
  btn.addEventListener('pointercancel', cancelPress);
  btn.addEventListener('pointermove', cancelPress);
}

// Window resizing from all edges and corners
function attachResize(win, id) {
  const resizers = win.querySelectorAll('.win-resizer');
  resizers.forEach(r => {
    r.addEventListener('pointerdown', e => {
      if (e.button !== 0) return;
      e.preventDefault(); e.stopPropagation();
      focus(id);
      const w = windows.get(id);
      if (w.max || w.snap) {
        w.el.classList.remove('max', 'snapped'); w.max = false; w.snap = null;
        chromeTitles(w);
      }
      const dir = r.dataset.dir;
      const startX = e.clientX, startY = e.clientY;
      const startW = win.offsetWidth, startH = win.offsetHeight;
      const startL = win.offsetLeft, startT = win.offsetTop;
      const minW = 240, minH = 160;
      
      const iframe = win.querySelector('iframe');
      if (iframe) iframe.style.pointerEvents = 'none';

      // Same discipline as drag(): capture the pointer so the gesture survives crossing another
      // window's iframe, and end it on cancel/lostcapture too — with only pointerup, a lost pointer
      // left the window resizing on every mouse move with its iframe stuck inert.
      const pid = e.pointerId;
      try { r.setPointerCapture(pid); } catch {}

      const move = (ev) => {
        if (ev.pointerId !== pid) return;
        let dx = ev.clientX - startX, dy = ev.clientY - startY;
        let newW = startW, newH = startH, newL = startL, newT = startT;
        if (dir.includes('e')) newW = startW + dx;
        if (dir.includes('w')) { newW = startW - dx; newL = startL + dx; }
        if (dir.includes('s')) newH = startH + dy;
        if (dir.includes('n')) { newH = startH - dy; newT = startT + dy; }

        // Clamp to the minimum by moving only the edge being dragged: shifting newL/newT regardless of
        // direction made a sw corner dragged past the min height move the TOP edge, an ne corner the LEFT.
        if (newW < minW) { if (dir.includes('w')) newL -= (minW - newW); newW = minW; }
        if (newH < minH) { if (dir.includes('n')) newT -= (minH - newH); newH = minH; }
        if (dir.includes('n') && newT < 0) { newH += newT; newT = 0; }

        win.style.width = newW + 'px'; win.style.height = newH + 'px';
        if (dir.includes('w') || dir.includes('n')) {
          win.style.left = newL + 'px'; win.style.top = newT + 'px';
        }
      };
      let done = false;
      const up = (ev) => {
        if (done || (ev && ev.pointerId != null && ev.pointerId !== pid)) return;
        done = true;
        window.removeEventListener('pointermove', move);
        window.removeEventListener('pointerup', up);
        window.removeEventListener('pointercancel', up);
        r.removeEventListener('lostpointercapture', up);
        try { r.releasePointerCapture(pid); } catch {}
        if (iframe) iframe.style.pointerEvents = '';
        onChange();
      };
      window.addEventListener('pointermove', move);
      window.addEventListener('pointerup', up);
      window.addEventListener('pointercancel', up);
      r.addEventListener('lostpointercapture', up);
    });
  });
}
