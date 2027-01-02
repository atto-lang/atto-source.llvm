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
import { change, image, option, program, root, Running, sanitize, shelfMoved, work } from './general_actor_harness_v1.mjs';

const programs = join(root, 'tests/fixtures/general-actor-upgrade-v1');
const v1 = readFileSync(join(programs, 'v1.atto'), 'utf8');
const v2 = readFileSync(join(programs, 'v2.atto'), 'utf8');
const fleet = readFileSync(join(programs, 'fleet.atto'), 'utf8');
const shelf = readFileSync(join(programs, 'shelf.atto'), 'utf8');
const storeV1 = readFileSync(join(programs, 'store-v1.atto'), 'utf8');
const storeV2 = readFileSync(join(programs, 'store-v2.atto'), 'utf8');
const desk = readFileSync(join(programs, 'desk-v1.atto'), 'utf8');
const threads = readFileSync(join(programs, 'threads.atto'), 'utf8');
const mesh = readFileSync(join(programs, 'mesh.atto'), 'utf8');
const pair = readFileSync(join(programs, 'pair.atto'), 'utf8');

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
  'new-field-from-hook': change(v1, ['let int total = 0;', 'let int total = 0; let int extra = 0;'],
    ['on_start(): void {', 'on_start(): void using state.write { self.handle_state(critical-write |s| -> { set s.extra <- 5; });']),
  'lost-field': change(v1, ['let String label = "none"; ', ''], ['set s.label <- text;', ''], ['self.handle_state(critical-read |s| -> s.label)', '"none"']),
  'other-type': change(v1, ['let String label = "none";', 'let bool label = false;'], ['set s.label <- text;', 'set s.label <- true;'],
    ['val label = self.handle_state(critical-read |s| -> s.label);', 'val named = self.handle_state(critical-read |s| -> s.label);\n    val label = named ? "yes" : "no";']),
  'init-argument': change(v1, ['init(ActorRef<Log> log)', 'init(ActorRef<Log> log, int first)'], ['spawn Counter(log)', 'spawn Counter(log, 1)']),
  'one-at-a-time': change(v1, ['define actor Counter', 'define serial actor Counter']),
  // The actor would have to move to another pool of carriers.
  'own-pool': change(v1, ['define actor Counter', 'define isolated actor Counter']),
  // Every field keeps its name and type name; only a type inside it differs (atto-cbc21 HU17).
  'state-nested-field': change(v1, ['Cents { scale: int }', 'Cents { digits: int }']),
  'state-nested-type': change(v1, ['Cents { scale: int }', 'Cents { scale: bool }']),
  'state-nested-variant': change(v1, ['{ Cents { scale: int }, Whole }', '{ Cents { scale: int }, Whole, Tenths }']),
  'no-counter': change(v1, ['define actor Counter', 'define actor Meter'], ['spawn Counter', 'spawn Meter']),
};
// The same for arrays: an element, a column or the order of the columns is different.
const shelves = {
  'shelf-element': change(shelf, ['Array<bool>', 'Array<int>'], ['s.flags.add(n == 1)', 's.flags.add(n)']),
  // An array of text is another type, also when it is the last field.
  'shelf-text-element': change(shelf, ['let Array<String> names = new Array<String>()', 'let Array<int> names = new Array<int>()'],
    ['s.names.add("name " + to_string(s.flags.size))', 's.names.add(s.flags.size)'], ['s.names.set(0, "lost")', 's.names.set(0, 9)'],
    ['if s.names[i] neq "name " + to_string(i + 1)', 'if s.names[i] neq i + 1']),
  'shelf-column-name': change(shelf, ['pub let int hits;', 'pub let int count;'], ['self.hits', 'self.count'], ['item.hits', 'item.count']),
  'shelf-column-order': change(shelf, ['  pub let int n;\n  pub let int hits;\n', '  pub let int hits;\n  pub let int n;\n']),
  'shelf-enum-order': change(shelf, ['{ Red, Blue }', '{ Blue, Red }']),
  'shelf-class-name': change(shelf, ['Item', 'Thing']),
};
// Arrays in other places of the state, and beside new fields. This needs no block.
const shelfFields = {
  shelfOrder: change(shelf, ['    let Array<int> log = new Array<int>();\n    let Array<bool> flags = new Array<bool>();\n', '    let Array<bool> flags = new Array<bool>();\n    let Array<int> log = new Array<int>();\n']),
  shelfMore: change(shelf, ['v1', 'v4'], ['  state {\n', '  state {\n    let Array<String> notes = new Array<String>();\n    let int extra = 7;\n'],
    ['s.log.add(n);', 's.log.add(n);\n          s.notes.add("note");'], ['s.log.size * 10', '(s.extra * 10 + s.notes.size) * 100 + s.log.size * 10']),
};
// Every label message doubles the title: 21 of them make it 14 MiB.
const storeGrows = change(storeV1, ['set s.title <- text;', 'set s.title <- s.title + text + s.title;'],
  ['    val title = self.handle_state(critical-read |s| -> s.title);\n', ''], ['"v1 " + title + " "', '"v1 grown "']);
// Two copies of such a title, while they are made and stored, need more than an
// actor's heap of 64 MiB.
const storeTwice = change(storeV2, ['s.label = old.title + "+";', 's.label = old.title + "+";\n    s.note = old.title + "-";']);
// A store whose slow receive has a cleanup and a task with one. The cleanup
// changes the state, and waits if the receive was to take very long.
const careful = change(storeV1, [`        stdio.println("v1 waits");
        await process.sleep_async(ms);`, `        susp defer {
          stdio.println("v1 closing");
          self.handle_state(critical-write |s| -> { set s.count <- s.count + 1000; });
          if ms > 5000 do await process.sleep_async(700); fi
          stdio.println("v1 closed");
        };
        val helper = task<int> {
          defer stdio.println("v1 helper closed");
          stdio.println("v1 helper waits");
          await process.sleep_async(ms);
          return 1;
        };
        stdio.println("v1 waits");
        await process.sleep_async(ms);
        val helped = await helper;`], ['    elif text eq "fail"', '    elif text eq "longer" do store.send(Step.Slow { ms: 6000 });\n    elif text eq "fail"']);
