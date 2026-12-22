// Browser E2E — what a user meets around the Store on a device that has just been updated. Three defects found on a
// real Cardputer (v0.8.12): a Store app whose window lost a file went on without it (the shell dropped the report
// of a sandboxed window); after the SD content update the open page went on with the old web OS and the old answer to
// "can this device install apps"; the Updates app never named the SD content, only instructions for developers.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { launchBrowser, findChrome } from './cdp.mjs';
import { startSim, REPO } from './sim.mjs';
import { bootShell } from './shell.mjs';

const HOST_RULES = '--host-resolver-rules=MAP nucleo.test 127.0.0.1';
const skip = !findChrome() && 'no Chrome/Edge installed';
const J = JSON.stringify;
const read = (...p) => readFileSync(join(REPO, ...p), 'utf8').replace(/^\ufeff/, '');
const SD_REG = JSON.parse(read('tools', 'sd-sim', 'system', 'registry', 'apps.json'));
const REG = { ...SD_REG, installed: [...SD_REG.installed, { id: 'contatore', version: '0.1.0', path: '/apps/contatore', enabled: true, autostart: false, permissions: [], created_by: 'agent' }] };
// The guard of every published app, then one classic script of its own (what a sandboxed app can load).
const GUARD = /<script>\/\* NucleoOS resource guard[\s\S]*?<\/script>/.exec(read('apps', 'updates', 'www', 'index.html'))[0];
const APP = `<!doctype html><html><head><meta charset="utf-8">${GUARD}<title>Contatore</title><script src="/nucleo-app.js"></script></head>
<body><script src="app.js"></script></body></html>`;
const APP_JS = `NucleoApp.ready.then((a) => parent.postMessage({ t: 'alive', lang: a.lang, hash: location.hash }, '*'));`;

test('a sandboxed app that loses a file while loading: its window reloads once, and never in a loop', { skip }, async (t) => {
  process.env.SIM_REGISTRY_FROM_SD = '1';
  let sim; try { sim = await startSim({ seed: {
    '/system/registry/apps.json': REG,
    '/apps/contatore/www/index.html': APP, '/apps/contatore/www/app.js': APP_JS,
    '/system/config/session.json': { windows: [], geom: {} },
  } }); } finally { delete process.env.SIM_REGISTRY_FROM_SD; }
  const browser = await launchBrowser({ args: [HOST_RULES] });
  t.after(async () => { await browser.close(); await sim.stop(); });
  await sim.control('/api/_sim/apps', { add: { id: 'contatore', name: 'Contatore', route: '/apps/contatore/', icon: '', enabled: true } });
  const page = await browser.newPage();
  await page.setViewport(1280, 800);
  assert.ok(await bootShell(page, sim, { lang: 'it' }), 'desktop never came up');
  await page.eval(`(window.__alive = [], addEventListener('message', (e) => { if (e.data && e.data.t === 'alive') window.__alive.push(e.data); }), true)`);
  const loads = async () => { const st = await sim.control('/api/_sim/stats');
    return Object.entries(st.byPath).filter(([k]) => /^\/apps\/contatore\/(index\.html)?$/.test(k)).reduce((n, [, v]) => n + v, 0); };
  const open = () => page.eval(`window.postMessage({ type: 'open-app', id: 'contatore' }, location.origin)`);
  const closeAll = async () => { await sim.control('/api/_sim/fault', { clear: true });
    await page.eval(`document.querySelectorAll('.win button.close').forEach((b) => b.click())`);
    await page.waitFor(`document.querySelectorAll('.win').length === 0`, { timeout: 4000 }); };

  await t.test('one lost file: the app works after one reload, still sandboxed, still served by the broker', async () => {
    await sim.control('/api/_sim/fault', { route: '/apps/contatore/app.js', status: 503, times: 1 });
    await sim.control('/api/_sim/stats', { reset: true });
    await open();
    const ok = await page.waitFor(`window.__alive.length > 0`, { timeout: 12000 }).catch(() => false);
    const n = await loads();
    const sandbox = await page.eval(`(document.querySelector('.win iframe') || { getAttribute() {} }).getAttribute('sandbox')`);
    await closeAll();
    assert.ok(ok, 'the app stayed blank');
    assert.equal(n, 2, 'exactly one reload');
    assert.equal(sandbox, 'allow-scripts allow-forms allow-modals');
    assert.deepEqual(await page.eval(`window.__alive.map((a) => [a.lang, a.hash])`), [['it', '']], 'the broker answered the new frame, its token out of the address');
  });

  await t.test('a file that keeps failing: one retry, then the window is left alone', async () => {
    await sim.control('/api/_sim/fault', { route: '/apps/contatore/app.js', status: 503, times: 0 });
    await sim.control('/api/_sim/stats', { reset: true });
    await open();
    await new Promise((r) => setTimeout(r, 5000));
    const n = await loads();
    await closeAll();
    assert.equal(n, 2, 'one retry, no loop');
  });
});

