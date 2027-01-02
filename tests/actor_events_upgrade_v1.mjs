#!/usr/bin/env node
// Actor events of a program that gets new code while it runs: each event has the
// image that did it, and each image its own list of statements.
//
//   node tests/actor_events_upgrade_v1.mjs --compiler PATH [--sanitize 1]
//   --debug-compiler PATH   also with the version comparison, by atto-source.cranelift
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';
import { change, image, option, program, root, run, Running, sanitize, work } from './general_actor_harness_v1.mjs';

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
  // A hidden copy that only compares a new version on live messages records nothing,
  // also when it goes on from a failure.
  const debug = option('debug-compiler');
  const hidden = async () => {
    const running = readFileSync(join(root, 'tests/fixtures/general-actor-compare-v1/bank-v1.atto'), 'utf8');
    const says = '    log.send(title + " " + to_string(total));';
    const copy = change(running.slice(0, running.indexOf('pub susp fnc main')), ['await process.sleep_async(ms);', ''],
      [says, `    try { throw! new Error("caught"); } catch (e) { }\n${says}`]);
    const source = join(work, 'copy.atto'), object = join(work, 'copy.o'), path = join(work, 'copy.image');
    writeFileSync(source, `${copy}pub fnc main(): int { val log = spawn Log(); val bank = spawn Bank(log); return 0; }\n`);
    const made = await run(resolve(debug), ['emit-debug-nominal-object-v1', source, 'copy.atto', join(work, 'copy.json')], { encoding: 'buffer' });
    writeFileSync(object, made.stdout);
    await run('bash', [join(root, 'scripts/build-actor-image.sh'), object, path]);
    return [await program('bank', running), { path, sha256: digest(path) }];
  };
  const [bank, copy] = debug ? await hidden() : [];
  for (const lanes of debug ? ['1', '4'] : []) {
    const file = join(work, `compared-${lanes}.tsv`);
    const app = new Running(bank, lanes, ['--actor-events', file]);
    await app.line('ready');
    await app.done(`compare ${await app.load(copy)} 100 1 Bank`, 'ok');
    app.send('add'); app.send('add'); await app.line('none 2');
    while (!(await app.ask('comparisons')).some((line) => line.includes(' compared=2 '))) await new Promise((next) => setTimeout(next, 5));
    await app.finish();
    const rows = readFileSync(file, 'utf8').slice(0, -1).split('\n').map((line) => line.split('\t')), events = rows.filter(([kind]) => kind === 'event');
    assert(events.every(([, sequence, , , by, kind], at) => Number(sequence) === at && by === '1' && kind !== 'catch'));
    assert.deepEqual(rows.at(-1), ['end', String(events.length)]);
  }
  console.log(`ATTO_ACTOR_EVENTS_UPGRADE_PASS carriers=1,4 compared=${debug ? 1 : 0} sanitized=${sanitize}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
