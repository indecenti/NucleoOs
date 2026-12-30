// The managed components of a release are the ones firmware/dependencies.lock names, on the ESP-IDF it names.
// When a component's idf_component.yml gains a dependency and the lock does not, the component manager solves
// everything again at every build and takes the newest versions of the day, without a word: v0.8.13
// shipped tinyusb 0.21 while the lock said 0.19.
import test from 'node:test';
import assert from 'node:assert/strict';
import { existsSync, readFileSync, readdirSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const read = (...p) => readFileSync(join(root, ...p), 'utf8').replace(/\r/g, '');
const lock = read('firmware', 'dependencies.lock');

function manifests() {
  const dirs = [join('firmware', 'main'), ...readdirSync(join(root, 'firmware', 'components')).map((d) => join('firmware', 'components', d))];
  return dirs.map((d) => join(d, 'idf_component.yml')).filter((f) => existsSync(join(root, f)));
}

// The keys right under "dependencies:", as the component manager names them ("idf" is the framework itself).
function declared(yml) {
  const out = [];
  let on = false;
  for (const line of yml.split('\n')) {
    if (/^\S/.test(line)) on = /^dependencies:/.test(line);
    const m = on && /^ {2}["']?([\w./-]+)["']?:/.exec(line);
    if (m && m[1] !== 'idf') out.push(m[1].includes('/') ? m[1] : `espressif/${m[1]}`);
  }
  return out;
}

test('dependencies.lock names every component the manifests ask for, and no other', () => {
  const want = [...new Set(manifests().flatMap((f) => declared(read(f))))].sort();
  const direct = /^direct_dependencies:\n((?:- .*\n)+)/m.exec(lock)[1].split('\n').filter(Boolean).map((l) => l.slice(2).trim()).sort();
  assert.ok(want.length > 0);
  assert.deepEqual(direct, want, 'run idf.py reconfigure and commit firmware/dependencies.lock');
});

test('the lock and the release workflow name the same ESP-IDF', () => {
  const locked = /^ {2}idf:\n(?: {4}.*\n)*? {4}version: (\S+)/m.exec(lock)[1];
  const ci = /IDF_VERSION: v(\S+)/.exec(read('.github', 'workflows', 'release.yml'))[1];
  assert.equal(locked, ci);
});
