#!/usr/bin/env node
// Upgrades one live general actor in a running compiled program.
//
//   node tests/general_actor_upgrade_v1.mjs --compiler PATH [--sanitize 1] [--carriers 2,8] [--rounds 2]
//   --emit emit-hosted-nominal-object-v1    for a compiler that writes objects itself
//   --only TEXT                             only the scenarios with TEXT in their name
//   --image-compiler PATH, --image-emit     build the images with another compiler
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { change, image, option, program, root, Running, sanitize, work } from './general_actor_harness_v1.mjs';

const programs = join(root, 'tests/fixtures/general-actor-upgrade-v1');
const v1 = readFileSync(join(programs, 'v1.atto'), 'utf8');
const v2 = readFileSync(join(programs, 'v2.atto'), 'utf8');
const fleet = readFileSync(join(programs, 'fleet.atto'), 'utf8');
const shelf = readFileSync(join(programs, 'shelf.atto'), 'utf8');
const storeV1 = readFileSync(join(programs, 'store-v1.atto'), 'utf8');
const storeV2 = readFileSync(join(programs, 'store-v2.atto'), 'utf8');

// deploy_route in atto-common-source, checked against its shared vectors.
const bucket = (salt, key) => {
  const word = (value) => BigInt.asUintN(64, value);
  let z = word((key ^ salt) + 0x9e3779b97f4a7c15n);
  z = word((z ^ (z >> 30n)) * 0xbf58476d1ce4e5b9n);
  z = word((z ^ (z >> 27n)) * 0x94d049bb133111ebn);
  return Number((z ^ (z >> 31n)) % 10000n);
};
for (const [salt, key, expected] of [[0n, 1n, 2465], [0n, 0x1efan, 7935], [2n ** 64n - 1n, 0x9e3779b97f4a7c15n, 3067]])
  assert.equal(bucket(salt, key), expected);

// Each of these differs from v1 in one thing that a live actor cannot take.
const refused = {
  'renamed-field': change(v1, ['int total = 0', 'int sum = 0'], ['s.total', 's.sum']),
  // An upgrade does not run on_start, which gives this field its value.
  'new-field-from-hook': change(v1, ['let int total = 0;', 'let int total = 0;\n  let int extra = 0;'],
    ['on_start(): void {', 'on_start(): void using state.write { self.handle_state(critical-write |s| -> { set s.extra <- 5; });']),
  'lost-field': change(v1, ['  let String label = "none";\n', ''], ['set s.label <- text;', ''], ['self.handle_state(critical-read |s| -> s.label)', '"none"']),
  'other-type': change(v1, ['let String label = "none";', 'let bool label = false;'], ['set s.label <- text;', 'set s.label <- true;'],
    ['val label = self.handle_state(critical-read |s| -> s.label);', 'val named = self.handle_state(critical-read |s| -> s.label);\n    val label = named ? "yes" : "no";']),
  'init-argument': change(v1, ['init(ActorRef<Log> log)', 'init(ActorRef<Log> log, int first)'], ['spawn Counter(log)', 'spawn Counter(log, 1)']),
  'one-at-a-time': change(v1, ['define actor Counter', 'define serial actor Counter']),
  // Every field keeps its name and type name; only a type inside it differs (atto-cbc21 HU17).
  'state-nested-field': change(v1, ['Cents { scale: int }', 'Cents { digits: int }']),
  'state-nested-type': change(v1, ['Cents { scale: int }', 'Cents { scale: bool }']),
  'state-nested-variant': change(v1, ['{ Cents { scale: int }, Whole }', '{ Cents { scale: int }, Whole, Tenths }']),
  'no-counter': change(v1, ['define actor Counter', 'define actor Meter'], ['spawn Counter', 'spawn Meter']),
};
// The same for arrays: an element, a column or the order of them is different.
const shelves = {
  'shelf-element': change(shelf, ['Array<bool>', 'Array<int>'], ['s.flags.add(n == 1)', 's.flags.add(n)']),
  'shelf-array-order': change(shelf, ['    let Array<int> log = new Array<int>();\n    let Array<bool> flags = new Array<bool>();\n', '    let Array<bool> flags = new Array<bool>();\n    let Array<int> log = new Array<int>();\n']),
  'shelf-column-name': change(shelf, ['pub let int hits;', 'pub let int count;'], ['self.hits', 'self.count'], ['item.hits', 'item.count']),
  'shelf-column-order': change(shelf, ['  pub let int n;\n  pub let int hits;\n', '  pub let int hits;\n  pub let int n;\n']),
  'shelf-enum-order': change(shelf, ['{ Red, Blue }', '{ Blue, Red }']),
  'shelf-class-name': change(shelf, ['Item', 'Thing']),
  // Without an array this needs no block.
  'shelf-more-fields': change(shelf, ['  state {\n', '  state {\n    let int extra = 0;\n']),
};
// Every label message doubles the title: 21 of them make it 14 MiB.
const storeGrows = change(storeV1, ['set s.title <- text;', 'set s.title <- s.title + text + s.title;'],
  ['    val title = self.handle_state(critical-read |s| -> s.title);\n', ''], ['"v1 " + title + " "', '"v1 grown "']);
