#!/usr/bin/env node
// What the receives of a general actor create lives in that actor's own heap.
//
//   node tests/general_actor_heap_v1.mjs --compiler PATH [--sanitize 1] [--carriers 2,8]
//   --emit emit-hosted-nominal-object-v1    for a compiler that writes objects itself
import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtempSync, realpathSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
const root = resolve(import.meta.dirname, '..');
const programs = join(root, 'tests/fixtures/general-actor-heap-v1');
const compiler = resolve(option('compiler'));
const emit = option('emit');
const clang = option('cc', 'clang');
const sanitize = option('sanitize', '0');
const carriers = option('carriers', '2,8').split(',');
const run = promisify(execFile);
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-actor-heap-'));

const build = async (name) => {
  const source = join(programs, `${name}.atto`);
  const object = join(work, `${name}.o`);
  if (emit) {
    const { stdout } = await run(compiler, [emit, source], { encoding: 'buffer', maxBuffer: 1 << 26 });
    writeFileSync(object, stdout);
  } else {
    await run(compiler, ['--emit-nominal-llvm-v1', source, '-o', join(work, `${name}.ll`)]);
    await run(clang, ['-Wno-override-module', '-O1', '-c', join(work, `${name}.ll`), '-o', object]);
  }
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), object, join(work, name)],
    { env: { ...process.env, SANITIZE: sanitize } });
  return join(work, name, 'native-cli');
};
const lines = (text) => text.split('\n').filter(Boolean);
const count = (all, line) => all.filter((each) => each === line).length;

const checks = {
  // Many receives wait at once, each with its own class values, text and arrays.
  values({ stdout, stderr }) {
    assert.deepEqual(lines(stdout), ['done 300']);
    assert.equal(stderr, '');
  },
  // Receives with and without tables for arrays, next to each other.
  tables({ stdout, stderr }) {
    assert.deepEqual(lines(stdout).sort(), ['kept 200', 'made 101', 'plain 20100', 'point 7', 'split 4', 'taken 3 6']);
    assert.equal(stderr, '');
  },
  // State arrays outlive the heap of the actor that spawned theirs, and a full heap.
  arrays({ stdout, stderr }) {
    assert.deepEqual(lines(stdout).sort(), ['child 20000', 'kept 1001', 'kept 2004']);
    for (const actor of ['Parent', 'Keeper'])
      assert(lines(stderr).includes(`actor ${actor} restarted after a failure`), stderr);
  },
  // Too much for one actor ends that actor's turns and nobody else's.
  limit({ stdout, stderr }) {
    const printed = lines(stdout);
    for (const line of ['text 1', 'numbers 530000', 'objects 660001'])
      assert.equal(count(printed, line), 1, `${line} in\n${stdout}`);
    // What still fits after the restart depends on timing, but never all of it.
    assert(count(printed, 'text 3000') < 5 && count(printed, 'numbers 532999') < 9 && count(printed, 'objects 663000') < 9, stdout);
    for (const actor of ['Text', 'Numbers', 'Objects'])
      assert(lines(stderr).includes(`actor ${actor} restarted after a failure`), stderr);
  },
};
const mebibyte = 1 << 20;
const restarts = ({ stderr }) => count(lines(stderr), 'actor Large restarted after a failure');
const printed = ({ stdout }, line) => count(lines(stdout), line);
// What the operator allows: for one actor, and for all of them together.
const limited = [
  { options: [], check(ran) {
    assert.deepEqual([restarts(ran), printed(ran, 'large 16')], [0, 2], ran.stderr);
  } },
  // Past its own limit an actor fails, and its next message finds a new heap.
  { options: ['--actor-heap-bytes', String(mebibyte)], check(ran) {
    assert.deepEqual([restarts(ran), printed(ran, 'large 16')], [2, 0], ran.stderr);
  } },
  // Room for one. An actor that used all there was can still start again.
  { options: ['--actor-heaps-total-bytes', String(3 * mebibyte)], check(ran) {
    assert(restarts(ran) >= 1 && restarts(ran) + printed(ran, 'large 16') === 2, ran.stdout + ran.stderr);
  } },
];
// The least a launcher accepts is enough for an actor that stores little.
const smallest = ['--actor-heap-bytes', '131072'];
const refused = [
  [['--actor-heaps-total-bytes', '131072'], /failed to start|E_SPAWN_QUOTA: no memory for another actor heap/],
  [['--actor-heaps-total-bytes', '131071'], /--actor-heaps-total-bytes at least/],
  [['--actor-heap-bytes', '131071'], /--actor-heap-bytes takes 131072 to/],
  [['--actor-heap-bytes', String(mebibyte << 7)], /--actor-heap-bytes takes 131072 to/],
  [['--actor-heap-bytes', '1m'], /invalid --actor-heap-bytes/],
  [['--actor-heaps-total-bytes', '-1'], /invalid --actor-heaps-total-bytes/],
];
let passed = 0;
const operatorLimits = async () => {
  const program = await build('operator-limits');
  for (const n of carriers) {
    const small = await run(program, ['--carriers', n, ...smallest, '--'], { timeout: 120_000 });
    assert.deepEqual([printed(small, 'large 0'), printed(small, 'small 1')], [2, 1], small.stdout + small.stderr);
    ++passed;
    await Promise.all(limited.map(async ({ options, check }) => {
      const ran = await run(program, ['--carriers', n, ...options, '--'], { timeout: 120_000 });
      check(ran);
      assert.deepEqual([printed(ran, 'large 0'), printed(ran, 'small 1')], [2, 1], ran.stdout + ran.stderr);
      ++passed;
    }));
    await Promise.all(refused.map(async ([options, message]) => {
      await assert.rejects(run(program, ['--carriers', n, ...options, '--'], { timeout: 120_000 }),
        ({ code, stderr }) => code > 0 && message.test(stderr), options.join(' '));
      ++passed;
    }));
  }
};
// A receive that calls itself without end fails alone, also when its frames are
// large and the system gives threads a small stack. glibc takes that size from ulimit.
const largeFrames = async () => {
  const program = await build('large-frames');
  for (const n of carriers) {
    const { stdout, stderr } = await run('bash', ['-c', 'ulimit -S -s 512; exec "$0" "$@"', program, '--carriers', n, '--'], { timeout: 120_000 });
    assert.deepEqual(lines(stdout).sort(), ['1', '2', '70', '71'], stdout + stderr);
    assert(lines(stderr).includes('actor Worker restarted after a failure'), stderr);
    ++passed;
  }
};
try {
  await Promise.all([operatorLimits(), largeFrames(), ...Object.entries(checks).map(async ([name, check]) => {
    const program = await build(name);
    for (const n of carriers) {
      check(await run(program, ['--carriers', n, '--'], { timeout: 120_000 }));
      ++passed;
    }
  })]);
  console.log(`GENERAL_ACTOR_HEAP_V1_PASS runs=${passed} sanitize=${sanitize}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
