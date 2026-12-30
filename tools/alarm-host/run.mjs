#!/usr/bin/env node
// Build + run the host harness for the native Allarme app.
//   node tools/alarm-host/run.mjs        (npm run alarm:test)
//
// It compiles a byte-identical COPY of firmware/components/nucleo_app/app_alarm.cpp against the
// stubs in ./stubs (the copy exists only so those stubs win the "" include search over the real
// firmware headers next to the source) and drives it on a simulated clock. No device involved.
import { execFileSync } from 'node:child_process';
import { mkdirSync, rmSync, copyFileSync, readFileSync, existsSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const FW = join(here, '..', '..', 'firmware', 'components');
const app = join(FW, 'nucleo_app', 'app_alarm.cpp');
const build = join(here, 'build');
const sandbox = join(here, 'sdroot');

const GPP = [
  'C:/msys64/mingw64/bin/g++.exe',
  'C:/msys64/ucrt64/bin/g++.exe',
  'g++',
].find((p) => p === 'g++' || existsSync(p));

rmSync(build, { recursive: true, force: true });
rmSync(sandbox, { recursive: true, force: true });
mkdirSync(build, { recursive: true });

const copy = join(build, 'app_under_test.cpp');
copyFileSync(app, copy);
if (Buffer.compare(readFileSync(app), readFileSync(copy)) !== 0) {
  console.error('the copy under test differs from the firmware source');
  process.exit(1);
}

// The two-screen kit's header is the real one too; it is copied beside the app so its own "app_ui.h" is the stub.
copyFileSync(join(FW, 'nucleo_app', 'app_large.h'), join(build, 'app_large.h'));

// The stubs come first; the key codes and the touch API are the firmware's own headers (plain C, no hardware).
const common = ['-std=gnu++17', '-O0', '-I', 'stubs', '-I', '.', '-I', 'build',
  '-I', join(FW, 'nucleo_kbd', 'include'), '-I', join(FW, 'nucleo_ui', 'include'),
  '-I', join(FW, 'nucleo_board', 'include')];
const run = (args) =>
  execFileSync(GPP, args, {
    cwd: here,
    stdio: 'inherit',
    env: { ...process.env, PATH: `C:/msys64/mingw64/bin;${process.env.PATH}` },
  });

run([...common, '-include', 'stubs/hostsd.h', '-c', 'build/app_under_test.cpp', '-o', 'build/app_alarm.o']);
run([...common, '-c', 'host_stubs.cpp', '-o', 'build/host_stubs.o']);
run([...common, '-c', 'test_alarm.cpp', '-o', 'build/test_alarm.o']);
run(['build/app_alarm.o', 'build/host_stubs.o', 'build/test_alarm.o', '-o', 'build/alarm_test.exe']);

try {
  execFileSync(join(build, 'alarm_test.exe'), ['sdroot'], { cwd: here, stdio: 'inherit' });
} catch {
  process.exit(1);
}