// Two copies of such a title, while they are made and stored, need more than an
// actor's heap of 64 MiB.
const storeTwice = change(storeV2, ['s.label = old.title + "+";', 's.label = old.title + "+";\n    s.note = old.title + "-";']);
// Other state fields that need no block: they are the same, in another order,
// or start from a literal.
const adapted = {
  'mutable-field': change(v1, ['val ActorRef<Log> log;', 'let ActorRef<Log> log;'], ['"v1 "', '"v3 "']),
  'more-fields': change(v1,
    ['let int total = 0;\n  let String label = "none";', 'let String motto = "hé";\n  let String label = "none";\n  let int spare = -3;\n  let bool open = true;\n  let int total = 0;'],
    ['"v1 " + label', '"v3 " + self.handle_state(critical-read |s| -> s.motto) + to_string(self.handle_state(critical-read |s| -> s.spare)) + (open ? "+" : "-") + label'],
    ['val label = self', 'val open = self.handle_state(critical-read |s| -> s.open);\n    val label = self']),
};
const jobs = ['let int jobs = 0;', 'let int done = 0;'];
const migrating = (blocks) => change(fleet, ['"v1 worker', '"v2 worker'], jobs, ['s.jobs', 's.done'], ['let int done = 0;', `let int done = 0;\n  ${blocks}`]);
// These change a mail type, so they cannot even be loaded beside v1.
const unloadable = {
  'variant-order': change(v1, ['  Fail,\n  Label { text: String },', '  Label { text: String },\n  Fail,']),
  'variant-name': change(v1, ['Slow {', 'Sleep {']),
  'message-field': change(v1, ['pub val int total;\n  pub val String text;', 'pub val int total;\n  pub val String line;'], ['mail.value.text +', 'mail.value.line +']),
  // A class inside the message differs, and no type name does (atto-cbc21 HU18).
  'nested-field': change(v1, ['pub val int scale;', 'pub val int digits;']),
  'nested-type': change(v1, ['pub val int scale;', 'pub val bool scale;'], ['new Money(total, 2)', 'new Money(total, true)']),
  'nested-order': change(v1, ['pub val int amount;\n  pub val int scale;', 'pub val int scale;\n  pub val int amount;']),
  // Only the class name differs.
  'message-class': change(v1, ['Entry', 'Record']),
};

// The canary of the Worker type once it has left the given phase.
async function canary(app, phase = 'running') {
  for (const limit = Date.now() + 60000; ;) {
    const [line, end] = await app.ask('canaries');
    assert.equal(end, 'ok');
    const found = /^canary phase=(\S+) step=(\S+) share=(\d+) samples=(\d+) failures=(\d+) stable=(\d+) candidate=(\d+) generation=(\d+) Worker$/.exec(line);
    assert(found, line);
    const [, now, step, share, samples, failures, stable, candidate, generation] = found;
    if (now !== phase) return { phase: now, step, share: Number(share), samples: Number(samples), failures: Number(failures), stable: Number(stable), candidate: Number(candidate), generation: Number(generation) };
    assert(Date.now() < limit, `the canary stays ${phase}: ${line}`);
    await new Promise((next) => setTimeout(next, 5));
  }
}
const workerImages = async (app) => (await app.ask('actors')).filter((line) => line.split(' ')[2] === 'Worker').map((line) => Number(/image=(\d+)/.exec(line)[1]));

// These scenarios run the fleet program; the others run v1.
const fleets = new Set(['a type is rolled out by share', 'a rollout migrates state', 'a rollout reports failed migrations',
  'a healthy canary goes to everyone', 'an unhealthy canary is taken back', 'a canary needs evidence in time', 'a failed migration ends a canary',
  'the operator overrules a canary']);
const stores = new Set(['state moves by a block and back', 'a failed block keeps code and state', 'a block that fills the heap keeps code and state', 'an upgrade past the limit of the process keeps code and state', 'a migration waits for suspended receives',
  'a drain that takes too long is given up', 'a restart keeps migrated state', 'migrations under load']);