const ownPool = (source) => change(source, ['define actor Store', 'define isolated actor Store']);
// Other state fields that need no block: they are the same, in another order,
// or start from a literal.
const adapted = {
  'mutable-field': change(v1, ['val ActorRef<Log> log;', 'let ActorRef<Log> log;'], ['"v1 "', '"v3 "']),
  'more-fields': change(v1,
    ['let int total = 0; let String label = "none";', 'let String motto = "hé"; let String label = "none"; let int spare = -3; let bool open = true; let int total = 0;'],
    ['"v1 " + label', '"v3 " + self.handle_state(critical-read |s| -> s.motto) + to_string(self.handle_state(critical-read |s| -> s.spare)) + (open ? "+" : "-") + label'],
    ['val label = self', 'val open = self.handle_state(critical-read |s| -> s.open);\n    val label = self']),
};
const jobs = ['let int jobs = 0;', 'let int ended = 0;'];
const migrating = (blocks) => change(fleet, ['"v1 worker', '"v2 worker'], jobs, ['s.jobs', 's.ended'], ['state { let int ended = 0; }', `state { let int ended = 0; }\n  ${blocks}`]);
// A desk whose slow receive has a cleanup. It waits if the receive was to take very long.
const field = (fields, more = '') => ['  state { val ActorRef<Till> till; }\n', `  state { val ActorRef<Till> till; ${fields} }\n${more}`];
const deskCareful = change(desk, field('let int extra = 1;'), ['        stdio.println("desk1 waits");', `        susp defer {
          stdio.println("desk1 closing");
          if ms > 5000 do await process.sleep_async(700); fi
          stdio.println("desk1 closed");
        };
        stdio.println("desk1 waits");`],
  ['    elif text eq "add"', '    elif text eq "longer" do desk.send(Step.Wait { ms: 6000 });\n    elif text eq "add"']);
// A desk whose busy turn fails at its end, so what it has sent never leaves.
const deskPanics = change(desk, ['stdio.println("desk1 is done " + to_string(seed));', 'if seed > 0 do panic! new Error("asked to fail"); fi']);
// Versions of the desk and the till with other messages.
const steps = /define enum Step \{.*\}\n/.exec(desk)[0];
const next = change(desk, ['desk1', 'desk2'], ['till1', 'till2']);
const oldArm = '      on Old { text } -> { stdio.println("desk2 old " + text); }\n';
const withoutOld = (text) => change(text, [oldArm, ''],
  ['desk.send(Step.Old { text: text })', 'desk.send(Step.Quiet)']);
const mailVersions = {
  // Old is gone, one variant is new, the others stand and are laid out elsewhere (atto-cbc21 HU20).
  deskVariants: withoutOld(change(next, [steps, 'define enum Step { Fresh { a: String, b: int, c: String }, Quiet, Add { by: int, note: String }, Sale { ms: int, text: String }, Wait { ms: int } }\n'],
    ['      on Quiet ->', '      on Fresh { a, b, c } -> { stdio.println(a + c + to_string(b)); }\n      on Quiet ->'])),
  // The name and the field names of Add stay, one type in it differs.
  deskPayload: change(next, ['Add { by: int, note: String }', 'Add { by: int, note: bool }'], ['to_string(by) + note', 'to_string(by) + (note ? "yes" : "no")'], ['note: "!"', 'note: true']),
  // The enum has another name, so no message of it is the same.
  deskName: change(next, ['Step', 'Phase']),
  // A class inside the message of the till differs, and no type name does (atto-cbc21 HU18).
  tillField: change(next, ['pub val int scale;', 'pub val int digits;'], ['cost.scale', 'cost.digits']),
  tillType: change(next, ['pub val int scale;', 'pub val bool scale;'], ['to_string(mail.value.cost.scale)', '(mail.value.cost.scale ? "yes" : "no")'], ['new Money(5, 2)', 'new Money(5, true)']),
  tillOrder: change(next, ['pub val int amount;\n  pub val int scale;', 'pub val int scale;\n  pub val int amount;']),
  tillClass: change(next, ['Entry', 'Record']),
};

// The desk without Old, and with the state of the careful desk, one more field, or a migration that fails.
const deskStates = {
  deskExtra: change(mailVersions.deskVariants, field('let int extra = 1;')),
  deskMore: change(mailVersions.deskVariants, field('let int extra = 1; let int more = 2;')),
  deskFails: change(mailVersions.deskVariants, field('let int other = 1;', '  upgrade from (ActorRef<Till> till, int extra) as |old, s| -> { s.till = old.till; s.other = Integer.div_trunc(1, old.extra - 1); }\n')),
};

