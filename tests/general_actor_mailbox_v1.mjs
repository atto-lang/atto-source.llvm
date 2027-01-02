#!/usr/bin/env node
// The mailbox of a general actor counts messages and, with a limit, their bytes.
//
//   node tests/general_actor_mailbox_v1.mjs --compiler PATH [--emit MODE] [--sanitize 1]
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { program, root, run, sanitize } from './general_actor_harness_v1.mjs';

const source = readFileSync(join(root, 'tests/fixtures/general-actor-mailbox-v1/bytes.atto'), 'utf8');
const binary = await program('mailbox', source);
const limited = ['texts 4 then empty 8', 'texts 4 then empty 8', 'room again', 'jobs 4',
  'FULL: a message of 4097 bytes never fits in the mailbox of actor Texts, which takes 4096', 'largest'];
const open = ['texts 20 then empty 20', 'texts 20 then empty 20', 'room again', 'jobs 20', 'took too much', 'largest'];
let passed = 0;
for (const carriers of ['1', '2', '8'])
  for (const [options, lines] of [[['--actor-mailbox-bytes', '4096'], limited], [[], open]]) {
    const { stdout, stderr } = await run(binary, ['--carriers', carriers, ...options, '--'], { timeout: 60_000 });
    assert.deepEqual([stdout.trimEnd().split('\n'), stderr], [lines, 'actor Filler restarted after a failure\n'], options.join(' '));
    ++passed;
  }
for (const value of ['0', '-1', '4k']) {
  await assert.rejects(run(binary, ['--actor-mailbox-bytes', value, '--']), /invalid --actor-mailbox-bytes/);
  ++passed;
}
console.log(`GENERAL_ACTOR_MAILBOX_V1_PASS runs=${passed} sanitize=${sanitize}`);