const launch = {
  'a drain that takes too long is given up': ['--actor-drain-ms', '200'],
  'an upgrade past the limit of the process keeps code and state': ['--actor-heaps-total-bytes', String(76 << 20)],
};
const shelfRuns = new Set(['arrays stay with the actor', 'a suspended receive replaces an array']);
const scenarios = {
  // Idle upgrade, new code on kept state, rollback, unload.
  async 'upgrade and roll back'(app, images) {
    app.send('add'); await app.line('log1 v1 none 1');
    app.send('first'); await app.line('log1 v1 first 1');
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    await app.adopted('Counter', 2);
    app.send('add'); await app.line('log1 v2 first 11');
    app.send('second'); await app.line('log1 v2 second 11'); await app.line('audit second');
    await app.done(`rollback ${counter} 2`, 'ok generation=3');
    await app.adopted('Counter', 3);
    app.send('add'); await app.line('log1 v1 second 12');
    // The Audit actor that v2 made is still alive and still needs v2.
    await app.done(`unload ${id}`, 'error 4 BUSY');
    await app.done(`rollback ${counter} 3`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.finish();
    assert(!app.lines.includes('on_start v2'), 'an upgrade is not a new incarnation');
    assert(app.lines.includes('tear_down v1'));
  },
  // A suspended receive ends on its own code while new messages use the next.
  async 'a suspended receive keeps its code'(app, images) {
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    await app.adopted('Counter', 2);
    app.send('add'); await app.line('log1 v2 none 10');
    assert(!app.lines.includes('v1 wakes'));
    await app.line('v1 wakes'); await app.line('log1 v1 none 10');
    app.send('slow'); await app.line('v2 waits');
    await app.done(`rollback ${counter} 2`, 'ok generation=3');
    await app.adopted('Counter', 3);
    assert.equal(await app.leases(id), 1, 'the suspended receive holds the image');
    await app.done(`unload ${id}`, 'error 4 BUSY');
    await app.line('v2 wakes'); await app.line('log1 v2 none 10');
    await app.until('the image is still in use', () => app.lines.length);
    while (await app.leases(id)) await new Promise((next) => setTimeout(next, 5));
    await app.done(`unload ${id}`, 'ok');
    await app.done(`publish ${counter} ${id} 3`, 'error 7 INVALID_ARGUMENT');
    // Load, use and unload it again: nothing of the first copy is left.
    for (let generation = 3; generation < 9; generation += 2) {
      const again = await app.load(images.v2);
      assert(again > id);
      await app.done(`publish ${counter} ${again} ${generation}`, `ok generation=${generation + 1}`);
      await app.adopted('Counter', generation + 1);
      await app.done(`rollback ${counter} ${generation + 1}`, `ok generation=${generation + 2}`);
      await app.adopted('Counter', generation + 2);
      await app.done(`unload ${again}`, 'ok');
    }
    app.send('add'); await app.line('log1 v1 none 11');
    await app.finish();
  },
  // A failure after the upgrade restarts on the current code and kept state.
  async 'restart and tear_down use the current code'(app, images) {
    app.send('add'); await app.line('log1 v1 none 1');
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    app.send('fail'); await app.line('on_start v2');
    app.send('add'); await app.line('log1 v2 none 11');
    await app.finish();
    assert(app.lines.includes('tear_down v2') && !app.lines.includes('tear_down v1'));
    assert.equal(app.lines.filter((line) => line.startsWith('on_start')).length, 2);
  },
  async 'refusals change nothing'(app, images) {
    const { id: counter } = await app.actor('Counter'), { id: log } = await app.actor('Log');
    const id = await app.load(images.v2);
    for (const name of Object.keys(refused)) {
      const other = await app.load(images[name]);
      await app.done(`publish ${counter} ${other} 1`, 'error 2 INCOMPATIBLE');
      await app.done(`unload ${other}`, 'ok');
    }
    for (const name of Object.keys(unloadable))
      await app.done(`load ${images[name].sha256} ${images[name].path}`, 'error 2 INCOMPATIBLE');
    await app.done(`load ${'0'.repeat(64)} ${images.v2.path}`, 'error 1 INVALID_ARTIFACT');
    await app.done(`load ${images.text.sha256} ${images.text.path}`, 'error 1 INVALID_ARTIFACT');
    await app.done(`load ${images.v2.sha256} ${images.v2.path}.missing`, 'error 1 INVALID_ARTIFACT');
    await app.done(`load ${images.v2.sha256} relative`, 'error 7 INVALID_ARGUMENT');
    await app.done(`publish ${counter} ${id} 2`, 'error 3 STALE_GENERATION');
    await app.done(`publish 999999 ${id} 1`, 'error 6 BAD_MEMBER');
    await app.done(`publish ${counter} 999 1`, 'error 7 INVALID_ARGUMENT');
    await app.done(`publish ${counter} 1 1`, 'error 7 INVALID_ARGUMENT');
    await app.done(`rollback ${counter} 1`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done('unload 1', 'error 7 INVALID_ARGUMENT');
    await app.done('nonsense', 'error 7 INVALID_ARGUMENT');
    assert.deepEqual(await app.actor('Counter'), { id: counter, image: 1, generation: 1, adopted: 1, previous: 0, queued: 0 });
    app.send('add'); await app.line('log1 v1 none 1');
    // Upgrading the other actor leaves the counter on its own code.
    await app.done(`publish ${log} ${id} 1`, 'ok generation=2');
    await app.adopted('Log', 2);
    app.send('add'); await app.line('log2 v1 none 2');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    await app.adopted('Counter', 2);
    app.send('add'); await app.line('log2 v2 none 12');
    await app.finish();
  },
  // Many upgrades while the mailbox is never empty: no message is lost or run twice.
  async 'upgrades under load'(app, images) {
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    let sent = 0, generation = 1;
    for (let round = 0; round < 40; ++round) {
      for (let i = 0; i < 10; ++i, ++sent) app.send('add');
      const [answer] = await app.ask(`publish ${counter} ${round % 2 ? 1 : id} ${generation}`);
      assert.equal(answer, `ok generation=${++generation}`);
    }
    const seen = () => app.lines.filter((line) => line.startsWith('log1 '));
    await app.until('messages were lost', () => seen().length >= sent);
    let total = 0;
    for (const line of seen()) {
      const [, version, , now] = line.split(' ');
      total += version === 'v2' ? 10 : 1;
      assert.equal(Number(now), total, line);
    }
    await app.finish();
    assert.equal(seen().length, sent);
  },
  // A share of the type moves, new actors follow the same rule, and raising the
  // share never moves an actor back.
  async 'a type is rolled out by share'(app, images) {
    const workers = async (count) => {
      for (;;) {
        const lines = (await app.ask('actors')).filter((line) => line.split(' ')[2] === 'Worker');
        const list = lines.map((line) => ({ id: BigInt(line.split(' ')[1]), image: Number(/image=(\d+)/.exec(line)[1]), settled: /generation=(\d+) adopted=\1 /.test(line) }));
        if (list.length === count && list.every((each) => each.settled)) return list;
      }
    };
    const placed = (list, share, candidate, stable = 1) => {
      for (const { id, image } of list) assert.equal(image, bucket(7n, id) < share ? candidate : stable, `worker ${id} at ${share}`);
      return list.filter(({ image }) => image === candidate).length;
    };
    const spawn = async (from, to) => {
      for (let i = from; i < to; ++i) app.send('new');
      await app.until('workers are missing', () => app.lines.filter((line) => line.includes(' worker ')).length >= to);
    };
    await spawn(0, 100);
    const id = await app.load(images.fleet2), other = await app.load(images.fleetState);
    // The new field would be lost on the way back, so only everyone can go.
    await app.done(`rollout 1 ${other} 100 7 0 Worker`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done(`rollout 1 ${id} 100 7 1 Worker`, 'error 3 STALE_GENERATION');
    await app.done(`rollout 1 ${id} 10001 7 0 Worker`, 'error 7 INVALID_ARGUMENT');
    await app.done(`rollout 1 ${id} 100 7 0 Nobody`, 'error 7 INVALID_ARGUMENT');
    assert.equal(placed(await workers(100), 0, id), 0);
    await app.done(`rollout 1 ${id} 2000 7 0 Worker`, 'ok generation=1');
    const few = placed(await workers(100), 2000, id);
    assert(few > 5 && few < 40, `${few} of 100 moved`);
    await spawn(100, 200);
    const more = placed(await workers(200), 2000, id);
    assert(more > few);
    assert.equal(app.lines.filter((line) => line.startsWith('v2 worker ')).length, more - few, 'new workers run the code they were given');
    await app.done(`rollout 1 ${id} 6000 7 1 Worker`, 'ok generation=2');
    placed(await workers(200), 6000, id);
    await app.done(`unload ${id}`, 'error 4 BUSY');
    // Abort: everyone is back, and the image can go once no rollout names it.
    await app.done(`rollout 1 ${id} 0 7 2 Worker`, 'ok generation=3');
    assert.equal(placed(await workers(200), 0, id), 0);
    await app.done(`unload ${id}`, 'error 4 BUSY');
    assert.deepEqual(await app.ask('rollouts'), [`rollout stable=1 candidate=${id} share=0 salt=7 generation=3 Worker`, 'ok']);
    await app.done('rollout 1 1 0 7 3 Worker', 'ok generation=4');
    await app.done(`unload ${id}`, 'ok');
    // Promote another copy: it becomes the stable code for everyone.
    const last = await app.load(images.fleet2);
    await app.done(`rollout 1 ${last} 10000 7 4 Worker`, 'ok generation=5');
    await app.done(`rollout ${last} ${last} 0 7 5 Worker`, 'ok generation=6');
    const before = app.lines.length;
    await spawn(200, 220);
    assert((await workers(220)).every(({ image }) => image === last));
    assert(app.lines.slice(before).every((line) => line.startsWith('v2 worker ')));
    await app.finish();
  },
  // New code reads and writes the arrays of the old code. A failed turn and a
  // restart after the upgrade give back their committed elements.
  async 'arrays stay with the actor'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    app.send('add'); await app.line('v1 10004 22');
    const id = await app.load(images.shelf2), { id: actor } = await app.actor('Shelf');
    for (const name of Object.keys(shelves)) {
      const other = await app.load(images[name]);
      await app.done(`publish ${actor} ${other} 1`, 'error 2 INCOMPATIBLE');
      await app.done(`unload ${other}`, 'ok');
    }
    await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
    await app.adopted('Shelf', 2);
    app.send('add'); await app.line('v2 10064 33');
    app.send('fail'); await app.line('on_start v2');
    app.send('add'); await app.line('v2 10164 44');
    await app.done(`rollback ${actor} 2`, 'ok generation=3');
    await app.adopted('Shelf', 3);
    await app.done(`unload ${id}`, 'ok');
    app.send('add'); await app.line('v1 10179 55');
    await app.finish();
  },
  // The old code filled this store; the new code goes on with it.
  async 'a suspended receive replaces an array'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    const id = await app.load(images.shelf2), { id: actor } = await app.actor('Shelf');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
    await app.adopted('Shelf', 2);
    app.send('add'); await app.line('v2 10031 22');
    await app.line('v1 10100 22');
    app.send('add'); await app.line('v2 21120 33');
    await app.done(`rollback ${actor} 2`, 'ok generation=3');
    await app.adopted('Shelf', 3);
    await app.done(`unload ${id}`, 'ok');
    app.send('add'); await app.line('v1 21225 44');
    await app.finish();
  },
  async 'other fields without a block'(app, images) {
    app.send('first'); await app.line('log1 v1 first 0');
    app.send('add'); await app.line('log1 v1 first 1');
    const { id: counter } = await app.actor('Counter');
    const same = await app.load(images['mutable-field']);
    await app.done(`publish ${counter} ${same} 1`, 'ok generation=2');
    await app.adopted('Counter', 2);
    app.send('add'); await app.line('log1 v3 first 2');
    const more = await app.load(images['more-fields']);
    await app.done(`publish ${counter} ${more} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Counter', 3)).failed, undefined);
    app.send('add'); await app.line('log1 v3 hé-3+first 3');
    await app.done(`rollback ${counter} 3`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.finish();
  },
  async 'state moves by a block and back'(app, images) {
    app.send('abc'); app.send('add'); await app.line('v1 abc 1 shut added1');
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    await app.adopted('Store', 2);
    app.send('show'); await app.line('v2 abc+ 10 shut loud1 added1 new 40');
    app.send('add'); await app.line('v2 abc+ 11 shut loud1 added1 new 41');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    await app.adopted('Store', 3);
    app.send('show'); await app.line('v1 abc+ 1 shut added1');
    assert.equal(await app.leases(id), 0, 'nothing of the new version is left');
    await app.done(`unload ${id}`, 'ok');
    app.send('add'); await app.line('v1 abc+ 2 open added1');
    await app.finish();
    assert(!app.lines.includes('on_start v2') && !app.lines.includes('tear_down v2'));
  },
  // The operator may unload neither the code that a failed actor stays on nor
  // lose the state it has.
  async 'a failed block keeps code and state'(app, images) {
    app.send('add13'); await app.line('v1 none 13 shut added13');
    const { id: store } = await app.actor('Store');
    const old = await app.load(images.store1), id = await app.load(images.store2);
    await app.done(`publish ${store} ${old} 1`, 'ok generation=2');
    await app.adopted('Store', 2);
    await app.done(`rollout ${old} ${id} 10000 7 0 Store`, 'ok generation=1');
    const stays = { id: store, image: old, generation: 3, adopted: 3, previous: 0, queued: 0, failed: 3 };
    assert.deepEqual(await app.adopted('Store', 3), stays);
    await app.done('progress Store', 'ok generation=1 moved=0 waiting=0 failed=1 other=0');
    app.send('show'); await app.line('v1 none 13 shut added13');
    await app.done(`rollout ${id} ${id} 0 7 1 Store`, 'ok generation=2');
    assert.equal((await app.adopted('Store', 4)).failed, 4);
    await app.done(`unload ${old}`, 'error 4 BUSY');
    await app.done(`rollback ${store} 4`, 'error 9 ROLLBACK_UNAVAILABLE');
    app.send('add'); await app.line('v1 none 14 open added1');
    await app.done(`publish ${store} ${id} 4`, 'ok generation=5');
    assert.equal((await app.adopted('Store', 5)).failed, undefined);
    await app.done('progress Store', 'ok generation=2 moved=1 waiting=0 failed=0 other=0');
    app.send('show'); await app.line('v2 none+ 140 open loud1 added1 new 40');
    // The way back fails for a total of 77.
    await app.done(`publish ${store} ${old} 5`, 'ok generation=6');
    await app.adopted('Store', 6);
    for (let i = 0; i < 7; ++i) app.send('add');
    await app.line('v1 none+ 21 shut added1');
    await app.finish();
    assert(app.errors.includes('actor Store could not migrate its state and keeps its old code'), app.errors);
  },
  async 'a block that fills the heap keeps code and state'(app, images) {
    const { id: store } = await app.actor('Store');
    const grows = await app.load(images.storeGrows), twice = await app.load(images.storeTwice), once = await app.load(images.store2);
    await app.done(`publish ${store} ${grows} 1`, 'ok generation=2');
    await app.adopted('Store', 2);
    for (let i = 0; i < 21; ++i) app.send('abc');
    app.send('add'); await app.line('v1 grown 1 shut added1');
    await app.done(`publish ${store} ${twice} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Store', 3)).failed, 3);
    app.send('add'); await app.line('v1 grown 2 open added1');
    await app.done(`publish ${store} ${once} 3`, 'ok generation=4');
    assert.equal((await app.adopted('Store', 4)).failed, undefined);
    await app.finish();
    assert(app.errors.includes('actor Store could not migrate its state and keeps its old code'), app.errors);
    assert(!app.errors.includes('restarted'), app.errors);
  },
  // The actor has both heaps for a moment, and its state fits only once.
  async 'an upgrade past the limit of the process keeps code and state'(app, images) {
    const { id: store } = await app.actor('Store');
    const grows = await app.load(images.storeGrows), once = await app.load(images.store2);
    await app.done(`publish ${store} ${grows} 1`, 'ok generation=2');
    await app.adopted('Store', 2);
    for (let i = 0; i < 21; ++i) app.send('abc');
    app.send('add'); await app.line('v1 grown 1 shut added1');
    await app.done(`publish ${store} ${once} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Store', 3)).failed, 3);
    app.send('add'); await app.line('v1 grown 2 open added1');
    await app.finish();
    assert(app.errors.includes('actor Store could not migrate its state and keeps its old code'), app.errors);
    assert(!app.errors.includes('restarted'), app.errors);
  },
  async 'a migration waits for suspended receives'(app, images) {
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    app.send('add');
    assert.equal((await app.actor('Store')).adopted, 1);
    // A rollback before the receive ends means that nothing moves.
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    await app.line('v1 none 1 shut added1');
    assert(!app.lines.includes('v1 wakes'), 'the message waited although nothing moves');
    await app.done(`publish ${store} ${id} 3`, 'ok generation=4');
    app.send('add');
    await app.adopted('Store', 4);
    await app.line('v2 none+ 1011 shut loud1 added1 new 41');
    const order = app.lines.filter((line) => /^v\d/.test(line));
    assert.deepEqual(order, ['v1 waits', 'v1 none 1 shut added1', 'v1 wakes', 'v1 none 101 shut added1', 'v2 none+ 1011 shut loud1 added1 new 41']);
    await app.finish();
  },
  async 'a drain that takes too long is given up'(app, images) {
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    app.send('long'); await app.line('v1 waits');
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    app.send('add');
    assert.equal((await app.adopted('Store', 2)).failed, 2);
    await app.line('v1 none 1 shut added1');
    assert(!app.lines.includes('v1 wakes'));
    assert.equal(await app.leases(id), 0);
    await app.line('v1 wakes');
    await app.done(`publish ${store} ${id} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Store', 3)).failed, undefined);
    app.send('show'); await app.line('v2 none+ 1010 shut loud1 added1 new 40');
    await app.finish();
  },
  async 'a restart keeps migrated state'(app, images) {
    app.send('add'); await app.line('v1 none 1 shut added1');
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    app.send('fail'); await app.line('on_start v2');
    app.send('add'); await app.line('v2 none+ 11 shut loud1 added1 new 41');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    app.send('fail'); await app.until('no second v1 start', () => app.lines.filter((line) => line === 'on_start v1').length === 2);
    app.send('show'); await app.line('v1 none+ 1 shut added1');
    await app.finish();
  },
  // Every message is counted once, by whichever version has the actor.
  async 'migrations under load'(app, images) {
    for (let i = 0; i < 8; ++i) app.send('add13');
    await app.line('v1 none 104 open added13');
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    let sent = 0;
    for (let round = 0; round < 30; ++round) {
      for (let i = 0; i < 10; ++i, ++sent) app.send('add');
      await app.done(`publish ${store} ${round % 2 ? 1 : id} ${round + 1}`, `ok generation=${round + 2}`);
      if (round % 3 === 0) assert.equal((await app.adopted('Store', round + 2)).failed, undefined);
    }
    const seen = () => app.lines.filter((line) => /^v[12] none/.test(line)).slice(8);
    await app.until('messages were lost', () => seen().length >= sent);
    const other = ([version, n]) => version === 'v1' ? ['v2', n * 10] : ['v1', Math.trunc(n / 10)];
    let state = ['v1', 104];
    for (const line of seen()) {
      const [version, , now] = line.split(' ');
      const reached = [state];
      while (reached.length < 6) reached.push(other(reached.at(-1)));
      state = reached.map(([v, n]) => [v, n + 1]).find(([v, n]) => v === version && n === Number(now));
      assert(state, line);
    }
    await app.finish();
    assert.equal(seen().length, sent);
  },
  async 'a rollout migrates state'(app, images) {
    const settled = async (count) => {
      for (;;) {
        const [answer] = await app.ask('progress Worker');
        if (answer.includes(` moved=${count} waiting=0 failed=0 other=0`)) return;
        assert.match(answer, /^ok .* failed=0 other=0$/);
      }
    };
    const spawn = async (from, to) => {
      for (let i = from; i < to; ++i) app.send('new');
      await app.until('workers are missing', () => app.lines.filter((line) => line.includes(' worker ')).length >= to);
    };
    await spawn(0, 100);
    const id = await app.load(images.fleetBoth), oneWay = await app.load(images.fleetOneWay);
    await app.done('progress Worker', 'error 7 INVALID_ARGUMENT');
    await app.done(`rollout 1 ${oneWay} 3000 7 0 Worker`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done(`rollout 1 ${id} 3000 7 0 Worker`, 'ok generation=1'); await settled(100);
    // New workers start on the version they are given, with its own state.
    await spawn(100, 200); await settled(200);
    const moved = app.lines.filter((line) => line.startsWith('v2 worker ')).length;
    assert(moved > 10 && moved < 60, `${moved} of 100 new workers`);
    await app.done(`rollout 1 ${id} 0 7 1 Worker`, 'ok generation=2'); await settled(200);
    await app.done(`rollout 1 ${id} 10000 7 2 Worker`, 'ok generation=3'); await settled(200);
    await app.done(`rollout ${id} ${id} 0 7 3 Worker`, 'ok generation=4'); await settled(200);
    // The one-way version has the same state as this one, but knows no way to the first.
    await app.done(`rollout ${id} ${oneWay} 10000 7 4 Worker`, 'ok generation=5'); await settled(200);
    await app.done(`rollout ${oneWay} 1 10000 7 5 Worker`, 'error 2 INCOMPATIBLE');
    await app.finish();
  },
  async 'a rollout reports failed migrations'(app, images) {
    for (let i = 0; i < 50; ++i) app.send('new');
    await app.line('v1 worker 49 job 1');
    const id = await app.load(images.fleetFails);
    await app.done(`rollout 1 ${id} 10000 7 0 Worker`, 'ok generation=1');
    for (;;) {
      const [answer] = await app.ask('progress Worker');
      if (answer === 'ok generation=1 moved=0 waiting=0 failed=50 other=0') break;
      assert.match(answer, /^ok generation=1 moved=0 .* other=0$/);
    }
    app.send('new'); await app.line('v2 worker 50 job 1');
    await app.done('progress Worker', 'ok generation=1 moved=1 waiting=0 failed=50 other=0');
    await app.finish();
  },
  // Each step waits for receives of the new code. New workers bring them.
  async 'a healthy canary goes to everyone'(app, images) {
    for (let i = 0; i < 100; ++i) app.send('new');
    await app.line('v1 worker 99 job 1');
    const id = await app.load(images.fleet2);
    await app.done(`canary 1 ${id} 1000,5000,10000 5 60000 0 7 0 Worker`, 'ok generation=1');
    await app.done(`canary 1 ${id} 10000 5 60000 0 7 1 Worker`, 'error 4 BUSY');
    // Nothing has run on the new code yet, so the first step holds.
    await new Promise((next) => setTimeout(next, 100));
    assert.deepEqual(await app.ask('canaries'), [`canary phase=running step=1/3 share=1000 samples=0 failures=0 stable=1 candidate=${id} generation=1 Worker`, 'ok']);
    const some = await workerImages(app);
    assert(some.includes(id) && some.includes(1), 'one tenth of the workers moved');
    let made = 100;
    for (let more = true; more;) {
      for (let i = 0; i < 20; ++i, ++made) app.send('new');
      await app.until('workers are missing', () => app.lines.filter((line) => line.includes(' worker ')).length >= made);
      more = (await app.ask('canaries'))[0].includes('phase=running');
    }
    const end = await canary(app);
    assert.deepEqual({ ...end, samples: 0 }, { phase: 'promoted', step: '3/3', share: 10000, samples: 0, failures: 0, stable: 1, candidate: id, generation: 3 });
    assert(end.samples >= 5);
    assert((await workerImages(app)).every((image) => image === id));
    await app.done('canary-cancel Worker', 'error 7 INVALID_ARGUMENT');
    await app.finish();
  },
  async 'an unhealthy canary is taken back'(app, images) {
    for (let i = 0; i < 100; ++i) app.send('new');
    await app.line('v1 worker 99 job 1');
    const id = await app.load(images.fleetPanics);
    await app.done(`canary 1 ${id} 5000,10000 1000 60000 2 7 0 Worker`, 'ok generation=1');
    let made = 100;
    while ((await app.ask('canaries'))[0].includes('phase=running')) {
      for (let i = 0; i < 4; ++i, ++made) app.send('new');
      await app.until('workers are missing', () => app.lines.filter((line) => line.includes(' worker ')).length >= made);
    }
    const end = await canary(app);
    assert.equal(end.phase, 'rolled-back');
    assert.equal(end.step, '1/2');
    assert(end.failures > 2, 'two failures were allowed');
    assert((await workerImages(app)).every((image) => image === 1));
    // Workers that failed run again on the old code, and so do new ones.
    app.send('new'); await app.line(`v1 worker ${made} job 1`);
    await app.done(`rollout 1 1 0 7 ${end.generation} Worker`, `ok generation=${end.generation + 1}`);
    while (await app.leases(id)) await new Promise((next) => setTimeout(next, 5));
    await app.done(`unload ${id}`, 'ok');
    assert.equal((await canary(app)).candidate, id, 'the record of a finished canary stays');
    await app.finish();
  },
  // Silence is not health. A step without any actor of the type is.
  async 'a canary needs evidence in time'(app, images) {
    const id = await app.load(images.fleet2);
    await app.done(`canary 1 ${id} 100,10000 1 60000 0 7 0 Worker`, 'ok generation=1');
    assert.equal((await canary(app)).phase, 'promoted');
    await app.done('rollout 1 1 0 7 2 Worker', 'ok generation=3');
    for (let i = 0; i < 100; ++i) app.send('new');
    await app.line('v1 worker 99 job 1');
    await app.done(`canary 1 ${id} 5000,10000 1 200 0 7 3 Worker`, 'ok generation=4');
    const end = await canary(app);
    assert.deepEqual(end, { phase: 'rolled-back', step: '1/2', share: 5000, samples: 0, failures: 0, stable: 1, candidate: id, generation: 5 });
    assert((await workerImages(app)).every((image) => image === 1));
    await app.finish();
  },
  async 'a failed migration ends a canary'(app, images) {
    for (let i = 0; i < 100; ++i) app.send('new');
    await app.line('v1 worker 99 job 1');
    const oneWay = await app.load(images.fleetOneWay), id = await app.load(images.fleetFailsBoth);
    await app.done(`canary 1 ${oneWay} 10000 1 60000 0 7 0 Worker`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done(`canary 1 ${id} 5000,10000 1 60000 0 7 0 Worker`, 'ok generation=1');
    const end = await canary(app);
    assert.equal(end.phase, 'rolled-back');
    assert(end.failures > 0);
    await app.until('a worker is still moving', () => app.lines.length);
    for (;;) if ((await app.ask('progress Worker'))[0].includes(' waiting=0 ')) break;
    assert((await workerImages(app)).every((image) => image === 1));
    await app.finish();
  },
  async 'the operator overrules a canary'(app, images) {
    for (let i = 0; i < 50; ++i) app.send('new');
    await app.line('v1 worker 49 job 1');
    const id = await app.load(images.fleet2);
    for (const shares of ['', '10000,', '5000', '5000,5000,10000', '0,10000', '10001', 'x,10000', Array.from({ length: 17 }, (_, i) => i < 16 ? i + 1 : 10000).join(',')])
      await app.done(`canary 1 ${id} ${shares} 1 1000 0 7 0 Worker`, 'error 7 INVALID_ARGUMENT');
    for (const rest of ['0 1000 0 7 0 Worker', '1 0 0 7 0 Worker', '1 1000 0 7 0 Nobody', '1 1000 0 7 0'])
      await app.done(`canary 1 ${id} 10000 ${rest}`, 'error 7 INVALID_ARGUMENT');
    await app.done(`canary 1 1 10000 1 1000 0 7 0 Worker`, 'error 7 INVALID_ARGUMENT');
    await app.done(`canary 1 ${id} 10000 1 1000 0 7 1 Worker`, 'error 3 STALE_GENERATION');
    assert.deepEqual(await app.ask('canaries'), ['ok']);
    await app.done(`canary 1 ${id} 5000,10000 1 60000 0 7 0 Worker`, 'ok generation=1');
    await app.done(`rollout 1 ${id} 2000 7 1 Worker`, 'ok generation=2');
    assert.equal((await canary(app)).phase, 'superseded');
    await app.done('canary-cancel Worker', 'error 7 INVALID_ARGUMENT');
    await app.done(`canary 1 ${id} 5000,10000 1 60000 0 7 2 Worker`, 'ok generation=3');
    await app.done('canary-cancel Worker', 'ok generation=4');
    assert.equal((await canary(app)).phase, 'rolled-back');
    assert((await workerImages(app)).every((image) => image === 1));
    await app.finish();
  },
  // The operator goes away; the program does not notice.
  async 'operator disconnects'(app) {
    app.child.stdio[3].end();
    app.send('add'); await app.line('log1 v1 none 1');
    await app.finish();
  },
};

try {
  const binary = await program('v1', v1); // also compiles the runtime that the others share
  const [fleetBinary, storeBinary, shelfBinary] = await Promise.all([program('fleet', fleet), program('store', storeV1), program('shelf', shelf)]);
  const images = {};
  await Promise.all(Object.entries({
    v2, ...refused, ...unloadable, ...adapted, ...shelves, store1: storeV1, store2: storeV2, storeGrows, storeTwice,
    fleetBoth: migrating('upgrade from (int jobs) as |old, s| -> { s.done = old.jobs; }\n  downgrade to (int jobs) as |cur, s| -> { s.jobs = cur.done; }'),
    fleetOneWay: migrating('upgrade from (int jobs) as |old, s| -> { s.done = old.jobs; }'),
    fleetFails: migrating('upgrade from (int jobs) as |old, s| -> { s.done = Integer.div_trunc(1, old.jobs - 1); }'),
    shelf2: change(shelf, ['v1', 'v2'], ['item.hit(1);', 'item.hit(10);']),
    fleetFailsBoth: migrating('upgrade from (int jobs) as |old, s| -> { s.done = Integer.div_trunc(1, old.jobs - 1); }\n  downgrade to (int jobs) as |cur, s| -> { s.jobs = cur.done; }'),
    fleetPanics: change(fleet, ['stdio.println("v1 worker " + to_string(mail.value) + " job " + to_string(jobs));',
      'stdio.println("v2 worker " + to_string(mail.value) + " job " + to_string(jobs));\n    if jobs > 0 do panic! new Error("asked to fail"); fi']),
    fleet2: change(fleet, ['"v1 worker', '"v2 worker']),
    fleetState: change(fleet, ['let int jobs = 0;', 'let int jobs = 0;\n  let bool busy = false;']),
  }).map(async ([name, source]) => { images[name] = await image(name, source); }));
  const text = join(work, 'text.image');
  writeFileSync(text, 'not a shared object');
  images.text = { path: text, sha256: createHash('sha256').update('not a shared object').digest('hex') };
  const carriers = option('carriers', '1,2,8').split(','), rounds = Number(option('rounds', '2'));
  const only = option('only', '');
  const cases = carriers.flatMap((count) => Array.from({ length: rounds }, () => Object.keys(scenarios).filter((name) => name.includes(only)).map((name) => [name, count])).flat());
  const total = cases.length;
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let next; (next = cases.shift());) {
      const [name, count] = next, app = new Running(fleets.has(name) ? fleetBinary : stores.has(name) ? storeBinary : shelfRuns.has(name) ? shelfBinary : binary,
        count, launch[name]);
      try {
        await app.line('ready');
        await scenarios[name](app, images);
      } catch (error) {
        app.child.kill('SIGKILL');
        throw new Error(`${name} on ${count} carriers: ${error.message}\n${app.lines.slice(-20).join('\n')}\n${app.errors}`);
      }
    }
  }));
  console.log(`ATTO_GENERAL_ACTOR_UPGRADE_PASS runs=${total} scenarios=${Object.keys(scenarios).length} carriers=${carriers} sanitized=${sanitize}`);
} catch (error) {
  console.error(error.stderr?.toString() || error.stack);
  process.exitCode = 1;
} finally {
  if (option('keep')) console.error(`kept ${work}`);
  else rmSync(work, { recursive: true });
}
process.exit();
