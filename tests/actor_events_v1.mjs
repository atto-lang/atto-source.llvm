#!/usr/bin/env node
// What a program writes down about its general actors (docs/ACTOR_EVENTS_V1.md).
//
//   node tests/actor_events_v1.mjs --compiler PATH [--sanitize 1] [--carriers 1,4]
//   --emit emit-hosted-nominal-object-v1    for a compiler that writes objects itself
import assert from 'node:assert/strict';
import { execFile, spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdtempSync, readFileSync, realpathSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
const root = resolve(import.meta.dirname, '..');
const programs = join(root, 'tests/fixtures/actor-events-v1');
const compiler = resolve(option('compiler'));
const emit = option('emit');
const clang = option('cc', 'clang');
const carriers = option('carriers', '1,4').split(',');
const run = promisify(execFile);
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-actor-events-'));
const BUFFER = 256;
const REASONS = ['-', 'throw', 'raise', 'panic', 'overflow', 'division_by_zero', 'shift_count', 'out_of_bounds', 'other'];

async function link(object, output, events) {
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), object, output],
    { env: { ...process.env, SANITIZE: option('sanitize', '0'), ATTO_ACTOR_EVENTS: events, ATTO_RUNTIME_OBJECTS: process.env.ATTO_RUNTIME_OBJECTS ?? join(work, 'runtime') } });
  return join(output, 'native-cli');
}
async function compile(name) {
  const source = join(programs, `${name}.atto`), object = join(work, `${name}.o`);
  if (emit) {
    const { stdout } = await run(compiler, [emit, source], { encoding: 'buffer', maxBuffer: 1 << 26 });
    writeFileSync(object, stdout);
  } else {
    await run(compiler, ['--emit-nominal-llvm-v1', source, '-o', join(work, `${name}.ll`)]);
    await run(clang, ['-Wno-override-module', '-O1', '-c', join(work, `${name}.ll`), '-o', object]);
  }
  return object;
}
// A guest whose calls of `functions` name their statement: each call in the
// LLVM IR is one. Returns the program and what each row calls.
const SITES = Array.from({ length: 32 }, (_, at) => at * 7);
async function buildWithSites(name, functions) {
  const hex = SITES.map((byte) => `\\${byte.toString(16).padStart(2, '0').toUpperCase()}`).join('');
  const rows = [], output = join(work, `${name}-sites-${functions.length}`);
  const source = readFileSync(join(work, `${name}.ll`), 'utf8').replace(/^.* call i32 @ores_source_mail_(\w+)\(/gm, (line, called) => {
    if (!functions.includes(called)) return line;
    rows.push(called);
    return `  call void @atto_source_mail_site_v1(ptr @test_sites, i64 ${rows.length - 1})\n${line}`;
  });
  writeFileSync(`${output}.ll`, `${source}\n@test_sites = private constant [32 x i8] c"${hex}"\ndeclare void @atto_source_mail_site_v1(ptr, i64)\n`);
  await run(clang, ['-Wno-override-module', '-O1', '-c', `${output}.ll`, '-o', `${output}.o`]);
  await assert.rejects(link(`${output}.o`, output, '0'), /build it with ATTO_ACTOR_EVENTS=1/);
  return { rows, program: await link(`${output}.o`, output, '1') };
}
function execute(binary, lanes, file) {
  const result = spawnSync(binary, ['--carriers', lanes, ...(file ? ['--actor-events', file] : []), '--'], { encoding: 'utf8', timeout: 120000 });
  return { code: result.status, out: result.stdout.split('\n').sort(), err: result.stderr };
}

// Reads a file that `binary` wrote and checks what is true of every one.
function read(file, binary) {
  const text = readFileSync(file, 'utf8');
  assert(text.endsWith('\n'));
  const [version, ...rows] = text.slice(0, -1).split('\n').map((line) => line.split('\t'));
  assert.deepEqual(version, ['atto-actor-events-v5']);
  assert.deepEqual(rows.pop(), ['end', String(rows.filter(([kind]) => kind === 'event').length)]);
  const actors = new Map(), events = [], images = new Map();
  for (const [row, ...fields] of rows) {
    if (row === 'image') {
      assert(!actors.size && fields.length === 3 && !images.has(fields[0]));
      images.set(fields[0], fields.slice(1));
    } else if (row === 'actor') {
      assert(!events.length && fields.length === 4);
      const [id, name, kept, dropped] = fields;
      assert(!actors.has(id));
      actors.set(id, { name, kept: Number(kept), dropped: Number(dropped), seen: 0, incarnation: 1 });
    } else {
      assert.equal(row, 'event');
      assert.equal(fields.length, 10);
      const [sequence, actor, incarnation, image, kind, peer, mail, site, reason, origin] = fields;
      events.push({ sequence: Number(sequence), actor, incarnation: Number(incarnation), image, kind, peer, mail, site, reason, origin });
    }
  }
  // The only code is the program, and the file names exactly the one that ran.
  assert.deepEqual([...images.keys()], ['1']);
  const [code, sites] = images.get('1');
  assert.equal(code, createHash('sha256').update(readFileSync(binary)).digest('hex'));
  const complete = [...actors.values()].every(({ dropped }) => !dropped);
  const sent = new Set(), received = new Set(), spawned = new Set(), ended = new Set(), waiting = new Set();
  let last = -1;
  for (const event of events) {
    const actor = actors.get(event.actor), key = `${event.peer}:${event.mail}`;
    assert(actor && event.image === '1');
    assert(complete ? event.sequence === last + 1 : event.sequence > last);
    last = event.sequence;
    actor.seen += 1;
    assert(!ended.has(event.actor), 'nothing follows the end of an actor');
    if (event.kind === 'restart') actor.incarnation += 1;
    assert.equal(event.incarnation, actor.incarnation);
    assert.equal(event.peer !== '-', ['spawn', 'send', 'mailbox_pressure'].includes(event.kind));
    assert(event.peer === '-' || actors.has(event.peer));
    const waits = ['suspend', 'resume'].includes(event.kind);
    if (!waits) assert.equal(event.mail !== '-', ['send', 'receive'].includes(event.kind));
    if (waits) {
      const wait = `${event.actor}:${event.incarnation}:${event.mail}`;
      assert.equal(waiting.has(wait), event.kind === 'resume' || !complete && waiting.has(wait), 'a wait begins once and ends once');
      waiting[event.kind === 'suspend' ? 'add' : 'delete'](wait);
      if (complete && event.mail !== '-') assert(received.has(`${event.actor}:${event.mail}`), 'only a receive has a message');
    }
    assert(event.site === '-' || (sites !== '-' && ['spawn', 'send', 'mailbox_pressure', 'panic_notice', 'catch', 'suspend', 'resume'].includes(event.kind)));
    assert(REASONS.includes(event.reason) && (event.reason === '-' || ['panic_notice', 'catch'].includes(event.kind)));
    assert.equal(event.origin !== '-', event.kind === 'catch' && event.reason !== '-', 'a caught failure has both or none');
    if (event.kind === 'catch') assert.notEqual(event.site, '-');
    if (event.kind === 'panic_notice') assert.equal(event.site === '-', event.reason === '-', 'a failure has both or none');
    if (event.kind === 'spawn') spawned.add(event.peer);
    if (event.kind === 'send') { assert(!sent.has(key)); sent.add(key); }
    if (event.kind === 'receive') {
      const mail = `${event.actor}:${event.mail}`;
      assert(!received.has(mail), 'a message is received once');
      received.add(mail);
      if (complete) assert(spawned.has(event.actor) && sent.has(mail), 'a message is received after it was sent');
    }
    if (['stop', 'cancel'].includes(event.kind)) ended.add(event.actor);
  }
  for (const [id, actor] of actors) {
    assert.equal(actor.seen, actor.kept);
    assert(actor.kept <= BUFFER && (!actor.dropped || actor.kept === BUFFER));
    assert(id === '0' || ended.has(id), 'every actor has ended');
  }
  const history = (name) => events.filter(({ actor }) => actors.get(actor).name === name)
    .map(({ kind, peer, mail }) => [kind, peer === '-' ? '' : actors.get(peer).name, mail === '-' ? '' : mail].filter(Boolean).join(' '));
  return { actors, events, sites, history };
}

const checks = {
  family({ history }) {
    assert.deepEqual(history('main'), ['spawn Parent', 'send Parent 0']); // it waits for no one
    assert.deepEqual(history('Parent'), ['receive 0', 'spawn Child', 'send Child 0', 'send Child 1', 'stop']);
    assert.deepEqual(history('Child'), ['receive 0', 'receive 1', 'stop']);
  },
  // A failed turn has spawned its actor, but its message was never sent.
  failures({ history, actors }) {
    const failed = (mail) => [`receive ${mail}`, 'spawn Sink', 'panic_notice'];
    assert.deepEqual(history('Fragile'), ['receive 0', 'spawn Sink', 'send Sink 0',
      ...[1, 2, 3].flatMap((mail) => [...failed(mail), 'restart']), ...failed(4), 'stop']);
    // They end together, when the actor that spawned them has ended.
    assert.deepEqual(history('Sink').sort(), ['receive 0', 'stop', 'stop', 'stop', 'stop', 'stop']);
    assert.deepEqual([...actors.values()].map(({ name }) => name).sort(), ['Fragile', 'Sink', 'Sink', 'Sink', 'Sink', 'Sink', 'main']);
  },
  // The failure of main comes before the end of the actors that it ends.
  main_fails({ history, events }) {
    assert.deepEqual(history('main'), ['spawn Sink', 'send Sink 0', 'send Sink 1', 'send Sink 2', 'panic_notice']);
    const failed = events.findIndex(({ actor, kind }) => actor === '0' && kind === 'panic_notice');
    const cancelled = events.findIndex(({ kind }) => kind === 'cancel');
    assert(cancelled > failed, 'main fails, then its actor is cancelled');
  },
  pressure({ history, actors }) {
    const main = actors.get('0');
    assert.equal(main.kept + main.dropped, 701);
    assert(main.dropped && history('main').every((event) => /^(send Slow \d+|mailbox_pressure Slow)$/.test(event)));
    assert(history('main').includes('mailbox_pressure Slow'));
    assert.equal(history('Slow').at(-1), 'stop');
  },
  // Each wait names the message of its receive, and none for a hook.
  waits({ history }) {
    assert.deepEqual(history('Worker'), ['suspend', 'resume', 'receive 0', 'suspend 0', 'receive 1', 'suspend 1', 'receive 2',
      'resume 1', 'suspend 1', 'resume 1', 'resume 0', 'suspend', 'resume', 'stop']);
    // The receive that waits goes on to its cleanup, because the other one failed.
    assert.deepEqual(history('Stuck'), ['receive 0', 'suspend 0', 'receive 1', 'panic_notice', 'resume 0', 'suspend 0', 'resume 0', 'restart', 'stop']);
    const main = history('main').filter((event) => /^(suspend|resume)$/.test(event));
    assert(main.length >= 2 && main.every((event, at) => event === (at % 2 ? 'resume' : 'suspend')));
  },
};

try {
  for (const [name, check] of Object.entries(checks)) {
    const object = await compile(name);
    const [plain, recorded] = await Promise.all(['0', '1'].map((events) => link(object, join(work, `${name}-${events}`), events)));
    for (const lanes of carriers) {
      const file = join(work, `${name}-${lanes}.tsv`);
      const expected = execute(plain, lanes);
      const quiet = execute(recorded, lanes);
      const loud = execute(recorded, lanes, file);
      assert.deepEqual(quiet, expected, `${name}: not asked to record`);
      assert.deepEqual(loud, expected, `${name}: recording`);
      const recording = read(file, recorded);
      check(recording);
      assert.equal(recording.sites, '-', 'this guest names no statements');
      const before = readFileSync(file);
      const again = execute(recorded, lanes, file);
      assert(again.code !== 0 && again.out.join('') === '' && again.err.includes('--actor-events needs the path of a new file'));
      assert(before.equals(readFileSync(file)), 'an existing file is never changed');
    }
    // Without the build switch the program has no part of this.
    const file = join(work, `${name}-none.tsv`);
    assert.notEqual(execute(plain, '1', file).code, 0);
    assert(!existsSync(file) && !readFileSync(plain).includes('atto-actor-events-v5\n'));
  }
  // An event has the statement of its own call, and none if that call named none.
  const calls = { spawn: ['spawn', 'start'], send: ['send', 'broadcast'], mailbox_pressure: ['send', 'broadcast'] };
  for (const [name, functions] of emit ? [] : [['slots', ['spawn', 'start', 'send', 'broadcast']], ['slots', ['start', 'send']], ['failures', ['send']], ['pressure', ['send']]]) {
    if (name === 'slots') await compile(name);
    const { rows, program } = await buildWithSites(name, functions);
    for (const lanes of carriers) {
      const file = join(work, `${name}-sites-${functions.length}-${lanes}.tsv`);
      assert.deepEqual(execute(program, lanes, file), execute(program, lanes), `${name}: recording`);
      const { events, sites } = read(file, program);
      assert.equal(sites, Buffer.from(SITES).toString('hex'));
      const used = new Set();
      for (const { kind, site } of events.filter((event) => calls[event.kind])) {
        if (site !== '-') assert(calls[kind].includes(rows[Number(site)]), `${kind} at ${rows[Number(site)]}`);
        if (calls[kind].every((call) => functions.includes(call))) assert.notEqual(site, '-', `${name}: every ${kind} names its statement`);
        used.add(site);
      }
      if (name === 'slots') assert(rows.every((_, row) => used.has(String(row))));
      if (name === 'failures') assert(events.every(({ kind, site }) => kind !== 'spawn' || site === '-'));
    }
  }
  // A wait has the statement that its guest named right before, also where it ends.
  if (!emit) {
    const base = join(work, 'waits-sites'), rows = [];
    const source = readFileSync(join(work, 'waits.ll'), 'utf8').replace(/^.* call i32 @ores_source_mail_commit\(/gm, (line) => {
      rows.push(line);
      return `  call void @atto_source_mail_wait_v1(ptr @test_sites, i64 ${rows.length - 1})\n${line}`;
    });
    writeFileSync(`${base}.ll`, `${source}\n@test_sites = private constant [32 x i8] c"${'\\07'.repeat(32)}"\ndeclare void @atto_source_mail_wait_v1(ptr, i64)\n`);
    await run(clang, ['-Wno-override-module', '-O1', '-c', `${base}.ll`, '-o', `${base}.o`]);
    await assert.rejects(link(`${base}.o`, base, '0'), /build it with ATTO_ACTOR_EVENTS=1/);
    const program = await link(`${base}.o`, base, '1');
    for (const lanes of carriers) {
      const file = `${base}-${lanes}.tsv`;
      assert.deepEqual(execute(program, lanes, file), execute(program, lanes));
      const { events, sites } = read(file, program);
      assert.equal(sites, '07'.repeat(32));
      const places = new Map(), used = new Set();
      for (const { kind, actor, mail, site } of events) {
        if (kind === 'suspend') places.set(`${actor}:${mail}`, site), used.add(site);
        else if (kind === 'resume') assert.equal(places.get(`${actor}:${mail}`), site);
        else assert.equal(site, '-');
      }
      assert(!used.has('-') && used.size >= 7, 'six waits of the actors and one of main');
    }
  }
  // A failed turn has the first failure that its guest named. What a turn says
  // that comes through is forgotten with it, and so is what main says here.
  for (const [first, reason] of emit ? [] : [[1, 'throw'], [3, 'panic'], [8, 'other'], [99, 'other']]) {
    const base = join(work, `faults-${first}`);
    let calls = 0;
    const note = (row, why) => `  call void @atto_source_mail_fault_v1(ptr @test_sites, i64 ${row}, i64 ${why})\n`;
    const source = readFileSync(join(work, 'failures.ll'), 'utf8').replace(/^.* call i32 @ores_source_mail_send\(/gm,
      (line) => note(10 * ++calls, first) + note(10 * calls + 1, 2) + line);
    assert.equal(calls, 2, 'Fragile sends and main sends');
    writeFileSync(`${base}.ll`, `${source}\n@test_sites = private constant [32 x i8] c"${'\\07'.repeat(32)}"\ndeclare void @atto_source_mail_fault_v1(ptr, i64, i64)\n`);
    await run(clang, ['-Wno-override-module', '-O1', '-c', `${base}.ll`, '-o', `${base}.o`]);
    await assert.rejects(link(`${base}.o`, base, '0'), /build it with ATTO_ACTOR_EVENTS=1/);
    const program = await link(`${base}.o`, base, '1');
    for (const lanes of carriers) {
      const file = `${base}-${lanes}.tsv`;
      assert.deepEqual(execute(program, lanes, file), execute(program, lanes));
      const { events, sites } = read(file, program);
      assert.equal(sites, '07'.repeat(32));
      const failed = events.filter(({ kind }) => kind === 'panic_notice');
      assert.equal(failed.length, 4);
      assert.equal(new Set(failed.map(({ site }) => site)).size, 1);
      assert(failed.every((event) => event.reason === reason && ['10', '20'].includes(event.site)));
    }
  }
  // A failure that was caught is an event of its own, and the turn forgets it.
  for (const [failed, later] of emit ? [] : [[true, true], [true, false], [false, true]]) {
    const base = join(work, `caught-${failed}-${later}`);
    let calls = 0;
    const note = (row, why) => `  call void @atto_source_mail_fault_v1(ptr @test_sites, i64 ${row}, i64 ${why})\n`;
    const source = readFileSync(join(work, 'failures.ll'), 'utf8').replace(/^.* call i32 @ores_source_mail_send\(/gm, (line) => {
      const row = 10 * ++calls;
      return `${failed ? note(row, 4) + note(row + 1, 8) : ''}  call void @atto_source_mail_caught_v1(ptr @test_sites, i64 ${row + 2})\n${later ? note(row + 3, 1) : ''}${line}`;
    });
    writeFileSync(`${base}.ll`, `${source}\n@test_sites = private constant [32 x i8] c"${'\\07'.repeat(32)}"\ndeclare void @atto_source_mail_fault_v1(ptr, i64, i64)\ndeclare void @atto_source_mail_caught_v1(ptr, i64)\n`);
    await run(clang, ['-Wno-override-module', '-O1', '-c', `${base}.ll`, '-o', `${base}.o`]);
    await assert.rejects(link(`${base}.o`, base, '0'), /build it with ATTO_ACTOR_EVENTS=1/);
    const program = await link(`${base}.o`, base, '1');
    for (const lanes of carriers) {
      const file = `${base}-${lanes}.tsv`;
      assert.deepEqual(execute(program, lanes, file), execute(program, lanes));
      const { events, actors } = read(file, program);
      const caught = events.filter(({ kind }) => kind === 'catch');
      // Five turns of Fragile and the sends of main, each at its own statement.
      const places = Object.groupBy(caught, ({ actor }) => actors.get(actor).name);
      assert.deepEqual(Object.keys(places).sort(), ['Fragile', 'main']);
      assert.equal(places.Fragile.length, 5);
      for (const [name, group] of Object.entries(places)) {
        const row = Number(group[0].site) - 2;
        assert([10, 20].includes(row));
        group.forEach(({ site, reason, origin }, at) => {
          // main goes on after `later`, so its next catch is of that one.
          const began = name === 'main' && later && at > 0 ? ['throw', row + 3] : failed ? ['overflow', row] : ['-', '-'];
          assert.deepEqual([site, reason, origin], [row + 2, ...began].map(String));
        });
      }
      const ends = events.filter(({ kind }) => kind === 'panic_notice');
      assert.equal(ends.length, 4);
      assert(ends.every(({ site, reason }) => later ? reason === 'throw' && ['13', '23'].includes(site) : reason === '-' && site === '-'));
    }
  }
  console.log(`ATTO_ACTOR_EVENTS_PASS programs=${Object.keys(checks).length} carriers=${carriers} sanitized=${option('sanitize', '0')}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
