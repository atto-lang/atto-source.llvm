#!/usr/bin/env node
// Loops that make far more text and objects than one call may hold at a time.
//
//   node tests/loop_rounds_v1.mjs --compiler PATH [--emit MODE] [--sanitize 1]
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { program, root, run, sanitize } from './general_actor_harness_v1.mjs';

const expected = {
  frees: ['sent 150000', 'total 150000', 'find f150000 after f149999', 'swapped ba',
    'work r200000.2 r3 r0.2,r50000.2,r100000.2,r150000.2,r200000.2,'],
  keeps: ['kept7 item0 item500 item999', 'zyx'],
  doubles: ['mean 37499.75 last 74999.5 x 149999.0', 'letters 1177780'],
  control: ['thrown 100000 h99999', 'climbed 210000', 'caught 75000 last even 149998'],
  codepoints: ['calls 1340000 rounds 1440000', 'field 65 local 66 later 201'],
  fields: ['freed true kept true n150'],
  objects: ['main 70000 70000 w70000 70000 w69999!', 'plain 70000 w70000 70000 w69999! w1 1 w0!'],
  arrays: ['main 51040 51040 t17000 34001 2.5 3 8', 'sizes 40000', 'caught 400', 'sometimes 3 36999',
    'nested 36037 36000'],
};
let passed = 0;
await Promise.all(Object.entries(expected).map(async ([name, lines]) => {
  const source = readFileSync(join(root, `tests/fixtures/loop-rounds-v1/${name}.atto`), 'utf8');
  const binary = await program(name, source);
  for (const carriers of ['1', '4']) {
    const { stdout, stderr } = await run(binary, ['--carriers', carriers, '--'], { timeout: 120_000 });
    assert.deepEqual([stdout.trimEnd().split('\n'), stderr], [lines, ''], name);
    ++passed;
  }
}));
console.log(`LOOP_ROUNDS_V1_PASS runs=${passed} sanitize=${sanitize}`);
