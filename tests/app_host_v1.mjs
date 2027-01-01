#!/usr/bin/env node
// Builds a guest as a library for an app (AttoAppHostV1.h), and runs a host program with it.
//   node tests/app_host_v1.mjs --compiler PATH [--cc PATH] [--sanitize 1|thread] [--carriers 1,4]
import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtempSync, realpathSync, rmSync } from 'node:fs';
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
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-app-host-'));
const at = (name) => join(work, name);
try {
  await run(resolve(option('compiler')), ['--emit-nominal-llvm-v1', join(root, 'tests/fixtures/app-host-v1/screens.atto'), '-o', at('guest.ll')]);
  await run(clang, ['-Wno-override-module', '-O2', '-fPIC', '-c', at('guest.ll'), '-o', at('guest.o')]);
  const build = (settings) => run('bash', [join(root, 'scripts/build-native-source-cli.sh'), at('guest.o'), work],
    { env: { ...process.env, CLANG: clang, CXX: cxx, SANITIZE: sanitize, ATTO_APP_HOST: '1', ...settings } });
  for (const setting of ['ATTO_SAVED_ACTOR_HOST', 'ATTO_ACTOR_UPGRADE', 'ATTO_SCHEDULE_CONTROL'])
    await assert.rejects(build({ [setting]: setting === 'ATTO_SAVED_ACTOR_HOST' ? at('guest.o') : '1' }), /ATTO_APP_HOST does not go with/);
  await Promise.all([build({}), run(clang, [...flags, '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-I', join(root, 'src/main/cpp'),
    '-c', join(root, 'tests/app_host_v1_test.c'), '-o', at('host.o')])]);
  await run(cxx, [...flags, '-pthread', at('host.o'), at('libatto-app.a'), '-lsqlite3', '-o', at('host')]);
  await Promise.all(option('carriers', '1,4').split(',').map(async (carriers) => {
    const { stdout } = await run(at('host'), [carriers], { timeout: 300000 });
    assert.match(stdout, /^PASS app host: \d+ checks$/m);
    process.stdout.write(`carriers=${carriers} ${stdout}`);
  }));
} finally {
  rmSync(work, { recursive: true, force: true });
}
