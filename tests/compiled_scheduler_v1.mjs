#!/usr/bin/env node
// LLVM and Cranelift both link the production native source-root launcher.
import assert from 'node:assert/strict';
import { readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { compile, forProgram, root, run, sanitize, work } from './general_actor_harness_v1.mjs';

const build = async (name, fixture) => {
  const source = readFileSync(join(root, 'tests/fixtures', fixture), 'utf8');
  const object = await compile(name, source, forProgram);
  const output = join(work, name);
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), object, output], {
    env: { ...process.env, SANITIZE: sanitize, ATTO_RUNTIME_OBJECTS: process.env.ATTO_RUNTIME_OBJECTS ?? join(work, 'runtime') },
  });
  return join(output, 'native-cli');
};

// execFile treats a guest's nonzero integer result as a launch failure.
const invoke = async (program, args, status = 0) => {
  try {
    const result = await run(program, args, { timeout: 60_000 });
    assert.equal(status, 0, args.join(' '));
    return result;
  } catch (failure) {
    if (failure.signal || failure.code !== status) throw failure;
    return failure;
  }
};

let passed = 0;
try {
  const actors = await build('actors', 'compiled-scheduler-v1/post-main.atto');
  const channels = await build('channels', 'tasks-v1/pass/channels.atto');
  for (const [name, mode] of [['auto', 0], ['round-robin', 2], ['work-stealing', 3]]) {
    for (const limit of [1, 4]) {
      const args = ['--scheduler-mode=' + name, '--report-scheduler',
        ...(limit === 1 ? ['--single-threaded'] : ['--carriers', '4']), '--'];
      for (const [program, status, output] of [
        [actors, 0, '17\n25\n'],
        [channels, 42, '5050\nwithdrawn\n8\n9\n'],
      ]) {
        const { stdout, stderr } = await invoke(program, args, status);
        assert.equal(stdout, output);
        assert.deepEqual(JSON.parse(stderr), {
          schema: 'atto.compiled.scheduler.v1', mode, root_limit: limit, single_threaded: limit === 1,
        });
        ++passed;
      }
    }
  }
  for (const alias of ['--mode=single-threaded', '--max-threads-per-space=1']) {
    const { stdout, stderr } = await invoke(actors, [alias, '--scheduler=2', '--report-scheduler', '--']);
    assert.equal(stdout, '17\n25\n');
    assert.deepEqual(JSON.parse(stderr), {
      schema: 'atto.compiled.scheduler.v1', mode: 2, root_limit: 1, single_threaded: true,
    });
    ++passed;
  }
  for (const invalid of [
    ['--scheduler-mode=auto', '--scheduler=0'], ['--scheduler-mode=1'], ['--scheduler-mode='],
    ['--report-scheduler', '--report-scheduler'], ['--carriers', '01'], ['--carriers', '1', '--carriers', '4'],
    ['--single-threaded', '--carriers', '4'], ['--carriers', '2', '--single-threaded'],
    ['--threads', '1', '--mode=single-threaded'], ['--max-threads-per-space=01'], ['--mode=single-threaded,'],
  ]) {
    const { stdout, stderr } = await invoke(actors, [...invalid, '--'], 1);
    assert.equal(stdout, '');
    assert.match(stderr, /^Atto native source launcher: /);
    ++passed;
  }
  const guestArgs = await invoke(actors, ['--', '--scheduler-mode=invalid', '--report-scheduler']);
  assert.deepEqual([guestArgs.stdout, guestArgs.stderr], ['17\n25\n', '']);
  console.log(`COMPILED_SCHEDULER_V1_PASS runs=${passed + 1} sanitize=${sanitize}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
