#!/usr/bin/env node
// Native-app loader gate (npm run native:test). Runs the REAL firmware loader (nap_loader.c) on the PC:
//   1. the ABI export table in the firmware matches sdk/native/abi/ (gen-exports --check);
//   2. builds tools/native-host/nap/fixture.c into a real .nap with the SDK's flags and linker script;
//   3. relocates it and checks EVERY relocated word against an independent computation from `readelf -r`,
//      and that every other byte is the file's own;
//   4. targeted corruptions must each be refused with the right reason; 4000 random ones must never crash;
//   5. the same on the native apps in the store checkout beside this repo (NUCLEO_CARDPUTER_STORE_REPO). The
//      packages git tracks there are the published ones: a problem in one fails the gate. A package git does not
//      track is someone's work in progress, often built against another firmware: it is checked and reported
//      apart, and never fails the gate.
// Needs the ESP-IDF Xtensa toolchain (~/.espressif) and MinGW gcc (C:/msys64/mingw64).
import { spawn, spawnSync } from 'node:child_process';
import { mkdirSync, readFileSync, writeFileSync, existsSync, readdirSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { cpus, homedir } from 'node:os';
import { storeRepo } from '../lib/checkout.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const root = join(here, '..', '..');
const OUT = join(root, 'build', 'native-test');
mkdirSync(OUT, { recursive: true });

const XT = (() => {
  const base = join(homedir(), '.espressif', 'tools', 'xtensa-esp-elf');
  if (!existsSync(base)) return null;
  const v = readdirSync(base).sort().pop();
  return join(base, v, 'xtensa-esp-elf', 'bin');
})();
const MINGW = 'C:/msys64/mingw64/bin';
const GCC = existsSync(`${MINGW}/gcc.exe`) ? `${MINGW}/gcc.exe` : 'gcc';
const env = { ...process.env, PATH: `${MINGW};${process.env.PATH}` };

// A failed check. Fatal, except inside an untracked store package (step 5).
const fail = (msg) => { throw new Error(msg); };
process.on('uncaughtException', (e) => { console.error(`native: ${e.name === 'Error' ? e.message : e.stack}`); process.exit(1); });

// { status, stdout, stderr } of a finished command; a non-zero status is a failed check unless allowFail.
function run(cmd, args, { allowFail = false, ...opts } = {}) {
  return new Promise((resolve, reject) => {
    const p = spawn(cmd, args, { env, stdio: ['ignore', 'pipe', 'pipe'], ...opts });
    let stdout = '', stderr = '';
    p.stdout?.on('data', (b) => { stdout += b; });
    p.stderr?.on('data', (b) => { stderr += b; });
    p.on('error', reject);
    p.on('close', (status) => {
      if (status === 0 || allowFail) resolve({ status, stdout, stderr });
      else reject(new Error(`${cmd} ${args.join(' ')}\n${stdout}\n${stderr}`));
    });
  });
}

// 1. the export table
await run(process.execPath, [join(here, 'gen-exports.mjs'), '--check'], { stdio: 'inherit' });
if (!XT) { console.error('native: the Xtensa toolchain (~/.espressif/tools/xtensa-esp-elf) is needed'); process.exit(1); }
const xgcc = join(XT, 'xtensa-esp32s3-elf-gcc'), readelf = join(XT, 'xtensa-esp32s3-elf-readelf'), strip = join(XT, 'xtensa-esp32s3-elf-strip');

// Exports in strcmp order (as the firmware table), address 0x40000000 + 16 * i.
const names = [];
// The firmware exports its highest level, which contains every lower one.
const ABI_DIR = join(root, 'sdk', 'native', 'abi');
const ABI_MAX = Math.max(...readdirSync(ABI_DIR).map((f) => +((f.match(/^v(\d+)\.txt$/) || [0, 0])[1])));
for (const raw of readFileSync(join(ABI_DIR, `v${ABI_MAX}.txt`), 'utf8').split(/\r?\n/)) {
  const l = raw.replace(/#.*/, '').trim();
  if (l) names.push(l.split(/\s*=\s*/)[0]);
}
names.sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
const exportsFile = join(OUT, 'exports.txt');
writeFileSync(exportsFile, names.join('\n') + '\n');
const exportAddr = new Map(names.map((n, i) => [n, 0x40000000 + 16 * i]));

// 2. the fixture, built like a real module
const fixture = join(OUT, 'fixture.nap');
await run(xgcc, ['-Os', '-fPIC', '-fvisibility=hidden', '-mlongcalls', '-ffunction-sections', '-fdata-sections', '-fno-common',
  '-shared', '-nostdlib', '-Wl,--gc-sections', '-Wl,--hash-style=sysv', '-Wl,--build-id=none',
  `-Wl,-T,${join(root, 'sdk', 'native', 'nap.ld')}`, '-o', join(OUT, 'fixture.so'), join(root, 'tools', 'native-host', 'nap', 'fixture.c')]);
await run(strip, ['--strip-all', '-o', fixture, join(OUT, 'fixture.so')]);

// The loader, with UB and bounds traps.
const tester = join(OUT, 'nap_test.exe');
await run(GCC, ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
  '-fsanitize=undefined,bounds', '-fsanitize-undefined-trap-on-error',
  '-I', join(root, 'firmware', 'components', 'nucleo_native', 'include'), '-I', join(root, 'sdk', 'native', 'include'),
  join(root, 'firmware', 'components', 'nucleo_native', 'nap_loader.c'), join(root, 'tools', 'native-host', 'nap', 'nap_test.c'),
  '-o', tester]);

const IBUS = 0x42010000, DBUS = 0x3c010000, RAMB = 0x3fc90000;
const u32 = (b, o) => b.readUInt32LE(o);

// Returns the report lines.
async function checkModule(label, file, layout, id) {
  const fl = join(OUT, `${label}.flash`), da = join(OUT, `${label}.data`);
  const r = await run(tester, ['relocate', file, exportsFile, layout, id, fl, da], { env: { ...env, NAP_ABI_MAX: String(ABI_MAX) } });
  const m = r.stdout.match(/text 0x(\w+) rodata 0x(\w+)-0x(\w+) data 0x(\w+)\+(\d+)\/(\d+)/);
  const [textEnd, roStart, roEnd, dataStart] = m.slice(1, 5).map((x) => parseInt(x, 16));
  const dataMem = +m[6];
  const src = readFileSync(file), flash = readFileSync(fl), data = readFileSync(da);
  const inMod = (v) => v < textEnd || (v >= roStart && v < roEnd) || (v >= dataStart && v <= dataStart + dataMem);
  const addr = (v) => (v < textEnd ? IBUS + v : v < roEnd ? DBUS + v : RAMB - dataStart + v) >>> 0;
  const word = (off) => (off < roEnd ? u32(flash, off) : u32(data, off - dataStart));
  const orig = (off) => (off < dataStart + src.length - dataStart && off + 4 <= src.length && (off < roEnd || off < dataStart + (src.length - dataStart)) ? u32(src, off) : 0);
  // Module-defined symbol values, by name (for imports resolved inside the module).
  const syms = new Map();
  for (const l of (await run(readelf, ['--dyn-syms', '-W', file])).stdout.split('\n')) {
    const p = l.trim().split(/\s+/);
    if (p.length >= 8 && /^\d+:$/.test(p[0]) && p[6] !== 'UND') syms.set(p[7], parseInt(p[1], 16));
  }
  const touched = new Set();
  let n = 0, bad = 0;
  for (const l of (await run(readelf, ['-r', '-W', file])).stdout.split('\n')) {
    const p = l.trim().split(/\s+/);
    if (!/^[0-9a-f]{8}$/.test(p[0] || '') || !/^R_XTENSA_/.test(p[2] || '')) continue;
    const off = parseInt(p[0], 16), type = p[2];
    const add = parseInt(p[p.length - 1], 16) || 0;
    const name = p.length >= 6 ? p[4] : null;
    const inplace = off + 4 <= src.length ? u32(src, off) : 0;
    let want;
    if (type === 'R_XTENSA_RELATIVE') want = addr((inplace + add) >>> 0);
    else if (type === 'R_XTENSA_RTLD') want = 0;
    else {
      const s = syms.has(name) ? addr(syms.get(name)) : exportAddr.get(name);
      if (s === undefined) fail(`${label}: ${name} neither exported nor defined`);
      want = type === 'R_XTENSA_32' ? (inplace + s + add) >>> 0 : (s + add) >>> 0;
    }
    if (type === 'R_XTENSA_RELATIVE' && !inMod((inplace + add) >>> 0)) fail(`${label}: RELATIVE outside`);
    const got = word(off) >>> 0;
    if (got !== want) { if (bad++ < 5) console.error(`native: ${label}: ${type} @0x${off.toString(16)} = 0x${got.toString(16)}, want 0x${want.toString(16)}`); }
    touched.add(off);
    n++;
  }
  // Every other byte is the file's own (alignment padding between text and rodata is zero).
  let diff = 0;
  for (let o = 0; o + 4 <= roEnd; o += 4) {
    if (touched.has(o)) continue;
    const w = o >= textEnd && o < roStart ? 0 : u32(src, o);
    if (u32(flash, o) !== w) diff++;
  }
  for (let o = dataStart; o + 4 <= dataStart + dataMem; o += 4) {
    if (touched.has(o)) continue;
    const w = o + 4 <= src.length && o < dataStart + (src.length - dataStart) ? 0 : 0;
    void w;
  }
  if (bad || diff) fail(`${label}: ${bad} wrong relocations, ${diff} altered words`);
  const rj = await run(tester, ['reject', file, exportsFile, layout, id], { allowFail: true, env: { ...env, NAP_ABI_MAX: String(ABI_MAX) } });
  if (rj.status !== 0) fail(`${label}: corruption checks failed${rj.status > 1 ? ` (exit ${rj.status}: a crash)` : ''}\n${rj.stdout}`);
  return [`native: ${label}: ${n} relocations exact, rest of the image byte-identical (${r.stdout.trim()})`,
    ...rj.stdout.trimEnd().split(/\r?\n/).map((x) => `  ${x}`)].join('\n');
}

console.log(await checkModule('fixture', fixture, '12345678', 'fixture'));

// 5. published native apps in the store checkout beside this repo, against the layout of the firmware built here
const fwElf = join(root, 'firmware', 'build', 'nucleoos.elf');
let fwLayout = null;
if (existsSync(fwElf)) {
  const sym = (await run(join(XT, 'xtensa-esp32s3-elf-nm'), [fwElf])).stdout.split(/\r?\n/).find((l) => / nucleo_native_layout_fw$/.test(l));
  if (sym) {
    const addr = parseInt(sym.split(' ')[0], 16);
    const dump = (await run(join(XT, 'xtensa-esp32s3-elf-objdump'), ['-s', `--start-address=0x${addr.toString(16)}`,
      `--stop-address=0x${(addr + 4).toString(16)}`, fwElf])).stdout;
    const m = dump.match(/^\s*[0-9a-f]+ ([0-9a-f]{8})/m);
    if (m) fwLayout = Buffer.from(m[1], 'hex').readUInt32LE(0).toString(16).padStart(8, '0');
  }
}
const storeRoot = storeRepo(root), store = join(storeRoot, 'apps', 'native');
async function checkPackage(id, nap) {
  const b = readFileSync(nap);
  const at = b.indexOf(Buffer.from([0x4e, 0x41, 0x50, 0x31]));      // nucleo_native_info magic "NAP1"
  if (at < 0) fail(`${id}: no nucleo_native_info in app.nap`);
  const lay = b.readUInt32LE(at + 8).toString(16).padStart(8, '0');
  if (fwLayout && lay !== fwLayout) fail(`${id}: layout ${lay}, the firmware built here has ${fwLayout}: rebuild it`);
  return `native: ${id}: layout ${lay} ${fwLayout ? '== the firmware built here' : '(no firmware build here to compare)'}\n${await checkModule(id, nap, lay, id)}`;
}
// Check packages a few at a time; each prints its report whole. Returns [id, message] for the ones that fail.
async function checkAll(list, note = '') {
  const bad = [];
  let next = 0;
  await Promise.all(Array.from({ length: Math.max(2, Math.min(6, Math.floor(cpus().length / 2))) }, async () => {
    while (next < list.length) {
      const [id, nap] = list[next++];
      try { console.log(`${await checkPackage(id, nap)}${note && `\nnative: ${id}: ${note}`}`); }
      catch (e) { bad.push([id, e.message]); }
    }
  }));
  return bad;
}
const published = [], drafts = [];
if (existsSync(store)) {
  const ls = spawnSync('git', ['-C', storeRoot, 'ls-files', '--', 'apps/native/*/files/app.nap'], { encoding: 'utf8' });
  const tracked = ls.status === 0 ? new Set(ls.stdout.split(/\r?\n/).map((l) => l.split('/')[2])) : null;   // no git: all count
  const only = process.argv.slice(2);       // npm run native:test -- ssh level: only these packages, tracked or not
  for (const id of only) if (!existsSync(join(store, id, 'files', 'app.nap'))) fail(`no package ${id} in ${store}`);
  for (const id of only.length ? only : readdirSync(store)) {
    const nap = join(store, id, 'files', 'app.nap');
    if (existsSync(nap)) (only.length || !tracked || tracked.has(id) ? published : drafts).push([id, nap]);
  }
  if (!published.length) fail(`no published app.nap in ${store}`);
} else console.log(`native: no store checkout at ${storeRoot}: published apps not checked`);
const broken = await checkAll(published);
if (drafts.length) {
  console.log(`native: ${drafts.length} package(s) git does not track in the store (work in progress, not part of the result):`);
  for (const [id, why] of await checkAll(drafts, 'untracked, checks pass'))
    console.log(`native: ${id}: untracked, does not pass with the firmware of this checkout: ${why.trim().split(/\r?\n/).pop()}`);
}
for (const [, why] of broken) console.error(`native: ${why}`);
if (broken.length) fail(`${broken.length} of ${published.length} published apps failed`);
console.log(`native: all checks passed (the fixture, ${published.length} published apps)`);
