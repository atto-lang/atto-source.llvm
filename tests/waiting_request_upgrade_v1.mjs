#!/usr/bin/env node
// Upgrades an actor whose receive can wait before it answers a request. Every
// caller gets one outcome, whichever version handles its request.
//
//   node tests/waiting_request_upgrade_v1.mjs --compiler PATH [--emit MODE] [--sanitize 1]
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { change, image, program, root, Running, sanitize } from './general_actor_harness_v1.mjs';

const source = readFileSync(join(root, 'tests/fixtures/waiting-request-upgrade-v1/teller.atto'), 'utf8');
const answer = 'mail.respond_with(total).unwrap();';
const waits = 'if n == 9 do await process.sleep_async(600); fi';
const quick = change(source, [waits, '']);
const sources = {
  next: change(source, [answer, 'mail.respond_with(total + 1000).unwrap();']),
  // Another type of answer. Its callers would read it as an int.
  renamed: change(source, ['UnaryRequest<int>', 'UnaryRequest<bool>'], ['sends int', 'sends bool'], [answer, 'mail.respond_with(total > 1).unwrap();'],
    ['to_string(total)', '(total ? "yes" : "no")']),
  same: quick,
  other: change(quick, [answer, 'mail.respond_with(total == 4 ? 5 : total).unwrap();']),
  silent: change(quick, [answer, `if total != 4 do ${answer} fi`]),
  waiting: source,
};
const binary = await program('teller', source);
const images = Object.fromEntries(await Promise.all(Object.entries(sources).map(async ([name, text]) => [name, await image(name, text)])));
const say = async (app, line, answer) => { app.send(line); await app.line(answer); };
const comparison = async (app) => (await app.ask('comparisons')).find((line) => line.startsWith('comparison '));
async function compared(app, expected) {
  for (const limit = Date.now() + 30000; ;) {
    const line = await comparison(app);
    if (expected.every((each) => line?.includes(` ${each}`))) return;
    assert(Date.now() < limit, `${line}, expected ${expected}`);
  }
}
const scenarios = {
  // The receive that waits answers with the old code. The two requests behind
  // it were sent before the upgrade and are answered by the new code.
  async 'while a request waits'(app) {
    await say(app, '1', '1 gives 1');
    const id = await app.load(images.next), { id: teller } = await app.actor('Teller');
    app.send('9'); app.send('2'); app.send('1');
    await app.done(`publish ${teller} ${id} 1`, 'ok generation=2');
    await app.adopted('Teller', 2);
    await app.line('9 gives 10');
    await app.until('two more answers', () => app.lines.length >= 5);
    assert.deepEqual(app.lines.slice(-2).map((line) => Number(line.split(' ')[2])).sort(), [1012, 1013].sort());
    await app.done(`rollback ${teller} 2`, 'ok generation=3');
    await app.adopted('Teller', 3);
    await say(app, '2', '2 gives 15');
    for (const limit = Date.now() + 10_000; ;) {
      const [told] = await app.ask(`unload ${id}`);
      if (told === 'ok') break;
      assert(told === 'error 4 BUSY' && Date.now() < limit, told);
    }
    await say(app, '1', '1 gives 16');
  },
  async 'a failure after an upgrade'(app) {
    const id = await app.load(images.next), { id: teller } = await app.actor('Teller');
    await app.done(`publish ${teller} ${id} 1`, 'ok generation=2');
    await app.adopted('Teller', 2);
    await say(app, '13', '13 has no answer');
    await say(app, '2', '2 gives 1002');
  },
  async 'another type of answer'(app) {
    const [loaded] = await app.ask(`load ${images.renamed.path} ${images.renamed.sha256}`);
    const { id: teller } = await app.actor('Teller');
    const [told] = loaded.startsWith('ok') ? await app.ask(`publish ${teller} ${loaded.match(/\d+/)[0]} 1`) : [loaded];
    assert.match(told, /^error /);
    await say(app, '1', '1 gives 1');
  },
  async 'compared by what it answers'(app) {
    const compare = async (name) => app.done(`compare ${await app.load(images[name])} 100 1 Teller`, 'ok');
    await compare('same');
    await say(app, '1', '1 gives 1');
    await say(app, '2', '2 gives 3');
    await compared(app, ['compared=2', 'same=2', 'messages=0']);
    await compare('other');
    await say(app, '1', '1 gives 4');
    await say(app, '1', '1 gives 5');
    await compared(app, ['compared=2', 'same=1', 'messages=1']);
    const id = await app.load(images.waiting);
    assert.match((await app.ask(`compare ${id} 100 1 Teller`)).at(-1), /^error /);
  },
  async 'compared with one that does not answer'(app) {
    await app.done(`compare ${await app.load(images.silent)} 100 1 Teller`, 'ok');
    await say(app, '2', '2 gives 2');
    await say(app, '2', '2 gives 4');
    await compared(app, ['compared=2', 'same=1', 'messages=1']);
  },
};
let passed = 0;
for (const [name, scenario] of Object.entries(scenarios))
  for (const carriers of ['1', '4']) {
    const app = new Running(binary, carriers);
    await app.line('ready');
    try { await scenario(app); await app.finish(); } catch (error) {
      console.error(`${name}, ${carriers} carriers\n${app.lines.join('\n')}\n${app.errors}`);
      throw error;
    }
    ++passed;
  }
console.log(`WAITING_REQUEST_UPGRADE_V1_PASS runs=${passed} sanitize=${sanitize}`);
