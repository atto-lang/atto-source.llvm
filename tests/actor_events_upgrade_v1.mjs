#!/usr/bin/env node
// Actor events of a program that gets new code while it runs: each event has the
// image that did it, and each image its own list of statements.
//
//   node tests/actor_events_upgrade_v1.mjs --compiler PATH [--sanitize 1]
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { image, program, root, Running, sanitize, work } from './general_actor_harness_v1.mjs';

process.env.ATTO_ACTOR_EVENTS = '1';
const digest = (file) => createHash('sha256').update(readFileSync(file)).digest('hex');
const source = (name) => readFileSync(join(root, `tests/fixtures/general-actor-upgrade-v1/${name}.atto`), 'utf8');
// Statement 0, 1, ... for each send in the LLVM IR, in a list named by `byte`.
const named = (byte) => (ir) => {
  let row = 0;
  const text = ir.replace(/^.* call i32 @ores_source_mail_send\(/gm, (line) => `  call void @atto_source_mail_site_v1(ptr @test_sites, i64 ${row++})\n${line}`);
  assert(row);
  return `${text}\n@test_sites = private constant [32 x i8] c"${`\\${byte}`.repeat(32)}"\ndeclare void @atto_source_mail_site_v1(ptr, i64)\n`;
};

try {
  const [binary, v2] = await Promise.all([program('v1', source('v1'), named('A1')), image('v2', source('v2'), named('B2'))]);
  for (const lanes of ['1', '4']) {
    const file = join(work, `events-${lanes}.tsv`);
    const app = new Running(binary, lanes, ['--actor-events', file]);
    await app.line('ready');
    const id = await app.load(v2), { id: counter } = await app.actor('Counter');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    app.send('add');
    await app.adopted('Counter', 2);
    await app.line('log1 v1 none 0'); await app.line('log1 v2 none 10');
    await app.done(`rollback ${counter} 2`, 'ok generation=3');
    await app.adopted('Counter', 3);
    while (await app.leases(id)) await new Promise((next) => setTimeout(next, 5));
    await app.done(`unload ${id}`, 'ok');
    await app.finish();

    const rows = readFileSync(file, 'utf8').split('\n').map((line) => line.split('\t'));
    // Each image has its own file and list, also one that was unloaded.
    assert.deepEqual(rows.filter(([kind]) => kind === 'image'), [['image', String(id), digest(v2.path), 'b2'.repeat(32)], ['image', '1', digest(binary), 'a1'.repeat(32)]]);
    const events = rows.filter(([kind, , actor]) => kind === 'event' && actor === counter).map(([, , , , by, kind, , , site]) => [Number(by), kind, site !== '-']);
    assert.deepEqual(events, [
      [1, 'receive', false], [1, 'suspend', false], [1, 'resume', false], [1, 'send', true], // ends on its own code
      [id, 'receive', false], [id, 'send', true],
      [1, 'stop', false],
    ]);
  }
  console.log(`ATTO_ACTOR_EVENTS_UPGRADE_PASS carriers=1,4 sanitized=${sanitize}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
