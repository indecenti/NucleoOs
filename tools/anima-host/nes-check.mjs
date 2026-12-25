// nes-check — host gate for the NATIVE NES emulator (npm run nes:test).
//
// Compiles firmware/components/nucleo_emu/nucleo_nes.c ITSELF (agnes, patched, and our APU) and runs it twice:
// on cartridges made by the test (tools/emu-host/nes_made_test.c: the mappers' banks, the battery save, odd headers;
// no ROM needed), then on the .nes files in tools/sd-sim/data/ROMs/nes, if any, against the model of the device's heap
// (tools/emu-host/nes_test.c: picture, sound, page cache, leaks, save states).
import { spawnSync } from 'node:child_process';
import { existsSync, mkdirSync, readdirSync } from 'node:fs';
import { join } from 'node:path';

const ROOT = process.cwd();
const OUT = join(ROOT, 'build', 'nes-host');
const MINGW = 'C:/msys64/mingw64/bin';
const GCC = existsSync(join(MINGW, 'gcc.exe')) ? join(MINGW, 'gcc.exe') : 'gcc';
const env = { ...process.env, PATH: `${MINGW};${process.env.PATH || ''}` };
const EMU = join(ROOT, 'tools', 'emu-host');
const FW = join(ROOT, 'firmware', 'components', 'nucleo_emu');
mkdirSync(OUT, { recursive: true });

const flags = ['-std=gnu11', '-O2', '-Wall', '-D_POSIX_THREAD_SAFE_FUNCTIONS', '-DNUCLEO_HOST_HEAP_MODEL',
  '-I' + join(ROOT, 'tools', 'anima-host', 'shim'), '-I' + join(FW, 'include'),
  '-I' + join(ROOT, 'firmware', 'components', 'nucleo_audio', 'include')];
const cc = (args) => {
  const r = spawnSync(GCC, [...flags, ...args], { env, encoding: 'utf8' });
  if (r.status !== 0) { console.error('nes-check: compile FAILED\n' + (r.stderr || r.stdout)); process.exit(1); }
};
const core = join(OUT, 'nes.o');
cc(['-include', join(EMU, 'heap_model.h'), '-c', join(FW, 'nucleo_nes.c'), '-o', core]);
const run = (exe, args, more = {}) => {
  const r = spawnSync(exe, args, { cwd: ROOT, env: { ...env, ...more }, encoding: 'utf8', maxBuffer: 16 << 20 });
  process.stdout.write((r.stdout || '').split('\n').filter((l) => !/^[IW] \(\w+\)/.test(l)).join('\n'));
  if (r.status !== 0) console.error((r.stderr || '').split('\n').filter((l) => !/^[IW] \(\w+\)/.test(l)).join('\n') || `exit ${r.status}`);
  return r.status === 0;
};
const timer = join(ROOT, 'tools', 'anima-host', 'esp_timer_host.c');

const made = join(OUT, 'nes_made.exe');
cc([join(EMU, 'nes_made_test.c'), core, timer, '-o', made]);
let ok = run(made, [join(OUT, 'made')]);

const lib = join(ROOT, 'tools', 'sd-sim', 'data', 'ROMs', 'nes');
const roms = existsSync(lib) ? readdirSync(lib).filter((f) => /\.nes$/i.test(f)).map((f) => `tools/sd-sim/data/ROMs/nes/${f}`) : [];   // the core splits its paths at '/', as on the card
if (roms.length) {
  const exe = join(OUT, 'nes_test.exe');
  cc([join(EMU, 'nes_test.c'), core, timer, '-o', exe]);
  // The device's Solo-boot heap after the canvas and the shelf are released (same profile as gb-check).
  ok = run(exe, [OUT, ...roms.slice(0, 8)], { NUCLEO_HOST_HEAP_BLOCKS: '32768,20480,12288,8192,6144,4096,3072,2048,1024,6628,6336' }) && ok;
} else console.log('nes-check: no .nes ROMs in tools/sd-sim/data/ROMs/nes, the cartridge half skipped');

console.log(ok ? '\nnes-check: all green' : '\nnes-check: FAILED');
process.exit(ok ? 0 : 1);