test('SD content updated under an open page: the old capabilities are forgotten and a reload is offered', { skip }, async (t) => {
  const sim = await startSim();
  const browser = await launchBrowser({ args: [HOST_RULES] });
  t.after(async () => { await browser.close(); await sim.stop(); });
  await sim.control('/api/_sim/sdc', { status: 'outdated', card: '0.6.0' });
  const page = await browser.newPage();
  await page.setViewport(1280, 800);
  assert.ok(await bootShell(page, sim, { lang: 'it' }));
  const S = JSON.parse(read('web', 'shell', 'i18n', 'shell.it.json'));
  const CAPS = `(sessionStorage.getItem('nucleo.caps.v2') || '')`;
  assert.ok(await page.waitFor(`${CAPS}.includes('"caps"')`, { timeout: 20000 }), 'the desktop asked what the device can do');
  await page.eval(`sessionStorage.setItem('nucleo.caps.v2', ${CAPS}.replace('"caps":[', '"caps":["old.card",'))`);
  await new Promise((r) => setTimeout(r, 1000));
  await sim.control('/api/_sim/sdc', { status: 'complete' });
  const modal = `(document.querySelector('.os-modal') || {}).textContent || ''`;
  assert.ok(await page.waitFor(`(${modal}).includes(${J(S.sd_updated_title)})`, { timeout: 40000 }), 'the desktop says the content was updated');
  assert.equal(await page.eval(`${CAPS}.includes('old.card')`), false, 'the old answer is gone');
  await page.eval(`(window.__old = 1, document.querySelector('.os-modal [data-act="ok"]').click(), true)`);
  assert.ok(await page.waitFor(`window.__old === undefined && document.readyState === 'complete'`, { timeout: 20000 }), 'the page reloaded');

  // And a plain reload of the tab is enough on its own, whatever the page noticed.
  await page.waitFor(`${CAPS}.includes('"caps"')`, { timeout: 20000 });
  await page.eval(`(sessionStorage.setItem('nucleo.caps.v2', ${CAPS}.replace('"caps":[', '"caps":["old.card",')), location.reload(), true)`);
  assert.ok(await page.waitFor(`${CAPS}.includes('"caps"') && !${CAPS}.includes('old.card')`, { timeout: 20000 }), 'a reload asks the device again');
});

test('Updates: the SD content is shown, with the way to update it, where the device updates it by itself', { skip }, async (t) => {
  const sim = await startSim();
  const browser = await launchBrowser({ args: [HOST_RULES] });
  t.after(async () => { await browser.close(); await sim.stop(); });
  const S = JSON.parse(read('apps', 'updates', 'www', 'i18n.it.json'));
  const page = await browser.newPage();
  await bootShell(page, sim, { lang: 'it', wait: false });
  const show = async (sdc) => {
    await sim.control('/api/_sim/sdc', sdc);
    await page.goto(`${sim.origin}/apps/updates/`);
    await page.waitFor(`document.querySelector('[data-i18n="sd_title"]').textContent === ${J(S.sd_title)} && document.getElementById('version').textContent !== '…'`, { timeout: 20000 });
    return page.eval(`({ sd: !document.getElementById('sd-card').hidden, dev: !document.getElementById('app-card').hidden,
      on: document.getElementById('sd-on').textContent, state: document.getElementById('sd-state').textContent, primary: document.getElementById('sd-open').classList.contains('primary') })`);
  };
  assert.deepEqual(await show({ status: 'outdated', card: '0.6.0' }), { sd: true, dev: false, on: 'v0.6.0', state: S.sd_outdated, primary: true });
  const ok = await show({ status: 'complete' });
  assert.deepEqual([ok.sd, ok.dev, ok.state, ok.primary], [true, false, S.sd_ok, false]);
  await page.eval(`document.getElementById('sd-open').click(), true`);
  assert.ok(await page.waitFor(`location.pathname === '/apps/settings/' && [...document.querySelectorAll('.nav-item.on, .nav-item.active, .nav-item[aria-selected="true"]')].length > 0`, { timeout: 30000 }), 'the button opens Settings');
  const old = await show({ absent: true });
  assert.deepEqual([old.sd, old.dev], [false, true], 'firmware that cannot update the card is not offered it');
});