// An enum that holds an ActorRef: the same one, another one, and one that names another actor.
const meshVersions = {
  mesh2: change(mesh, ['hub1', 'hub2'], ['log1', 'log2']),
  meshRoute: change(mesh, ['hub1', 'hub3'], ['define enum Order', 'define enum Route { Nowhere, Direct { urgent: bool, to: ActorRef<Log>, name: String } }\ndefine enum Order'],
    ['  state { let Link link = Link.Nobody; }', `  state { let Route route = Route.Nowhere; }
  upgrade from (Link link) as |old, s| -> {
    s.route = match old.link over on Link.Nobody -> Route.Nowhere, on Link.Peer { to, name } -> Route.Direct { urgent: false, to: to, name: name } end;
  }
  downgrade to (Link link) as |cur, s| -> {
    s.link = match cur.route over on Route.Nowhere -> Link.Nobody, on Route.Direct { urgent, to, name } -> Link.Peer { to: to, name: name } end;
  }`], ['set s.link <- Link.Peer { to', 'set s.route <- Route.Direct { urgent: true, to'], ['s.link)', 's.route)'],
    ['on Nobody', 'on Nowhere'], ['on Peer { to, name }', 'on Direct { urgent, to, name }'], ['name + " " + text', 'name + (urgent ? "! " : " ") + text']),
  meshJournal: change(mesh, ['Log', 'Journal']),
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
const late = (type, receives, messages) => `actor ${type} changes its code late: receives cancelled=${receives} messages lost=${messages}\n`;
const deskLines = (app) => app.lines.filter((line) => line.startsWith('desk'));
// A desk with a suspended receive, two messages that only it can read, and one
// that the image can read as well, when its time is over.
async function lateDesk(app, source, receive) {
  const id = await app.load(source), { id: desk } = await app.actor('Desk');
  app.send(receive); await app.line('desk1 waits');
  for (const line of ['gone', 'add', 'gone too']) app.send(line);
  while ((await app.actor('Desk')).queued < 3) await new Promise((next) => setTimeout(next, 5));
  await app.done(`publish ${desk} ${id} 1`, 'ok generation=2');
  return { id, desk, after: await app.adopted('Desk', 2) };
}
// The till is to change while a turn that has sent it an old message is running and
// then fails. Nobody gets that message, and nobody reports it.
async function failingSale(app, images) {
  const id = await app.load(images.tillField), { id: till } = await app.actor('Till');
  app.send('busy sale'); await app.line('desk1 is busy');
  await app.done(`publish ${till} ${id} 1`, 'ok generation=2');
  const after = await app.adopted('Till', 2);
  await app.until('the desk does not fail', () => app.errors.includes('actor Desk restarted after a failure'));
  await app.finish();
  assert(!app.errors.includes('messages lost='), app.errors);
  assert(!app.lines.some((line) => line.startsWith('till')), 'the message was delivered');
  return after;
}
const fleets = new Set(['a type is rolled out by share', 'a rollout migrates state', 'a rollout reports failed migrations',
  'a healthy canary goes to everyone', 'an unhealthy canary is taken back', 'a canary needs evidence in time', 'a failed migration ends a canary',
  'the operator overrules a canary']);
const stores = new Set(['state moves by a block and back', 'a failed block keeps code and state', 'a block that fills the heap keeps code and state', 'an upgrade past the limit of the process keeps code and state', 'a migration waits for suspended receives',
  'a drain that takes too long is given up', 'a restart keeps migrated state', 'migrations under load']);
const carefuls = new Set(['a program ends while receives are cancelled', 'a late receive is cancelled', 'a cleanup that takes too long keeps the old code', 'cancelled receives under load']);
const carefulDesks = new Set(['a cleanup that takes too long loses no old mail', 'a migration that fails after a cancel loses no old mail', 'late old mail is given up when the state has moved']);
const failingDesks = new Set(['old mail of a turn that fails holds nobody up', 'late old mail of a turn that fails is not lost mail']);
const desks = new Set(['late old mail of a running turn is handled or reported', 'late old mail is given up', 'queued variants keep their meaning', 'a changed variant ends on the old code', 'a changed nested type ends on the old code',
  'old mail that takes too long keeps the old code', 'a rollback takes the way of an upgrade', 'other messages under load', 'sends of a running turn under load', 'a send of a running turn counts as old mail']);
const cancel = (ms) => ['--actor-drain-policy', 'cancel', '--actor-drain-ms', String(ms)];
const launch = {
  'a late receive is cancelled': cancel(200),
  'a cleanup that takes too long keeps the old code': cancel(200),
  'a program ends while receives are cancelled': cancel(200),
  'cancelled receives under load': cancel(15),
  'cancelled receives under load, in a pool of its own': cancel(15),
  'late old mail is given up': cancel(200),
  'late old mail is given up when the state has moved': cancel(200),
  'late old mail of a running turn is handled or reported': cancel(60),
  'late old mail of a turn that fails is not lost mail': cancel(60),
  'a cleanup that takes too long loses no old mail': cancel(200),
  'a migration that fails after a cancel loses no old mail': cancel(200),
  'two actors wait for each other and give way': cancel(1000),
  'two actors wait for each other and one keeps its code': ['--actor-drain-ms', '1000'],
  'a drain that takes too long is given up': ['--actor-drain-ms', '200'],
  'old mail that takes too long keeps the old code': ['--actor-drain-ms', '200'],
  'a thread that nobody waits for keeps its code': ['--threads', '4'],
  'the tasks of a receive keep its code': ['--threads', '4'],
  'an upgrade past the limit of the process keeps code and state': ['--actor-heaps-total-bytes', String(76 << 20)],
};
const threadRuns = new Set(['a thread that nobody waits for keeps its code', 'the tasks of a receive keep its code']);
const meshRuns = new Set(['an enum in the state holds an ActorRef']);
const pairRuns = new Set(['two actors wait for each other and give way', 'two actors wait for each other and one keeps its code']);
const shelfRuns = new Set(['arrays stay with the actor', 'arrays move to other fields', 'a failed block keeps the arrays', 'a suspended receive replaces an array']);
// Workers run on several carriers, so the last one may answer before the others.
async function hire(app, count) {
  for (let i = 0; i < count; ++i) app.send('new');
  for (let i = 0; i < count; ++i) await app.line(`v1 worker ${i} job 1`);
}
// Every receive of v1 that began ran its cleanup once, and no message was lost.
// On a busy machine a cleanup can take longer than the actor waits for it. The
// actor then keeps its old code and says so, and is asked again.
async function cancelUnderLoad(app, next) {
  const id = await app.load(next), { id: store } = await app.actor('Store');
  const count = (pattern) => app.lines.filter((line) => pattern.test(line)).length;
  let adds = 0, generation = 1, refused = 0;
  const publish = async (image) => {
    const [answer] = await app.ask(`publish ${store} ${image} ${generation}`);
    app.send('add'); ++adds; // it waits while the receives end
    if (answer === `ok generation=${generation + 1}`) return ++generation;
    // The round before did not wait, and its change was refused: this is the code the actor has.
    assert.equal(answer, 'error 7 INVALID_ARGUMENT');
    const { image: has, failed } = await app.actor('Store');
    assert.deepEqual([has, failed], [image, generation]);
  };
  for (let round = 0; round < 24; ++round) {
    for (const line of ['slow', 'add', 'slow', 'add', 'add']) { app.send(line); adds += line === 'add'; }
    await new Promise((resolve) => setTimeout(resolve, round % 4 * 6));
    const image = round % 2 ? 1 : id;
    await publish(image);
    if (round % 3 === 0) continue;
    for (const limit = Date.now() + 60000; ;) {
      const now = await app.adopted('Store', generation);
      if (now.image === image) break;
      assert.equal(now.failed, generation);
      ++refused;
      assert(Date.now() < limit, `the store keeps image ${now.image}\n${app.errors}`);
      await publish(image);
    }
  }
  app.send('end');
  assert.equal(await app.exit, 0, app.errors);
  const reports = [...app.errors.matchAll(/^actor Store changes its code late: receives cancelled=(\d+) messages lost=(\d+)$/gm)];
  const cancelled = reports.reduce((sum, [, receives]) => sum + Number(receives), 0);
  assert(cancelled > 0);
  assert(reports.every(([, , lost]) => lost === '0'), app.errors);
  const kept = app.errors.match(/^actor Store did not finish its receives in time and keeps its old code$/gm)?.length ?? 0;
  assert(kept >= refused, app.errors);
  assert.equal(app.errors.split('\n').length - 1, reports.length + kept, app.errors);
  const began = count(/^v1 waits$/);
  assert(began > 0);
  assert.deepEqual([count(/^v1 closing$/), count(/^v1 closed$/)], [began, began]);
  const handled = count(/^v[12] none/);
  assert.equal(handled, adds + 2 * 24 - cancelled, `${adds} adds, ${cancelled} cancelled`);
}
async function pairUp(app, images) {
  const id = await app.load(images.pair2);
  app.send('hold'); await app.line('front1 holds');
  app.send('go'); await app.line('back1 waits');
  for (const type of ['Front', 'Back']) await app.done(`publish ${(await app.actor(type)).id} ${id} 1`, 'ok generation=2');
  const back = await app.adopted('Back', 2);
  assert.deepEqual([back.image, back.failed], [id, undefined]);
  assert(app.lines.includes('back1 wakes'));
  assert.equal((await app.actor('Front')).adopted, 1, 'Front did not wait');
  return await app.adopted('Front', 2);
}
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
  // A suspended receive ends on its own code, and new messages wait for that.
  async 'a suspended receive keeps its code'(app, images) {
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    app.send('add');
    await app.adopted('Counter', 2);
    await app.line('log1 v2 none 10');
    app.send('slow'); await app.line('v2 waits');
    await app.done(`rollback ${counter} 2`, 'ok generation=3');
    app.send('add');
    assert((await app.leases(id)) > 0, 'the suspended receive holds the image');
    await app.done(`unload ${id}`, 'error 4 BUSY');
    await app.adopted('Counter', 3);
    await app.line('log1 v1 none 11');
    // The log is another actor, so only the order of its own lines is certain.
    const order = (pattern) => app.lines.filter((line) => pattern.test(line));
    assert.deepEqual(order(/^v\d/), ['v1 waits', 'v1 wakes', 'v2 waits', 'v2 wakes']);
    assert.deepEqual(order(/^log1/), ['log1 v1 none 0', 'log1 v2 none 10', 'log1 v2 none 10', 'log1 v1 none 11']);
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
    app.send('add'); await app.line('log1 v1 none 12');
    await app.finish();
  },
  // Taken back before the old receive ended: there is nothing left to wait for.
  async 'a rollback before the switch ends the wait'(app, images) {
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${counter} ${id} 1`, 'ok generation=2');
    app.send('add');
    assert.equal((await app.actor('Counter')).adopted, 1);
    await app.done(`rollback ${counter} 2`, 'ok generation=3');
    await app.line('log1 v1 none 1');
    assert(!app.lines.includes('v1 wakes'), 'the message waited although nothing changes');
    assert.deepEqual([(await app.adopted('Counter', 3)).failed, await app.leases(id)], [undefined, 0]);
    await app.finish();
  },
  // Receives overlap while both versions are published again and again. Until one
  // of them has ended, no receive of the other version may begin.
  async 'same state under load, one version at a time'(app, images) {
    const id = await app.load(images.v2), { id: counter } = await app.actor('Counter');
    for (let round = 0; round < 12; ++round) {
      for (const line of ['slow', 'add', 'slow']) app.send(line);
      await new Promise((resolve) => setTimeout(resolve, round % 4 * 20));
      await app.done(`publish ${counter} ${round % 2 ? 1 : id} ${round + 1}`, `ok generation=${round + 2}`);
      if (round % 3) await app.adopted('Counter', round + 2);
    }
    await app.adopted('Counter', 13);
    await app.finish();
    const live = { v1: 0, v2: 0 };
    for (const line of app.lines) {
      const [, version, what] = /^(v\d) (waits|wakes)$/.exec(line) ?? [];
      if (!version) continue;
      live[version] += what === 'waits' ? 1 : -1;
      assert(!live.v1 || !live.v2, app.lines.join('\n'));
    }
    assert.deepEqual(live, { v1: 0, v2: 0 });
    assert.equal(app.lines.filter((line) => line.endsWith(' waits')).length, 24);
  },
  // Front waits for a message that Back sends at the end of its receive, and
  // both are to change. Back can. The message then waits in the mailbox of
  // Front, which starts nothing new, so only the time limit ends its wait.
  async 'two actors wait for each other and one keeps its code'(app, images) {
    const front = await pairUp(app, images);
    assert.deepEqual([front.image, front.failed], [1, 2]);
    await app.line('front1 adds'); await app.line('front1 goes on');
    await app.finish();
    assert.equal(app.errors, 'actor Front did not finish its receives in time and keeps its old code\n');
  },
  async 'two actors wait for each other and give way'(app, images) {
    const front = await pairUp(app, images);
    assert.deepEqual([front.image, front.failed], [2, undefined]);
    await app.line('front2 adds');
    app.send('hold'); await app.line('front2 goes on');
    await app.finish();
    assert(!app.lines.includes('front1 goes on'));
    assert.equal(app.errors, 'actor Front changes its code late: receives cancelled=1 messages lost=0\n');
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
    // Workers that began with the image let go of their kept state in their next turn.
    while (await app.leases(id)) await new Promise((next) => setTimeout(next, 5));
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
  // The third add finds two items, as it would without an upgrade.
  async 'arrays move to other fields'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    app.send('add'); await app.line('v1 10004 22');
    const moved = await app.load(images.shelfMoved), order = await app.load(images.shelfOrder), more = await app.load(images.shelfMore);
    const { id: actor } = await app.actor('Shelf');
    const publish = async (image, from) => {
      await app.done(`publish ${actor} ${image} ${from}`, `ok generation=${from + 1}`);
      await app.adopted('Shelf', from + 1);
    };
    await publish(moved, 1);
    app.send('add'); await app.line('v3 10010 33');
    app.send('fail'); await app.line('on_start v3');
    app.send('add'); await app.line('v3 10020 44');
    await app.done(`rollback ${actor} 2`, 'ok generation=3');
    await app.adopted('Shelf', 3);
    app.send('add'); await app.line('v1 10035 55');
    await publish(order, 3);
    app.send('add'); await app.line('v1 10056 66');
    await publish(1, 4);
    app.send('fail'); await app.line('on_start v1');
    app.send('add'); await app.line('v1 10084 77');
    await publish(more, 5);
    app.send('add'); await app.line('v4 10120 7188');
    await app.done(`publish ${actor} ${order} 6`, 'error 2 INCOMPATIBLE'); // extra and notes would be lost
    await app.done(`unload ${moved}`, 'ok');
    app.send('add'); await app.line('v4 10165 7299');
    await app.finish();
  },
  // The block has moved all arrays when it fails.
  async 'a failed block keeps the arrays'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    app.send('add'); await app.line('v1 10004 22');
    const id = await app.load(images.shelfFails), { id: actor } = await app.actor('Shelf');
    await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
    app.send('add'); await app.line('v1 10010 33');
    assert.equal((await app.actor('Shelf')).failed, 2);
    await app.done(`unload ${id}`, 'ok');
    app.send('fail'); await app.line('on_start v1');
    app.send('add'); await app.line('v1 10020 44');
    await app.finish();
  },
  // The old code filled this store; the new code goes on with it.
  async 'a suspended receive replaces an array'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    const id = await app.load(images.shelf2), { id: actor } = await app.actor('Shelf');
    app.send('slow'); await app.line('v1 waits');
    await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
    app.send('add');
    await app.adopted('Shelf', 2);
    // The new code goes on with the array that the old receive put there.
    await app.line('v2 21120 22');
    assert.deepEqual(app.lines.slice(-3), ['v1 waits', 'v1 10100 11', 'v2 21120 22']);
    await app.done(`rollback ${actor} 2`, 'ok generation=3');
    await app.adopted('Shelf', 3);
    await app.done(`unload ${id}`, 'ok');
    app.send('add'); await app.line('v1 21225 33');
    await app.finish();
  },
  // The enum stores the address of the actor, which no image changes.
  async 'an enum in the state holds an ActorRef'(app, images) {
    app.send('x'); await app.line('hub1 nobody x');
    app.send('left'); app.send('a'); await app.line('log1 left hub1 L a');
    const next = await app.load(images.mesh2), route = await app.load(images.meshRoute), journal = await app.load(images.meshJournal);
    const { id: hub } = await app.actor('Hub');
    const publish = async (id, from) => {
      await app.done(`publish ${hub} ${id} ${from}`, `ok generation=${from + 1}`);
      await app.adopted('Hub', from + 1);
    };
    // A queued message brings another reference.
    for (const line of ['wait', 'right', 'b']) app.send(line);
    await app.line('hub1 waits');
    await publish(next, 1);
    await app.until('the queued message is lost', () => app.lines.find((line) => /^log1 right hub[12] R b$/.test(line)));
    const logs = (await app.ask('actors')).filter((line) => line.split(' ')[2] === 'Log').map((line) => line.split(' ')[1]);
    assert.equal(logs.length, 2);
    for (const log of logs) await app.done(`publish ${log} ${next} 1`, 'ok generation=2');
    app.send('c'); await app.line('log2 right hub2 R c');
    // Blocks move the reference to another enum and back.
    await publish(route, 2);
    app.send('d'); await app.line('log2 right hub3 R d');
    app.send('left'); app.send('fail'); app.send('e'); await app.line('log2 left hub3 L! e');
    await publish(next, 3);
    app.send('f'); await app.line('log2 left hub2 L f');
    await app.done(`publish ${hub} ${journal} 4`, 'error 2 INCOMPATIBLE');
    app.send('g'); await app.line('log2 left hub2 L g');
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
    const stays = { id: store, image: old, generation: 3, adopted: 3, previous: 0, queued: 0, failed: 3, kept: 1, changes: 0 };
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
  async 'a late receive is cancelled'(app, images) {
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    app.send('long'); await app.line('v1 waits'); await app.line('v1 helper waits'); // a task that has not begun has no cleanup
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    app.send('add');
    const after = await app.adopted('Store', 2);
    assert.deepEqual([after.image, after.failed], [id, undefined]);
    // What the cleanup wrote moves along, and the message that waited comes after it.
    await app.line('v2 none+ 10001 open calm low new 41');
    for (const line of ['v1 closing', 'v1 closed', 'v1 helper closed']) assert.equal(app.lines.filter((each) => each === line).length, 1, line);
    assert(!app.lines.includes('v1 wakes'));
    assert.match(app.errors, /^actor Store changes its code late: receives cancelled=1 messages lost=0\n$/);
    // In time, nothing is cancelled.
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    await app.adopted('Store', 3);
    app.send('show'); await app.line('v1 none+ 1000 open low');
    await app.finish();
    assert.equal(app.errors.split('\n').length, 2, app.errors);
  },
  async 'a cleanup that takes too long keeps the old code'(app, images) {
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    app.send('longer'); await app.line('v1 waits');
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    const kept = await app.adopted('Store', 2);
    assert.deepEqual([kept.image, kept.failed], [1, 2]);
    assert(app.lines.includes('v1 closing') && !app.lines.includes('v1 closed'));
    app.send('add'); await app.line('v1 none 1001 shut added1');
    await app.line('v1 closed');
    await app.done(`publish ${store} ${id} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Store', 3)).failed, undefined);
    app.send('show'); await app.line('v2 none+ 10010 shut loud1 added1 new 40');
    assert(!app.lines.includes('v1 wakes'));
    await app.finish();
    assert.equal(app.errors, 'actor Store changes its code late: receives cancelled=1 messages lost=0\nactor Store did not finish its receives in time and keeps its old code\n');
  },
  async 'a program ends while receives are cancelled'(app, images) {
    const id = await app.load(images.store2), { id: store } = await app.actor('Store');
    app.send('longer'); await app.line('v1 waits'); await app.line('v1 helper waits');
    await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
    await app.line('v1 closing');
    app.child.kill('SIGTERM');
    assert.equal(await app.exit, 143, app.errors);
    for (const line of ['v1 closing', 'v1 closed', 'v1 helper closed']) assert.equal(app.lines.filter((each) => each === line).length, 1, line);
    // The cleanup may already be late when the signal arrives.
    assert.match(app.errors, /^actor Store changes its code late: receives cancelled=1 messages lost=0\n(actor Store did not finish its receives in time and keeps its old code\n)?$/);
  },
  async 'cancelled receives under load'(app, images) { await cancelUnderLoad(app, images.store2); },
  async 'cancelled receives under load, in a pool of its own'(app, images) { await cancelUnderLoad(app, images.store2Own); },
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
    await hire(app, 50);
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
  // What both versions know runs on the new code, as the same variant with the
  // same payload. The old code goes on until the last message only it knows.
  async 'queued variants keep their meaning'(app, images) {
    const id = await app.load(images.deskVariants), { id: desk } = await app.actor('Desk');
    for (const line of ['wait', 'add', 'gone', 'quiet', 'bye', 'add', 'quiet', 'sale']) app.send(line);
    await app.line('desk1 waits');
    while ((await app.actor('Desk')).queued < 7) await new Promise((next) => setTimeout(next, 5));
    await app.done(`publish ${desk} ${id} 1`, 'ok generation=2');
    // The new code does not know this message, so its sender is told now.
    app.send('late');
    await app.line('main CLOSED: actor Desk does not take this version of the message');
    assert.equal((await app.actor('Desk')).adopted, 1);
    assert.equal((await app.adopted('Desk', 2)).failed, undefined);
    await app.line('till1 sale 5/2');
    app.send('add'); app.send('wait'); await app.line('desk2 wakes');
    assert.deepEqual(app.lines.filter((line) => line.startsWith('desk')),
      ['desk1 waits', 'desk1 wakes', 'desk1 add 7!', 'desk1 old gone', 'desk1 quiet', 'desk1 old bye',
        'desk2 add 7!', 'desk2 quiet', 'desk2 add 7!', 'desk2 waits', 'desk2 wakes']);
    await app.finish();
  },
  async 'a changed variant ends on the old code'(app, images) {
    let generation = 1;
    const { id: desk } = await app.actor('Desk');
    for (const [name, expected] of [
      ['deskPayload', ['desk1 waits', 'desk1 wakes', 'desk1 quiet', 'desk1 add 7!', 'desk2 quiet']],
      ['deskName', ['desk1 waits', 'desk1 wakes', 'desk1 quiet', 'desk1 add 7!', 'desk1 quiet']]]) {
      const id = await app.load(images[name]), from = app.lines.length;
      for (const line of ['wait', 'quiet', 'add', 'quiet']) app.send(line);
      while ((await app.actor('Desk')).queued < 3) await new Promise((next) => setTimeout(next, 5));
      await app.done(`publish ${desk} ${id} ${generation}`, `ok generation=${++generation}`);
      assert.equal((await app.adopted('Desk', generation)).failed, undefined);
      await app.until('messages are missing', () => app.lines.length >= from + expected.length);
      assert.deepEqual(app.lines.slice(from), expected, name);
      await app.done(`publish ${desk} 1 ${generation}`, `ok generation=${++generation}`);
      await app.adopted('Desk', generation);
      await app.done(`unload ${id}`, 'ok');
    }
    await app.finish();
  },
  async 'a changed nested type ends on the old code'(app, images) {
    let deskAt = 1, tillAt = 1;
    const { id: desk } = await app.actor('Desk'), { id: till } = await app.actor('Till');
    const closed = 'CLOSED: actor Till does not take this version of the message';
    for (const [name, told] of [['tillField', '5/2'], ['tillType', '5/yes'], ['tillOrder', '2/5'], ['tillClass', '5/2']]) {
      const id = await app.load(images[name]), from = app.lines.length;
      const seen = async (...expected) => {
        await app.until('lines are missing', () => app.lines.length >= from + expected.length);
        assert.deepEqual(app.lines.slice(from), expected, name);
      };
      for (const line of ['slow sale', 'sale', 'sale']) app.send(line);
      while ((await app.actor('Till')).queued < 2) await new Promise((next) => setTimeout(next, 5));
      await app.done(`publish ${desk} ${id} ${deskAt}`, `ok generation=${++deskAt}`);
      await app.adopted('Desk', deskAt);
      await app.done(`publish ${till} ${id} ${tillAt}`, `ok generation=${++tillAt}`);
      // The new desk writes what the till reads only after its switch.
      app.send('sale');
      const early = ['till1 waits', 'desk2 FULL: actor Till does not take this message yet', 'till1 slow 5/2', 'till1 sale 5/2', 'till1 sale 5/2'];
      await seen(...early);
      assert.equal((await app.adopted('Till', tillAt)).failed, undefined);
      app.send('sale');
      await seen(...early, `till2 sale ${told}`);
      await app.done(`publish ${desk} 1 ${deskAt}`, `ok generation=${++deskAt}`);
      await app.adopted('Desk', deskAt);
      app.send('sale');
      await seen(...early, `till2 sale ${told}`, `desk1 ${closed}`);
      await app.done(`publish ${till} 1 ${tillAt}`, `ok generation=${++tillAt}`);
      await app.adopted('Till', tillAt);
      await app.done(`unload ${id}`, 'ok');
    }
    await app.finish();
  },
  async 'old mail that takes too long keeps the old code'(app, images) {
    const id = await app.load(images.deskVariants), { id: desk } = await app.actor('Desk');
    app.send('long'); await app.line('desk1 waits');
    for (const line of ['gone', 'add']) app.send(line);
    while ((await app.actor('Desk')).queued < 2) await new Promise((next) => setTimeout(next, 5));
    await app.done(`publish ${desk} ${id} 1`, 'ok generation=2');
    const kept = await app.adopted('Desk', 2);
    assert.deepEqual([kept.image, kept.failed], [1, 2]);
    assert(!app.lines.includes('desk1 wakes'));
    app.send('later'); await app.line('desk1 old later');
    assert.deepEqual(app.lines.filter((line) => line.startsWith('desk')), ['desk1 waits', 'desk1 wakes', 'desk1 old gone', 'desk1 add 7!', 'desk1 old later']);
    assert.equal(await app.leases(id), 0);
    await app.done(`publish ${desk} ${id} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Desk', 3)).failed, undefined);
    app.send('add'); await app.line('desk2 add 7!');
    await app.finish();
  },
  async 'late old mail is given up'(app, images) {
    const id = await app.load(images.deskVariants), { id: desk } = await app.actor('Desk');
    app.send('long'); await app.line('desk1 waits');
    for (const line of ['gone', 'add', 'gone too']) app.send(line);
    while ((await app.actor('Desk')).queued < 3) await new Promise((next) => setTimeout(next, 5));
    await app.done(`publish ${desk} ${id} 1`, 'ok generation=2');
    const after = await app.adopted('Desk', 2);
    assert.deepEqual([after.image, after.failed], [id, undefined]);
    await app.line('desk2 add 7!');
    assert.deepEqual(app.lines.filter((line) => line.startsWith('desk')), ['desk1 waits', 'desk2 add 7!']);
    await app.finish();
    assert.equal(app.errors, late('Desk', 1, 0) + late('Desk', 0, 2));
  },
  async 'late old mail is given up when the state has moved'(app, images) {
    const { id, after } = await lateDesk(app, images.deskMore, 'long');
    assert.deepEqual([after.image, after.failed], [id, undefined]);
    await app.line('desk2 add 7!');
    assert.deepEqual(deskLines(app), ['desk1 waits', 'desk1 closing', 'desk1 closed', 'desk2 add 7!']);
    await app.finish();
    assert.equal(app.errors, late('Desk', 1, 0) + late('Desk', 0, 2));
  },
  // An actor that stays on the code that can read a message keeps the message.
  async 'a cleanup that takes too long loses no old mail'(app, images) {
    const { desk, after } = await lateDesk(app, images.deskExtra, 'longer');
    assert.deepEqual([after.image, after.failed], [1, 2]);
    await app.line('desk1 old gone too');
    assert.deepEqual(deskLines(app), ['desk1 waits', 'desk1 closing', 'desk1 closed', 'desk1 old gone', 'desk1 add 7!', 'desk1 old gone too']);
    await app.done(`publish ${desk} ${await app.load(images.deskMore)} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Desk', 3)).failed, undefined);
    app.send('add'); await app.line('desk2 add 7!');
    await app.finish();
    assert.equal(app.errors, late('Desk', 1, 0) + 'actor Desk did not finish its receives in time and keeps its old code\n');
  },
  async 'a migration that fails after a cancel loses no old mail'(app, images) {
    const { after } = await lateDesk(app, images.deskFails, 'long');
    assert.deepEqual([after.image, after.failed], [1, 2]);
    await app.line('desk1 old gone too');
    assert.deepEqual(deskLines(app), ['desk1 waits', 'desk1 closing', 'desk1 closed', 'desk1 old gone', 'desk1 add 7!', 'desk1 old gone too']);
    await app.finish();
    assert.equal(app.errors, late('Desk', 1, 0) + 'actor Desk could not migrate its state and keeps its old code\n');
  },
  async 'old mail of a turn that fails holds nobody up'(app, images) {
    const after = await failingSale(app, images);
    assert.deepEqual([after.image, after.failed], [2, undefined]);
  },
  async 'late old mail of a turn that fails is not lost mail'(app, images) {
    const after = await failingSale(app, images);
    // How long the turn takes decides whether the till changes.
    assert.equal(app.errors.includes('did not finish its receives in time'), after.image === 1, app.errors);
  },
  // The till has accepted the message, and waits for it also when the time is over.
  // How long the turn takes decides whether the till changes.
  async 'late old mail of a running turn is handled or reported'(app, images) {
    const id = await app.load(images.tillField), { id: till } = await app.actor('Till');
    app.send('busy sale'); await app.line('desk1 is busy');
    await app.done(`publish ${till} ${id} 1`, 'ok generation=2');
    const after = await app.adopted('Till', 2);
    if (after.image === id) assert(app.lines.some((line) => line.startsWith('desk1 is done')), 'the till did not wait for the turn');
    await app.until('the turn does not end', () => app.lines.some((line) => line.startsWith('desk1 is done')));
    if (after.image === 1) await app.line('till1 busy 5/2');
    await app.finish();
    assert.equal(app.errors, after.image === id ? late('Till', 0, 1) : 'actor Till did not finish its receives in time and keeps its old code\n');
    assert.equal(app.lines.filter((line) => line.startsWith('till')).length, after.image === id ? 0 : 1);
  },
  async 'a rollback takes the way of an upgrade'(app, images) {
    const id = await app.load(images.deskVariants), { id: desk } = await app.actor('Desk');
    app.send('wait'); await app.line('desk1 waits');
    for (const line of ['gone', 'add']) app.send(line);
    while ((await app.actor('Desk')).queued < 2) await new Promise((next) => setTimeout(next, 5));
    await app.done(`publish ${desk} ${id} 1`, 'ok generation=2');
    // Taken back before the old mail ended: the actor never left its code.
    await app.done(`rollback ${desk} 2`, 'ok generation=3');
    await app.line('desk1 add 7!');
    app.send('more'); await app.line('desk1 old more');
    await app.done(`publish ${desk} ${id} 3`, 'ok generation=4');
    await app.adopted('Desk', 4);
    // The new code has to have begun: a message that still waits goes to the old one.
    app.send('wait'); await app.line('desk2 waits');
    for (const line of ['add', 'quiet']) app.send(line);
    while ((await app.actor('Desk')).queued < 2) await new Promise((next) => setTimeout(next, 5));
    await app.done(`rollback ${desk} 4`, 'ok generation=5');
    await app.line('desk1 quiet');
    assert.deepEqual(app.lines.filter((line) => line.startsWith('desk')).slice(-4), ['desk2 waits', 'desk2 wakes', 'desk1 add 7!', 'desk1 quiet']);
    await app.finish();
  },
  // Every message runs once and in order, or its sender is told.
  async 'other messages under load'(app, images) {
    const id = await app.load(images.deskVariants), { id: desk } = await app.actor('Desk');
    const names = [];
    for (let round = 0; round < 30; ++round) {
      for (let i = 0; i < 10; ++i) {
        app.send(i % 3 ? 'add' : `m${round}.${i}`);
        if (i % 3 === 0) names.push(`m${round}.${i}`);
      }
      await app.done(`publish ${desk} ${round % 2 ? 1 : id} ${round + 1}`, `ok generation=${round + 2}`);
      if (round % 3 === 0) assert.equal((await app.adopted('Desk', round + 2)).failed, undefined);
    }
    const adds = () => app.lines.filter((line) => /^desk[12] add 7!$/.test(line)).length;
    const told = () => app.lines.filter((line) => line.startsWith('main ')).length;
    const old = () => app.lines.filter((line) => line.startsWith('desk1 old ')).map((line) => line.slice(10));
    await app.until('messages were lost', () => adds() >= 180 && old().length + told() >= names.length);
    await app.finish();
    assert.equal(adds(), 180);
    assert.equal(old().length + told(), names.length);
    assert.deepEqual(old(), names.filter((name) => old().includes(name)));
    assert(old().length > 10, `${old().length} old messages`);
  },
  // The till has accepted the message but does not have it yet, so it waits.
  async 'a send of a running turn counts as old mail'(app, images) {
    const id = await app.load(images.tillField), { id: till } = await app.actor('Till');
    app.send('busy sale'); await app.line('desk1 is busy');
    await app.done(`publish ${till} ${id} 1`, 'ok generation=2');
    assert.equal((await app.actor('Till')).adopted, 1);
    assert(!app.lines.some((line) => line.startsWith('desk1 is done')), 'the turn ended too early to test this');
    await app.line('till1 busy 5/2');
    assert.equal((await app.adopted('Till', 2)).failed, undefined);
    await app.finish();
  },
  // The desk sends to the till while the till changes what it reads.
  async 'sends of a running turn under load'(app, images) {
    const id = await app.load(images.tillField), { id: till } = await app.actor('Till');
    let sent = 0;
    for (let round = 0; round < 60; ++round) {
      for (let i = 0; i < 20; ++i, ++sent) app.send('sale');
      await app.done(`publish ${till} ${round % 2 ? 1 : id} ${round + 1}`, `ok generation=${round + 2}`);
      if (round % 4 === 0) assert.equal((await app.adopted('Till', round + 2)).failed, undefined);
    }
    const sold = () => app.lines.filter((line) => line === 'till1 sale 5/2').length;
    const told = () => app.lines.filter((line) => /^desk1 (CLOSED|FULL): /.test(line)).length;
    await app.until('messages were lost', () => sold() + told() >= sent);
    await app.finish();
    assert.equal(sold() + told(), sent);
    assert(sold() > 20 && told() > 20, `${sold()} sold, ${told()} refused`);
  },
  // Each step waits for receives of the new code. New workers bring them.
  async 'a healthy canary goes to everyone'(app, images) {
    await hire(app, 100);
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
    await hire(app, 100);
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
    await hire(app, 100);
    await app.done(`canary 1 ${id} 5000,10000 1 200 0 7 3 Worker`, 'ok generation=4');
    const end = await canary(app);
    assert.deepEqual(end, { phase: 'rolled-back', step: '1/2', share: 5000, samples: 0, failures: 0, stable: 1, candidate: id, generation: 5 });
    assert((await workerImages(app)).every((image) => image === 1));
    await app.finish();
  },
  async 'a failed migration ends a canary'(app, images) {
    await hire(app, 100);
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
    await hire(app, 50);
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
  async 'a thread that nobody waits for keeps its code'(app, images) {
    app.send('work'); await app.line('v1 kept 7');
    const id = await app.load(images.threads2), { id: worker } = await app.actor('Worker');
    await app.done(`publish ${worker} ${id} 1`, 'ok generation=2');
    await app.adopted('Worker', 2);
    app.send('work'); await app.line('v2 kept 14');
    app.send('leave'); await app.line('v2 started');
    await app.done(`rollback ${worker} 2`, 'ok generation=3');
    await app.adopted('Worker', 3);
    app.send('work'); await app.line('v1 kept 21');
    assert.equal(await app.leases(id), 1, 'the thread holds the image');
    await app.done(`unload ${id}`, 'error 4 BUSY');
    while (await app.leases(id)) await new Promise((next) => setTimeout(next, 20));
    await app.done(`unload ${id}`, 'ok');
    app.send('work'); await app.line('v1 kept 28');
    await app.finish();
  },
  // A receive and its tasks end on the code they started on, and so does the
  // cleanup of a task that the end of its receive cancels. New code waits for it.
  async 'the tasks of a receive keep its code'(app, images) {
    const id = await app.load(images.threads2), { id: worker } = await app.actor('Worker');
    await app.done(`publish ${worker} ${id} 1`, 'ok generation=2');
    await app.adopted('Worker', 2);
    app.send('tasks'); await app.line('v2 task waits');
    await app.done(`rollback ${worker} 2`, 'ok generation=3');
    app.send('work');
    assert.equal(await app.leases(id), 4, 'the actor, its receive and its two tasks hold the image');
    await app.done(`unload ${id}`, 'error 4 BUSY');
    await app.adopted('Worker', 3);
    await app.line('v1 kept 7');
    assert.deepEqual(app.lines.slice(app.lines.indexOf('v2 task waits')), ['v2 task waits', 'v2 task wakes', 'v2 tasks gave 5', 'v2 cleanup', 'v2 cleaned', 'v1 kept 7']);
    while (await app.leases(id)) await new Promise((next) => setTimeout(next, 5));
    await app.done(`unload ${id}`, 'ok');
    app.send('tasks'); await app.line('v1 cleanup');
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
  const [carefulBinary, ownBinary] = await Promise.all([program('careful', careful), program('own', ownPool(careful))]);
  const carefulDeskBinary = await program('careful-desk', deskCareful);
  const deskPanicsBinary = await program('desk-panics', deskPanics);
  const [fleetBinary, storeBinary, shelfBinary, deskBinary, threadBinary, meshBinary, pairBinary] = await Promise.all([program('fleet', fleet), program('store', storeV1), program('shelf', shelf), program('desk', desk), program('threads', threads), program('mesh', mesh), program('pair', pair)]);
  const images = {};
  await Promise.all(Object.entries({
    v2, ...refused, ...mailVersions, ...deskStates, ...adapted, ...shelves, ...shelfFields, shelfMoved: shelfMoved(shelf), shelfFails: change(shelfMoved(shelf), ['    s.titles = take! old.names;\n', '    s.titles = take! old.names;\n    s.extra = Integer.div_trunc(1, 1 - 1);\n']), ...meshVersions, store1: storeV1, store2: storeV2, store2Own: ownPool(storeV2), storeGrows, storeTwice,
    fleetBoth: migrating('upgrade from (int jobs) as |old, s| -> { s.ended = old.jobs; }\n  downgrade to (int jobs) as |cur, s| -> { s.jobs = cur.ended; }'),
    fleetOneWay: migrating('upgrade from (int jobs) as |old, s| -> { s.ended = old.jobs; }'),
    fleetFails: migrating('upgrade from (int jobs) as |old, s| -> { s.ended = Integer.div_trunc(1, old.jobs - 1); }'),
    threads2: change(threads, ['v1', 'v2']),
    pair2: change(pair, ['front1', 'front2'], ['back1', 'back2']),
    shelf2: change(shelf, ['v1', 'v2'], ['item.hit(1);', 'item.hit(10);']),
    fleetFailsBoth: migrating('upgrade from (int jobs) as |old, s| -> { s.ended = Integer.div_trunc(1, old.jobs - 1); }\n  downgrade to (int jobs) as |cur, s| -> { s.jobs = cur.ended; }'),
    fleetPanics: change(fleet, ['stdio.println("v1 worker " + to_string(mail.value) + " job " + to_string(jobs));',
      'stdio.println("v2 worker " + to_string(mail.value) + " job " + to_string(jobs));\n    if jobs > 0 do panic! new Error("asked to fail"); fi']),
    fleet2: change(fleet, ['"v1 worker', '"v2 worker']),
    fleetState: change(fleet, ['let int jobs = 0;', 'let int jobs = 0; let bool busy = false;']),
  }).map(async ([name, source]) => { images[name] = await image(name, source); }));
  const text = join(work, 'text.image');
  writeFileSync(text, 'not a shared object');
  images.text = { path: text, sha256: createHash('sha256').update('not a shared object').digest('hex') };
  const carriers = option('carriers', '1,2,8').split(','), rounds = Number(option('rounds', '2'));
  const only = option('only', '');
  const cases = carriers.flatMap((count) => Array.from({ length: rounds }, () => Object.keys(scenarios).filter((name) => name.includes(only)).map((name) => [name, count])).flat());
  const [part, parts] = option('part', '1/1').split('/').map(Number); // --part 2/3: every third run, from the second
  cases.splice(0, Infinity, ...cases.filter((_, at) => at % parts === part - 1));
  const total = cases.length, failures = [];
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let next; (next = cases.shift());) {
      const [name, count] = next, app = new Running(name.endsWith('a pool of its own') ? ownBinary : carefuls.has(name) ? carefulBinary : carefulDesks.has(name) ? carefulDeskBinary : failingDesks.has(name) ? deskPanicsBinary : fleets.has(name) ? fleetBinary : stores.has(name) ? storeBinary : shelfRuns.has(name) ? shelfBinary : desks.has(name) ? deskBinary : threadRuns.has(name) ? threadBinary : meshRuns.has(name) ? meshBinary : pairRuns.has(name) ? pairBinary : binary,
        count, launch[name]);
      try {
        await app.line('ready');
        await scenarios[name](app, images);
      } catch (error) {
        app.child.kill('SIGKILL');
        failures.push(`${name} on ${count} carriers: ${error.message}\n${app.lines.slice(-20).join('\n')}\n${app.errors}`);
      }
    }
  }));
  if (failures.length) throw new Error(`${failures.length} of ${total} runs failed\n\n${failures.join('\n\n')}`);
  console.log(`ATTO_GENERAL_ACTOR_UPGRADE_PASS runs=${total} scenarios=${Object.keys(scenarios).length} carriers=${carriers} sanitized=${sanitize}`);
} catch (error) {
  console.error(error.stderr?.toString() || error.stack);
  process.exitCode = 1;
} finally {
  if (option('keep')) console.error(`kept ${work}`);
  else rmSync(work, { recursive: true });
}
process.exit();
