#!/usr/bin/env node
// Measures how long a live general actor keeps a message waiting while it gets new code.
//
//   node tests/general_actor_upgrade_pause_v1.mjs --compiler PATH [--emit MODE] [--rounds 300]
//
// The actor always has one message: the next is sent when the last one is answered. Meanwhile the operator publishes
// the other version, again and again. Each upgrade gives one sample: how long the first message took that the new code
// answered. The way there and the way back are counted apart, because the way back can restore the state that was kept
// (atto-spec chapter 27, section 3.5). All other messages are the ordinary ones. Times run from the sending of a message
// to the line that the actor prints, so they include two pipes and this program, and a pause much shorter than an ordinary
// message cannot be seen. This is a measurement and not a test: it only fails if an upgrade or a message does.
import assert from 'node:assert/strict';
import { readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { change, image, option, program, root, Running, work } from './general_actor_harness_v1.mjs';

const rounds = Number(option('rounds', '300'));
assert(rounds >= 10, '--rounds needs at least 10');
const read = (name) => readFileSync(join(root, 'tests/fixtures/general-actor-upgrade-v1', `${name}.atto`), 'utf8');
// The title makes the state large and is not printed. Every label message doubles it.
const store = change(read('store-v1'), ['set s.title <- text;', 'set s.title <- s.title + s.title;'],
  ['    val title = self.handle_state(critical-read |s| -> s.title);\n', ''], ['"v1 " + title + " "', '"v1 "']);
const sameState = change(store, ['"v1 "', '"v2 "']);
// The block copies the title and makes the other fields anew.
const otherState = change(read('store-v2'),
  ['    val label = self.handle_state(critical-read |s| -> s.label);\n', ''], ['"v2 " + label + " "', '"v2 "']);

const [binary, same, other] = await Promise.all([program('pause', store), image('same', sameState), image('other', otherState)]);
const cases = [
  ['new code, same state', same, 0],
  ['migration, 4 bytes of text', other, 0],
  ['migration, 1 MiB of text', other, 18],
  ['migration, 8 MiB of text', other, 21],
];
const at = (sorted, share) => sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * share))];
console.log(`${'microseconds'.padEnd(30)}${['ordinary median', 'ordinary p99', 'there median', 'there p99', 'there max', 'back median', 'back p99', 'back max'].map((title) => title.padStart(16)).join('')}`);
for (const [name, next, doublings] of cases) {
  const app = new Running(binary, '2');
  await app.line('ready');
  const answer = async (line) => {
    const before = app.lines.length;
    app.send(line);
    return app.until('no answer', () => app.lines.slice(before).find((text) => /^v[12] /.test(text)));
  };
  for (let i = 0; i < doublings; ++i) await answer('double');
  const id = await app.load(next), { id: actor } = await app.actor('Store');
  const ordinary = [], there = [], back = [];
  for (let round = 0; round < rounds + 20; ++round) {
    const version = round % 2 ? 'v1' : 'v2';
    const published = app.ask(`publish ${actor} ${round % 2 ? 1 : id} ${round + 1}`);
    for (let sent = 0; ; ++sent) {
      assert(sent < 100000, `${name}: the actor does not switch`);
      const began = process.hrtime.bigint();
      const line = await answer('show');
      const took = Number(process.hrtime.bigint() - began) / 1000;
      const switched = line.startsWith(version);
      if (round >= 20) (!switched ? ordinary : round % 2 ? back : there).push(took);
      if (switched) break;
    }
    assert.match((await published).at(-1), /^ok/);
  }
  await app.finish();
  for (const each of [ordinary, there, back]) each.sort((a, b) => a - b);
  const row = [at(ordinary, 0.5), at(ordinary, 0.99), ...[there, back].flatMap((each) => [at(each, 0.5), at(each, 0.99), each.at(-1)])];
  console.log(name.padEnd(30) + row.map((value) => value.toFixed(0).padStart(16)).join(''));
}
rmSync(work, { recursive: true });
