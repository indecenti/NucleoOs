#!/usr/bin/env node
// Native games: the device-side RAM / stack / flash audit (npm run games:ram).
//
// Recompiles each game's CURRENT sources with the real xtensa toolchain and the exact flags of the last
// firmware configure (firmware/build/compile_commands.json, so run a firmware build once first; a git worktree
// without one uses the main checkout's), into a temp folder — the firmware build dir is never touched — with
// -fstack-usage, and reports per game:
//   static RAM  .bss + .data: working memory outside APP_RAM. In the firmware it is resident ALL THE TIME, even
//               with the game closed; in a store game it is allocated in one block when the game opens
//   flash       .text + .rodata (+ literals): what the game costs in the image, or in its .nap. A module's constant
//               tables that hold pointers (.data.rel.ro) count here: nap.ld puts them in its flash segment
//   stack       the biggest function frames: the games run on the MAIN task (8 KB, shared with the launcher's
//               frames below), so one big frame or a deep chain of them overflows it
// A game that ships from the store (CONFIG_NUCLEO_STORE_*, the default) is an EMPTY file in the firmware build:
// it is compiled here as the module it is, with the flags the store builds it with (NAP_MODULE, -fPIC).
// The runtime heap (peak, largest block, leaks) is measured by run.mjs in the harness.
// Fails when a game's static RAM is over STATIC_MAX, a single frame is over FRAME_MAX, or a source compiles to
// nothing (then there is no measurement, whatever the reason).
//   node tools/native-host/ram-audit.mjs [id,...|all]
import { execFile } from 'node:child_process';
import { readFileSync, mkdirSync, readdirSync, rmSync, existsSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { cpus, tmpdir } from 'node:os';
import { promisify } from 'node:util';
import { GAMES } from './games.mjs';
import { mainCheckout } from '../lib/checkout.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const root = join(here, '..', '..');
const APPS = join(root, 'firmware', 'components', 'nucleo_app');
const STATIC_MAX = 2048;          // B of .bss+.data a game may have (APP_RAM is the place for more)
const FRAME_MAX = 1536;           // B: one function frame on the 8 KB main task

// The configured firmware: this checkout's, or the main checkout's for a git worktree (flags and sdkconfig from
// there, sources and headers of the firmware components from here).
const commands = (r) => join(r, 'firmware', 'build', 'compile_commands.json');
const cfgRoot = existsSync(commands(root)) ? root : mainCheckout(root);
const ccPath = commands(cfgRoot);
if (!existsSync(ccPath)) { console.error('ram-audit: no firmware/build/compile_commands.json — build the firmware once'); process.exit(2); }
const cc = JSON.parse(readFileSync(ccPath, 'utf8'));
const fwd = (p) => p.replace(/\\/g, '/');
const hereFrom = (arg) => fwd(arg).replace(`${fwd(cfgRoot)}/firmware/components/`, `${fwd(root)}/firmware/components/`);
if (cfgRoot !== root) console.log('ram-audit: no firmware build in this worktree: flags and sdkconfig from the main checkout');
const sdkconfig = readFileSync(join(cfgRoot, 'firmware', 'build', 'config', 'sdkconfig.h'), 'utf8');
// Does the firmware leave this source out (its CONFIG_NUCLEO_STORE_* is on)? Then it ships as a store module.
function isModule(src) {
  const m = readFileSync(join(APPS, src), 'utf8').match(/^#if !(CONFIG_NUCLEO_STORE_\w+) \|\| defined\(NAP_MODULE\)/m);
  return !!m && new RegExp(`^#define ${m[1]} 1\\b`, 'm').test(sdkconfig);
}
const MODULE = ['-fPIC', '-fvisibility=hidden', '-fno-common', '-DNAP_MODULE=1', '-I', fwd(join(root, 'sdk', 'native', 'include'))];
const tool = (cmd) => cmd.match(/^(\S+?xtensa-esp32s3-elf-)(g\+\+|gcc)(\.exe)?/);
const which = process.argv[2] && process.argv[2] !== 'all' ? process.argv[2].split(',') : Object.keys(GAMES);
const tmp = join(tmpdir(), `ram-audit-${process.pid}`);
mkdirSync(tmp, { recursive: true });

// Split a compile command into argv (quotes as the CMake Ninja generator writes them on Windows).
function argv(cmd) {
  const out = []; let cur = '', q = false;
  for (let i = 0; i < cmd.length; i++) {
    const c = cmd[i];
    if (c === '\\' && cmd[i + 1] === '"') { cur += '"'; i++; continue; }
    if (c === '"') { q = !q; continue; }
    if (c === ' ' && !q) { if (cur) out.push(cur); cur = ''; continue; }
    cur += c;
  }
  if (cur) out.push(cur);
  return out;
}

const exec = promisify(execFile);
// Compile one source for the device and measure its object.
async function measure(id, s) {
  const e = cc.find((x) => fwd(x.file).endsWith(`/nucleo_app/${s}`));
  if (!e) { console.error(`ram-audit: ${s} not in compile_commands.json (re-run the firmware configure)`); process.exit(2); }
  const a = argv(e.command).map((x, i) => (i ? hereFrom(x) : x));
  const module = isModule(s);
  const obj = join(tmp, `${id}_${s}.obj`);
  a[a.indexOf('-o') + 1] = obj;
  a.splice(1, 0, '-fstack-usage');
  if (module) a.push(...MODULE);
  try { await exec(a[0], a.slice(1), { cwd: e.directory, maxBuffer: 16 << 20 }); }
  catch (err) { return { error: `${s} does not compile for the device:\n${String(err.stderr || err.message).split('\n').filter((l) => /error/i.test(l)).slice(0, 8).join('\n')}` }; }
  const m = tool(a[0]);
  const { stdout } = await exec(`${m[1]}size${m[3] || ''}`, ['-A', obj]);
  const r = { bss: 0, data: 0, text: 0, rodata: 0, frames: [], module };
  for (const line of stdout.split('\n')) {
    const [sec, sz] = line.trim().split(/\s+/); const n = +sz;
    if (!sec || !Number.isFinite(n)) continue;
    if (/^\.(s?bss)/.test(sec)) r.bss += n;
    else if (/^\.(rodata|data\.rel\.ro)/.test(sec)) r.rodata += n;
    else if (/^\.(s?data)/.test(sec)) r.data += n;
    else if (/^\.(text|literal)/.test(sec)) r.text += n;
  }
  const su = obj.replace(/\.obj$/, '.su');
  if (existsSync(su)) for (const l of readFileSync(su, 'utf8').split('\n')) {
    const p = l.split('\t'); if (p.length < 3) continue;
    r.frames.push({ fn: p[0].split(':').pop(), file: s, bytes: +p[1], kind: p[2] });
  }
  if (!r.text || !r.frames.length) return { error: `${s} compiled to nothing (${r.text} B of code, ${r.frames.length} functions): nothing was measured` };
  return r;
}

for (const id of which) if (!GAMES[id]) { console.error(`ram-audit: unknown game ${id}`); process.exit(2); }
const jobs = which.flatMap((id) => [GAMES[id].src, ...(GAMES[id].extra || [])].map((s) => ({ id, s })));
let next = 0;
await Promise.all(Array.from({ length: Math.max(2, Math.min(8, Math.floor(cpus().length * 2 / 3))) }, async () => {
  while (next < jobs.length) { const j = jobs[next++]; j.r = await measure(j.id, j.s); }
}));

let bad = 0;
const rows = [];
for (const id of which) {
  const parts = jobs.filter((j) => j.id === id).map((j) => j.r);
  const errors = parts.filter((p) => p.error);
  if (errors.length) { bad++; rows.push(`FAIL ${id.padEnd(9)} ${errors.map((p) => p.error).join('\n       ')}`); continue; }
  const sum = (k) => parts.reduce((t, p) => t + p[k], 0);
  const frames = parts.flatMap((p) => p.frames).sort((x, y) => y.bytes - x.bytes);
  const top = frames.slice(0, 3).map((f) => `${f.fn} ${f.bytes}${f.kind.includes('dynamic') ? '+dyn' : ''}`).join(', ');
  const stat = sum('bss') + sum('data'), big = frames.filter((f) => f.bytes > FRAME_MAX), module = parts[0].module;
  const fail = stat > STATIC_MAX || big.length;
  if (fail) bad++;
  rows.push(`${fail ? 'FAIL' : 'ok  '} ${id.padEnd(9)} ${module ? 'store   ' : 'firmware'} static ${String(stat).padStart(6)} B (bss ${sum('bss')}, data ${sum('data')})  flash ${String(sum('text') + sum('rodata')).padStart(7)} B  stack top: ${top}`);
  if (stat > STATIC_MAX) rows.push(`       ${id}: ${stat} B ${module ? 'allocated in one block while open' : 'resident even when closed'} (max ${STATIC_MAX}) — move working memory to APP_RAM`);
  for (const f of big) rows.push(`       ${id}: ${f.fn} (${f.file}) needs a ${f.bytes} B frame on the 8 KB main task (max ${FRAME_MAX})`);
}
rmSync(tmp, { recursive: true, force: true });
console.log(rows.join('\n'));
console.log(`ram-audit: ${which.length - bad}/${which.length} games within static ${STATIC_MAX} B and frame ${FRAME_MAX} B`);
process.exit(bad ? 1 : 0);
