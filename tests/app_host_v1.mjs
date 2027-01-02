#!/usr/bin/env node
// Builds a guest as a library for an app (AttoAppHostV1.h), and runs a host program with it.
//   node tests/app_host_v1.mjs --compiler PATH [--cc PATH] [--sanitize 1|thread] [--carriers 1,4]
//   --android NDK also compiles and links it for 64-bit Android phones, into --out PATH
import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, readdirSync, realpathSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

const run = promisify(execFile);
const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
const root = resolve(import.meta.dirname, '..');
const clang = option('cc', 'clang'), cxx = clang.replace(/clang$/, 'clang++');
const sanitize = option('sanitize', '0');
const flags = sanitize === '0' ? ['-O2'] : ['-O1', '-g', sanitize === 'thread' ? '-fsanitize=thread' : '-fsanitize=address,undefined'];
// An empty path, as from a variable that is not set, must not skip the Android build.
const ndk = option('android');
if (process.argv.includes('--android'))
  assert.ok(ndk && existsSync(join(ndk, 'toolchains/llvm/prebuilt')), `--android needs the path of an Android NDK, not "${ndk ?? ''}"`);
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-app-host-'));
const at = (name) => join(work, name);
try {
  const guest = async (name, to) => {
    mkdirSync(to, { recursive: true });
    await run(resolve(option('compiler')), ['--emit-nominal-llvm-v1', join(root, `tests/fixtures/app-host-v1/${name}.atto`), '-o', join(to, 'guest.ll')]);
    await run(clang, ['-Wno-override-module', '-O2', '-fPIC', '-c', join(to, 'guest.ll'), '-o', join(to, 'guest.o')]);
  };
  await Promise.all([guest('screens', work), guest('files', at('files'))]);
  const build = (settings, to = work) => run('bash', [join(root, 'scripts/build-native-source-cli.sh'), join(to, 'guest.o'), to],
    { env: { ...process.env, CLANG: clang, CXX: cxx, SANITIZE: sanitize, ATTO_APP_HOST: '1', ...settings } });
  for (const setting of ['ATTO_SAVED_ACTOR_HOST', 'ATTO_ACTOR_UPGRADE', 'ATTO_SCHEDULE_CONTROL'])
    await assert.rejects(build({ [setting]: setting === 'ATTO_SAVED_ACTOR_HOST' ? at('guest.o') : '1' }), /ATTO_APP_HOST does not go with/);
  await Promise.all([build({}), build({}, at('files')), run(clang, [...flags, '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-I', join(root, 'src/main/cpp'),
    '-c', join(root, 'tests/app_host_v1_test.c'), '-o', at('host.o')])]);
  await Promise.all([work, at('files')].map((to) => run(cxx, [...flags, '-pthread', at('host.o'), join(to, 'libatto-app.a'), '-o', join(to, 'host')])));
  if (ndk) {
    const prebuilt = join(resolve(ndk), 'toolchains/llvm/prebuilt');
    const tools = join(prebuilt, readdirSync(prebuilt)[0], 'bin');
    const phone = join(tools, 'aarch64-linux-android24-clang'), out = resolve(option('out', at('android')));
    mkdirSync(out, { recursive: true });
    const to = (name) => join(out, name);
    await run(phone, ['-Wno-override-module', '-O2', '-fPIC', '-c', at('guest.ll'), '-o', to('guest.o')]);
    await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), to('guest.o'), out],
      { env: { ...process.env, CLANG: phone, CXX: `${phone}++`, AR: join(tools, 'llvm-ar'), SANITIZE: '0', ATTO_APP_HOST: '1' } });
    await run(phone, ['-O2', '-fPIC', '-D_GNU_SOURCE', '-I', join(root, 'src/main/cpp'), '-c', join(root, 'tests/app_host_v1_test.c'), '-o', to('host.o')]);
    await run(`${phone}++`, ['-static-libstdc++', to('host.o'), to('libatto-app.a'), '-o', to('host')]);
    // An Android app is a shared library.
    await run(`${phone}++`, ['-static-libstdc++', '-shared', '-Wl,--no-undefined', to('host.o'), to('libatto-app.a'), '-o', to('libhost.so')]);
    process.stdout.write('android: linked\n');
  }
  await Promise.all(option('carriers', '1,4').split(',').map(async (carriers) => {
    const files = await run(at('files/host'), [carriers, 'files'], { timeout: 60000 });
    assert.match(files.stdout, /^PASS app files: \d+ checks$/m);
    process.stdout.write(`carriers=${carriers} ${files.stdout}`);
    const { stdout } = await run(at('host'), [carriers], { timeout: 300000 });
    assert.match(stdout, /^PASS app host: \d+ checks$/m);
    process.stdout.write(`carriers=${carriers} ${stdout}`);
  }));
} finally {
  rmSync(work, { recursive: true, force: true });
}
