#!/usr/bin/env node
// What an actor keeps of its past while an upgrade is on trial, and how it goes
// back (atto-spec chapter 27, section 3.5). Takes the options of
// general_actor_upgrade_v1.mjs.
import assert from 'node:assert/strict';
import { readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { change, image, option, program, root, Running, sanitize, shelfMoved, work } from './general_actor_harness_v1.mjs';

const fixture = (name) => readFileSync(join(root, 'tests/fixtures/general-actor-upgrade-v1', `${name}.atto`), 'utf8');
const store1 = fixture('store-v1'), store2 = fixture('store-v2'), shelf = fixture('shelf'), desk = fixture('desk-v1');
const receive = '    do match mail.value over\n      on Add { by } -> {\n        self.handle_state(critical-write |s| -> {';
// Fails on every message while the condition holds.
const fails = (field, condition) => [receive, `    val sum = self.handle_state(critical-read |s| -> s.${field});\n    if ${condition} do panic! new Error("bad state"); fi\n${receive}`];
const up = 's.total = old.count * 10 + Integer.div_trunc(0, old.count - 13);';
const down = 's.count = Integer.div_trunc(cur.total, 10) + Integer.div_trunc(0, cur.total - 77);';
const noFail = [['Fail, Show', 'Show'], ['      on Fail -> { panic! new Error("asked to fail"); }\n', '']];
const sendsFail = ['    elif text eq "fail" do store.send(Step.Fail);\n', ''];
const sources = {
  store2,
  // The migration computes a wrong total without failing, and no message gets past it.
  wrong: change(store2, [up, 's.total = 0 - old.count - 1;'], fails('total', 'sum < 0')),
  // Works until its total is 73, or 77, whose way back fails.
  until73: change(store2, fails('total', 'sum == 73')),
  until77: change(store2, fails('total', 'sum == 77')),
  // The same, but what it carries back is a count that strict cannot run on.
  wrongBack: change(store2, fails('total', 'sum == 73'), [down, 's.count = 0 - cur.total;']),
  strict: change(store1, fails('count', 'sum < 0')),
  // Without its way back.
  oneWay: change(store2, [store2.slice(store2.indexOf('  downgrade to'), store2.indexOf('  init(')), '']),
  // Its start hook waits, and then fails.
  slowStart: change(store2, ['on_start(): void { stdio.println("on_start v2"); }',
    'susp on_start(): void { await process.sleep_async(3000); panic! new Error("no start"); }']),
  // A failure that lets a waiting receive clean up, which counts in the state.
  cleans: change(store2, ['on Fail -> { panic! new Error("asked to fail"); }', 'on Fail -> { throw! new Error("asked to fail"); }'],
    ['on Slow { ms } -> { await process.sleep_async(ms); }', `on Slow { ms } -> {
        try { await process.sleep_async(600000 + ms); }
        finally { await process.sleep_async(5); self.handle_state(critical-write |s| -> { set s.total <- s.total + 10; }); }
      }`]),
  // Its start hook fails while a task of it waits.
  startWaits: change(store2, ['on_start(): void { stdio.println("on_start v2"); }', `susp on_start(): void {
    val waits = task<int> { try { await process.sleep_async(600000); } finally { stdio.println("cleaned up"); } return 1; };
    await process.sleep_async(20);
    throw! new Error("no start");
  }`]),
  // Its start hook waits, and then works.
  restsFirst: change(store2, ['on_start(): void { stdio.println("on_start v2"); }', 'susp on_start(): void { await process.sleep_async(1000); }']),
  newer: change(store2, ['"v2 ', '"v3 '], ['on_start v2', 'on_start v3']),
  badStart: change(store2, ['stdio.println("on_start v2");', 'panic! new Error("no start");']),
  // Only the code differs, and it spoils the count.
  spoils: change(store1, ['set s.count <- s.count + by;', 'set s.count <- 0 - 5;'], ['"v1 ', '"v3 ']),
  // Without Fail, which a store that waits for a newer version may still have to read.
  newerNoFail: change(store2, ...noFail, ['"v2 ', '"v3 ']),
  spoilsNoFail: change(store1, ...noFail, sendsFail, ['set s.count <- s.count + by;', 'set s.count <- 0 - 5;'], ['"v1 ', '"v3 ']),
  shelf2: change(shelf, ['v1', 'v2'], ['item.hit(1);', 'item.hit(10);']),
  shelf3: shelfMoved(shelf),
  // Tills that take another Entry, and fail on each.
  tills: change(desk, ['desk1', 'desk2'], ['pub val int scale;', 'pub val bool scale;'], ['to_string(mail.value.cost.scale)', '(mail.value.cost.scale ? "yes" : "no")'],
    ['new Money(5, 2)', 'new Money(5, true)'], ['    stdio.println(line);', '    panic! new Error(line);']),
  // Tills that take another Entry, and have a state that they never change.
  tillsState: change(desk, ['desk1', 'desk2'], ['till1', 'till2'], ['pub val int scale;', 'pub val bool scale;'], ['to_string(mail.value.cost.scale)', '(mail.value.cost.scale ? "yes" : "no")'],
    ['new Money(5, 2)', 'new Money(5, true)'], ['define serial actor Till as\n', 'define serial actor Till as\n  state { let int seen = 0; }\n'], ['ms: 400, text: "slow"', 'ms: 2500, text: "slow"']),
};
const back = 'went back to its code and state from before the upgrade';
const count = (text, part) => text.split(part).length - 1;
async function seven(app) { for (let i = 0; i < 7; ++i) app.send('add'); await app.line('v1 none 7 shut added1'); }
// Seven adds, and then the image in place of version 1.
async function moved(app, source) {
  await seven(app);
  const id = await app.load(source), { id: store } = await app.actor('Store');
  await app.done(`publish ${store} ${id} 1`, 'ok generation=2');
  const actor = await app.adopted('Store', 2);
  assert.equal(actor.failed, undefined);
  return { id, store, actor };
}
const errors = (app, text) => app.until(`no error "${text}"`, () => app.errors.includes(text));
// The next line that the store prints after `from` lines.
const next = (app, from) => app.until('the store says nothing', () => app.lines.slice(from).find((line) => /^v\d /.test(line)));
// The log prints them, so a line can come after one that the store printed later. Wait for the last before `show`.
// A store that fails on its next four messages, of which the newer version reads
// none, and then has a fifth of them left.
async function failsFor(app, store, newer) {
  app.send('fail'); await errors(app, 'actor Store restarted after a failure');
  for (let i = 0; i < 4; ++i) app.send('fail');
  app.send('show');
  while ((await app.actor('Store')).queued < 5) await new Promise((done) => setTimeout(done, 5));
  await app.done(`publish ${store} ${newer} 2`, 'ok generation=3');
}
async function show(app, command = 'show') { const from = app.lines.length; app.send(command); return next(app, from); }

const scenarios = {
  // The blocks turn "none" into "none+"; the kept state is exactly the old one.
  async 'a rollback before any change is exact'(app, images) {
    const { id, store, actor } = await moved(app, images.store2);
    assert.deepEqual([actor.kept, actor.changes], [1, 0]);
    assert.equal(await show(app), 'v2 none+ 70 shut loud1 added1 new 40');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Store', 3)).kept, undefined);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.done(`unload ${id}`, 'ok');
    await app.finish();
    assert(!app.errors.includes('lost'), app.errors);
  },
  async 'a rollback carries later changes back'(app, images) {
    const { store } = await moved(app, images.store2);
    assert.equal(await show(app, 'add13'), 'v2 none+ 83 shut loud1 added1 new 41');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    const actor = await app.adopted('Store', 3);
    assert.deepEqual([actor.kept, actor.changes], [1, 1], 'kept until version 1 has proven itself again');
    assert.equal(await show(app), 'v1 none+ 8 shut added1');
    await app.finish();
  },
  async 'a wrong migration is undone by a rollback'(app, images) {
    const { store } = await moved(app, images.wrong);
    app.send('show'); await app.line('on_start v2');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    await app.adopted('Store', 3);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
  },
  async 'a wrong migration is undone by a canary'(app, images) {
    await seven(app);
    const id = await app.load(images.wrong);
    await app.done(`canary 1 ${id} 10000 1000 60000 0 7 0 Store`, 'ok generation=1');
    await app.adopted('Store', 2);
    app.send('show'); await app.adopted('Store', 3);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
  },
  // Nobody is there to take the version back. Then version 1 has to live on its
  // own merits: it fails four times as well, and that is the end.
  async 'code that fails for good goes back by itself'(app, images) {
    await moved(app, images.wrong);
    for (let i = 0; i < 4; ++i) app.send('show');
    await errors(app, back);
    const starts = () => app.lines.filter((line) => line.startsWith('on_start'));
    await app.until('version 1 does not start', () => starts().length >= 5); // printed on another stream
    assert.deepEqual(starts(), ['on_start v1', 'on_start v2', 'on_start v2', 'on_start v2', 'on_start v1']);
    const actor = await app.actor('Store');
    assert.deepEqual([actor.image, actor.failed, actor.adopted, actor.previous, actor.kept], [1, 3, 3, 0, undefined]);
    assert.equal(await show(app, 'add'), 'v1 none 8 open added1');
    for (let i = 0; i < 4; ++i) app.send('fail');
    await errors(app, 'actor Store ended after a failure');
    app.send('end'); await app.exit;
    assert.equal(count(app.errors, 'went back'), 1);
  },
  async 'failing code first carries its changes back'(app, images) {
    await moved(app, images.until73);
    for (let i = 0; i < 3; ++i) app.send('add');
    for (let i = 0; i < 4; ++i) app.send('show');
    await errors(app, 'goes back to its code from before the upgrade');
    await app.line('v2 none+ 73 shut loud1 added1 new 43');
    assert.equal(await show(app), 'v1 none+ 7 shut added1');
    assert(!app.errors.includes('lost'), app.errors);
    const actor = await app.actor('Store');
    assert.deepEqual([actor.kept, actor.changes], [1, 3]);
    await app.finish();
  },
  async 'changes that cannot be carried back are lost aloud'(app, images) {
    await moved(app, images.until77);
    for (let i = 0; i < 7; ++i) app.send('add');
    for (let i = 0; i < 4; ++i) app.send('show');
    await errors(app, `${back}, and 7 later changes of its state are lost`);
    await app.line('v2 none+ 77 shut loud1 added1 new 47');
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
  },
  // Version 1 is strict here. It gets a count it cannot run on, and then its own.
  async 'a state that was carried back wrongly gives way to the kept one'(app, images) {
    const strict = await app.load(images.strict), id = await app.load(images.wrongBack), { id: store } = await app.actor('Store');
    await app.done(`publish ${store} ${strict} 1`, 'ok generation=2');
    await app.adopted('Store', 2);
    await app.done(`accept ${store} 2`, 'ok');
    while ((await app.actor('Store')).kept) await new Promise((done) => setTimeout(done, 5));
    await seven(app);
    await app.done(`publish ${store} ${id} 2`, 'ok generation=3');
    await app.adopted('Store', 3);
    for (let i = 0; i < 3; ++i) app.send('add');
    for (let i = 0; i < 8; ++i) app.send('show');
    await errors(app, `${back}, and 3 later changes of its state are lost`);
    await app.line('v2 none+ 73 shut loud1 added1 new 43');
    assert.equal(await show(app), 'v1 none 7 shut added1');
    assert.equal((await app.actor('Store')).image, strict);
    await app.finish();
  },
  async 'a start hook that fails goes back'(app, images) {
    await moved(app, images.badStart);
    app.send('fail');
    await errors(app, back);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
    assert(app.errors.includes('actor Store failed to start'), app.errors);
  },
  // The version that an operator has chosen meanwhile comes before the earlier one.
  async 'failing code makes way for a newer version'(app, images) {
    const { store } = await moved(app, images.slowStart), newer = await app.load(images.newer);
    app.send('fail'); await errors(app, 'actor Store restarted after a failure');
    await app.done(`publish ${store} ${newer} 2`, 'ok generation=3');
    const actor = await app.adopted('Store', 3);
    assert.deepEqual([actor.image, actor.failed, actor.kept], [newer, undefined, 1]);
    assert.equal(await show(app), 'v3 none+ 70 shut loud1 added1 new 40');
    await app.finish();
    assert(app.errors.includes('actor Store goes on with the version that was published meanwhile, because its code failed'), app.errors);
    assert(!app.errors.includes('went back'), app.errors);
  },
  async 'failing code makes way for a newer version with other state'(app, images) {
    const { store } = await moved(app, images.slowStart), newer = await app.load(images.spoils);
    app.send('fail'); await errors(app, 'actor Store restarted after a failure');
    await app.done(`publish ${store} ${newer} 2`, 'ok generation=3');
    assert.equal((await app.adopted('Store', 3)).image, newer);
    assert.equal(await show(app), 'v3 none+ 7 shut added1');
    await app.finish();
  },
  async 'a newer version that cannot take the state does not stop the way back'(app, images) {
    const { store } = await moved(app, images.slowStart), newer = await app.load(images.spoils);
    for (let i = 0; i < 7; ++i) app.send('add');
    await app.line('v2 none+ 77 shut loud1 added1 new 47');
    app.send('fail'); await errors(app, 'actor Store restarted after a failure');
    await app.done(`publish ${store} ${newer} 2`, 'ok generation=3');
    await errors(app, `${back}, and 7 later changes of its state are lost`);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
    assert(app.errors.includes('actor Store could not migrate its state and keeps its old code'), app.errors);
  },
  // It has failed for good after four failures, and goes back at the fifth.
  async 'a newer version that cannot take the state costs no mail and no more tries'(app, images) {
    const { store } = await moved(app, images.restsFirst), newer = await app.load(images.spoilsNoFail);
    for (let i = 0; i < 7; ++i) app.send('add');
    await app.line('v2 none+ 77 shut loud1 added1 new 47');
    await failsFor(app, store, newer);
    await errors(app, `${back}, and 7 later changes of its state are lost`);
    const same = 'v1 none 7 shut added1'; // as it printed before the upgrade
    await app.until('version 1 says nothing', () => app.lines.filter((line) => line === same).length === 2);
    await app.finish();
    assert(app.errors.includes('actor Store could not migrate its state and keeps its old code'), app.errors);
    assert.equal(count(app.errors, 'restarted after a failure'), 3, app.errors);
    assert(!app.errors.includes('cannot read'), app.errors);
  },
  async 'a newer version loses only the mail that it cannot read'(app, images) {
    const { store } = await moved(app, images.restsFirst), newer = await app.load(images.newerNoFail);
    await failsFor(app, store, newer);
    await app.line('v3 none+ 70 shut loud1 added1 new 40');
    await app.finish();
    assert(app.errors.includes('actor Store lost 1 message that its newer code cannot read'), app.errors);
    assert.equal(count(app.errors, 'restarted after a failure'), 3, app.errors);
    assert(!app.errors.includes('went back'), app.errors);
  },
  async 'cleanup runs before failing code goes back'(app, images) {
    await moved(app, images.cleans);
    for (let i = 0; i < 4; ++i) { app.send('slow'); app.send('fail'); }
    await errors(app, 'actor Store goes back to its code from before the upgrade');
    assert.equal(await show(app), 'v1 none+ 11 shut added1');
    await app.finish();
    assert.equal(count(app.errors, 'restarted after a failure'), 3);
    assert(!app.errors.includes('lost'), app.errors);
  },
  async 'a start hook that fails with a task goes back'(app, images) {
    await moved(app, images.startWaits);
    app.send('fail'); await errors(app, 'actor Store failed to start');
    await errors(app, back);
    await app.line('cleaned up');
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
  },
  // The actor may not have had its turn yet, in which it lets go of the kept state.
  async 'there is no way back after an accept'(app, images) {
    const { id, store } = await moved(app, images.oneWay);
    app.child.stdio[3].write(`accept ${store} 2\nrollback ${store} 2\n`);
    await app.until('no answers', () => app.answers.length >= 2);
    assert.deepEqual(app.answers.splice(0, 2), ['ok', 'error 9 ROLLBACK_UNAVAILABLE']);
    const actor = await app.actor('Store');
    assert.deepEqual([actor.image, actor.generation, actor.failed], [id, 2, undefined]);
    assert.equal(await show(app), 'v2 none+ 70 shut loud1 added1 new 40');
    await app.finish();
  },
  // An operator loses changes only by name: healthy code keeps running otherwise.
  async 'an operator must accept a loss'(app, images) {
    const { id, store } = await moved(app, images.store2);
    for (let i = 0; i < 7; ++i) app.send('add');
    await app.line('v2 none+ 77 shut loud1 added1 new 47');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    const actor = await app.adopted('Store', 3);
    assert.deepEqual([actor.image, actor.failed, actor.kept, actor.changes], [id, 3, 1, 7]);
    await app.done(`restore ${store} 3 6`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done(`restore ${store} 2 7`, 'error 3 STALE_GENERATION');
    assert.equal(await show(app), 'v2 none+ 77 shut loud1 added1 new 47');
    await app.done(`restore ${store} 3 7`, 'ok generation=4');
    await app.adopted('Store', 4);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.done(`restore ${store} 4 7`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.finish();
    assert(app.errors.includes(`${back}, and 7 later changes of its state are lost`), app.errors);
  },
  async 'an upgrade of the code alone keeps a copy'(app, images) {
    const { store, actor } = await moved(app, images.spoils);
    assert.deepEqual([actor.kept, actor.changes], [1, 0]);
    assert.equal(await show(app, 'add'), 'v3 none -5 open added1');
    await app.done(`restore ${store} 2 1`, 'ok generation=3');
    await app.adopted('Store', 3);
    assert.equal(await show(app), 'v1 none 7 shut added1');
    await app.finish();
  },
  async 'arrays are kept too'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    app.send('add'); await app.line('v1 10004 22');
    const id = await app.load(images.shelf2), { id: actor } = await app.actor('Shelf');
    await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
    await app.adopted('Shelf', 2);
    app.send('add'); await app.line('v2 10064 33');
    await app.done(`restore ${actor} 2 1`, 'ok generation=3');
    await app.adopted('Shelf', 3);
    app.send('add'); await app.line('v1 10010 33');
    await app.finish();
  },
  async 'a write to one element is a change'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    const id = await app.load(images.shelf2), { id: actor } = await app.actor('Shelf');
    await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
    await app.adopted('Shelf', 2);
    app.send('touch'); await app.line('v2 10001 11');
    // The line can come before the turn is counted.
    while ((await app.actor('Shelf')).changes !== 1) await new Promise((done) => setTimeout(done, 5));
    await app.done(`restore ${actor} 2 0`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done(`restore ${actor} 2 1`, 'ok generation=3');
    await app.adopted('Shelf', 3);
    app.send('add'); await app.line('v1 10004 22');
    await app.finish();
  },
  // The upgrade goes on without the way back, and says so. Much less memory than
  // launch gives would fail a turn first, which needs a second copy of the array too.
  async 'arrays that are too large are not kept'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    const id = await app.load(images.shelf2), { id: actor } = await app.actor('Shelf');
    const short = 'has no room to keep its state from before the upgrade';
    let round = 1;
    for (; !app.errors.includes(short); ++round) {
      assert(round < 40, 'memory never became short');
      app.send('grow'); await app.line(`v${round % 2 ? 1 : 2} 1 ${round * 40000 + 11}`);
      await app.done(`publish ${actor} ${round % 2 ? id : 1} ${round}`, `ok generation=${round + 1}`);
      await app.adopted('Shelf', round + 1);
      await app.ask(`accept ${actor} ${round + 1}`);
    }
    assert(!(await app.actor('Shelf')).kept);
    app.send('touch'); await app.line(`v${round % 2 ? 1 : 2} 10001 ${(round - 1) * 40000 + 11}`);
    await app.finish();
    assert(!app.errors.includes('restarted'), app.errors);
  },
  async 'migrated arrays are kept too'(app, images) {
    app.send('add'); await app.line('v1 1 11');
    app.send('add'); await app.line('v1 10004 22');
    const id = await app.load(images.shelf3), { id: actor } = await app.actor('Shelf');
    const change = async (request, generation) => {
      await app.done(`${request} ${generation - 1}${request.startsWith('restore') ? ' 1' : ''}`, `ok generation=${generation}`);
      await app.adopted('Shelf', generation);
    };
    await change(`publish ${actor} ${id}`, 2);
    app.send('add'); await app.line('v3 10010 33');
    await change(`restore ${actor}`, 3);
    app.send('add'); await app.line('v1 10010 33');
    await change(`publish ${actor} ${id}`, 4);
    await change(`rollback ${actor}`, 5);
    app.send('add'); await app.line('v1 10020 44');
    await app.finish();
  },
  // The first receive waits, so that the others are queued. Four fail.
  async 'mail that only failed code reads is lost aloud'(app, images) {
    const id = await app.load(images.tills);
    for (const type of ['Till', 'Desk']) {
      const { id: actor } = await app.actor(type);
      await app.done(`publish ${actor} ${id} 1`, 'ok generation=2');
      await app.adopted(type, 2);
    }
    for (const line of ['slow sale', 'sale', 'sale', 'sale', 'sale', 'sale']) app.send(line);
    await errors(app, back);
    await app.finish();
    assert(app.errors.includes('actor Till lost 2 messages that its earlier code cannot read'), app.errors);
  },
  // The same for an operator whose time for the change is over.
  async 'late mail that the kept code cannot read is lost with the way back'(app, images) {
    const id = await app.load(images.tillsState), till = (await app.actor('Till')).id;
    for (const type of ['Till', 'Desk']) {
      await app.done(`publish ${(await app.actor(type)).id} ${id} 1`, 'ok generation=2');
      await app.adopted(type, 2);
    }
    for (const line of ['slow sale', 'sale', 'sale']) app.send(line);
    while ((await app.actor('Till')).queued < 2) await new Promise((done) => setTimeout(done, 5));
    await app.done(`rollback ${till} 2`, 'ok generation=3');
    const after = await app.adopted('Till', 3);
    assert.deepEqual([after.image, after.failed], [1, undefined]);
    await app.finish();
    assert.equal(app.errors, 'actor Till changes its code late: receives cancelled=1 messages lost=0\nactor Till changes its code late: receives cancelled=0 messages lost=2\n');
    assert.deepEqual(app.lines.filter((line) => line.startsWith('till')), ['till2 waits']);
  },
  async 'a trial ends after enough receives'(app, images) {
    const { store } = await moved(app, images.store2);
    for (const expected of [1, 1, undefined]) {
      await show(app);
      assert.equal((await app.actor('Store')).kept, expected);
    }
    await app.done(`restore ${store} 2 9`, 'error 9 ROLLBACK_UNAVAILABLE');
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    await app.adopted('Store', 3);
    assert.equal(await show(app), 'v1 none+ 7 shut added1');
    await app.finish();
  },
  async 'a trial ends with a promotion'(app, images) {
    await seven(app);
    const id = await app.load(images.store2), last = await app.load(images.strict);
    await app.done(`rollout 1 ${id} 10000 7 0 Store`, 'ok generation=1');
    assert.equal((await app.adopted('Store', 2)).kept, 1);
    await app.done(`rollout ${id} ${id} 0 7 1 Store`, 'ok generation=2');
    while ((await app.actor('Store')).kept) await new Promise((done) => setTimeout(done, 5));
    await app.done(`unload ${last}`, 'ok');
    await app.finish();
  },
  async 'nothing is kept without a trial'(app, images) {
    const { store, actor } = await moved(app, images.store2);
    assert.equal(actor.kept, undefined);
    await app.done(`rollback ${store} 2`, 'ok generation=3');
    await app.adopted('Store', 3);
    assert.equal(await show(app), 'v1 none+ 7 shut added1');
    await app.finish();
  },
  // Close to the limit of all actors together, what is kept goes first, and no
  // actor fails for it. The state grows until that happens.
  async 'kept states go when memory is short'(app, images) {
    await seven(app);
    const other = await app.load(images.spoils), { id: store } = await app.actor('Store');
    const short = 'gives up its state from before the upgrade, because memory is short';
    for (let round = 1; !app.errors.includes(short); ++round) {
      assert(round < 100, 'memory never became short');
      assert((await show(app, 'x'.repeat(round * 8000))).includes(' xxx'));
      await app.done(`publish ${store} ${round % 2 ? other : 1} ${round}`, `ok generation=${round + 1}`);
      await app.adopted('Store', round + 1);
      // The program looks every few milliseconds, but a busy machine may not let it. Past
      // 64 KB the state does not fit in a line any more.
      for (const limit = Date.now() + (round < 5 ? 50 : 800); !app.errors.includes(short) && Date.now() < limit;) await new Promise((done) => setTimeout(done, 20));
      await app.done(`accept ${store} ${round + 1}`, 'ok');
    }
    while ((await app.actor('Store')).kept) await new Promise((done) => setTimeout(done, 5));
    assert((await show(app)).includes(' xxx'));
    await app.finish();
    assert(!app.errors.includes('restarted'), app.errors);
  },
};
// Lists of texts in the state.
const notes = fixture('notes-v1');
sources.notes2 = change(notes, ['v1', 'v2']);
// What the notes print after n adds, of which `version` made the last.
const grown = (n, version) => `${version} last ${n}|${Array.from({ length: n }, (_, i) => `turn ${i + 1},,`).join('')}${n} ${n * 300} ` +
  `row 0 of 1 in v1${Array.from({ length: n }, (_, i) => `+${i + 1}`).join('')} / row 299 of ${n} in ${version}`;
async function twoNotes(app) { for (const n of [1, 2]) { app.send('add'); await app.line(grown(n, 'v1')); } }
async function movedNotes(app, images) {
  await twoNotes(app);
  const id = await app.load(images.notes2), { id: notes } = await app.actor('Notes');
  await app.done(`publish ${notes} ${id} 1`, 'ok generation=2');
  await app.adopted('Notes', 2);
  return notes;
}
const notesScenarios = {
  async 'a restart keeps lists of texts'(app) {
    await twoNotes(app);
    for (let i = 2; i < 5; ++i) {
      app.send('fail'); app.send('show');
      await app.until('the notes have changed', () => app.lines.filter((line) => line === grown(2, 'v1')).length === i);
    }
    app.send('add'); await app.line(grown(3, 'v1'));
    await app.finish();
    assert.equal(count(app.errors, 'restarted after a failure'), 3);
  },
  async 'lists of texts are kept too'(app, images) {
    const notes = await movedNotes(app, images);
    app.send('add'); await app.line(grown(3, 'v2'));
    app.send('fail'); await errors(app, 'actor Notes restarted after a failure');
    await app.done(`restore ${notes} 2 1`, 'ok generation=3');
    await app.adopted('Notes', 3);
    app.send('add'); await app.line(grown(3, 'v1'));
    await app.finish();
  },
  async 'failing code goes back by itself to lists of texts'(app, images) {
    await movedNotes(app, images);
    for (let i = 0; i < 4; ++i) app.send('fail');
    await errors(app, back);
    app.send('add'); await app.line(grown(3, 'v1'));
    await app.finish();
  },
};
Object.assign(scenarios, notesScenarios);

const launch = {
  'late mail that the kept code cannot read is lost with the way back': ['--actor-drain-policy', 'cancel', '--actor-drain-ms', '200'],
  'a trial ends after enough receives': ['--actor-trial-ms', '0', '--actor-trial-receives', '3'],
  'nothing is kept without a trial': ['--actor-trial-ms', '0', '--actor-trial-receives', '0'],
  // Enough for the store, and short before a round's text is too long for a line of input.
  'kept states go when memory is short': ['--actor-heaps-total-bytes', String(3 << 18)],
  'arrays that are too large are not kept': ['--actor-heaps-total-bytes', String(14 << 16)],
};
const programs = { 'arrays are kept too': 'shelf', 'a write to one element is a change': 'shelf', 'arrays that are too large are not kept': 'shelf', 'migrated arrays are kept too': 'shelf', 'mail that only failed code reads is lost aloud': 'desk', 'late mail that the kept code cannot read is lost with the way back': 'desk' };
for (const name in notesScenarios) programs[name] = 'notes';

try {
  const store = await program('store', store1); // also compiles the runtime that the others share
  const [shelfProgram, deskProgram] = await Promise.all([program('shelf', shelf), program('desk', desk)]);
  const binaries = { store, shelf: shelfProgram, desk: deskProgram }, images = {};
  binaries.notes = await program('notes', notes);
  await Promise.all(Object.entries(sources).map(async ([name, source]) => { images[name] = await image(name, source); }));
  const carriers = option('carriers', '1,2,8').split(','), rounds = Number(option('rounds', '2')), only = option('only', '');
  const names = Object.keys(scenarios).filter((name) => name.includes(only));
  const cases = carriers.flatMap((each) => Array.from({ length: rounds }, () => names.map((name) => [name, each])).flat());
  const [part, parts] = option('part', '1/1').split('/').map(Number); // --part 2/3: every third run, from the second
  cases.splice(0, Infinity, ...cases.filter((_, at) => at % parts === part - 1));
  const total = cases.length, failures = [];
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let each; (each = cases.shift());) {
      const [name, lanes] = each, app = new Running(binaries[programs[name] ?? 'store'], lanes, launch[name]);
      try {
        await app.line('ready');
        await scenarios[name](app, images);
      } catch (error) {
        app.child.kill('SIGKILL');
        failures.push(`${name} on ${lanes} carriers: ${error.message}\n${app.lines.slice(-12).map((line) => line.slice(0, 200)).join('\n')}\n${app.errors}`);
      }
    }
  }));
  if (failures.length) throw new Error(`${failures.length} of ${total} runs failed\n\n${failures.join('\n\n')}`);
  console.log(`ATTO_GENERAL_ACTOR_UPGRADE_TRIAL_PASS runs=${total} scenarios=${names.length} carriers=${carriers} sanitized=${sanitize}`);
} catch (error) {
  console.error(error.stderr?.toString() || error.stack);
  process.exitCode = 1;
} finally {
  rmSync(work, { recursive: true });
}
process.exit();
