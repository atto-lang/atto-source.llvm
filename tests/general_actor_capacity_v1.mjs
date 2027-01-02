#!/usr/bin/env node
// What one general actor costs, and how many a program can have, at once and
// one after the other.
//
//   node tests/general_actor_capacity_v1.mjs --compiler PATH [--emit MODE] [--sanitize 1]
import assert from 'node:assert/strict';
import { readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { change, program, root, run, sanitize, work } from './general_actor_harness_v1.mjs';

const source = (name, ...pairs) =>
  change(readFileSync(join(root, `tests/fixtures/general-actor-capacity-v1/${name}.atto`), 'utf8'), ...pairs);
const execute = (binary, carriers, ...options) => run(binary, ['--carriers', carriers, ...options, '--'], { timeout: 120_000 });
const lines = (text) => text.split('\n').filter(Boolean);
const mebibyte = 1 << 20;
let passed = 0;

// A receive finds room for every array that it makes, or that it is given.
async function tables(binary) {
  for (const carriers of ['1', '2', '8']) {
    const { stdout, stderr } = await execute(binary, carriers);
    assert.deepEqual([lines(stdout).sort(), stderr], [['deep 200', 'few 101', 'heard 3', 'keeper 102', 'keeper 204',
      'loop 300', 'many 142', 'plain 56', 'plain 58'], '']);
    ++passed;
  }
}
// One that makes none needs no room for arrays: 1,000 heaps of 64 KiB fit.
async function idle(binary) {
  const { stdout, stderr } = await execute(binary, '2', '--actor-heaps-total-bytes', String(80 * mebibyte));
  assert.deepEqual([stdout, stderr], ['spawned 1000\n', '']);
  ++passed;
}
// The place of an ended actor is free again. Its id never names another one.
async function spawns(count, ...carriers) {
  const binary = await program(`spawns-${count}`, source('spawns', ['COUNT', String(count)]));
  for (const each of carriers) {
    const { stdout, stderr } = await execute(binary, each);
    assert.deepEqual(lines(stdout).sort(), [`refused ${count}`, 'sum 41']);
    assert.deepEqual(lines(stderr), Array(Math.ceil(count / 500)).fill('actor Cell restarted after a failure'));
    ++passed;
  }
}
async function full(binary) {
  await assert.rejects(execute(binary, '2'), ({ code, stdout, stderr }) =>
    code === 1 && stdout === '' && /E_SPAWN_QUOTA: native actor limit/.test(stderr));
  ++passed;
}
try {
  await tables(await program('tables', source('tables'))); // compiles the shared runtime objects
  await Promise.all([
    program('idle', source('idle')).then(idle),
    program('full', source('full')).then(full),
    spawns(3000, '1', '2', '8'),
    // More rounds than a region has places for text and objects.
    ...(sanitize === '0' ? [spawns(70000, '2')] : []),
  ]);
  console.log(`GENERAL_ACTOR_CAPACITY_V1_PASS runs=${passed} sanitize=${sanitize}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
