#!/usr/bin/env node
// Replays atto-spec's actor-incarnation-retirement-v1 scenarios on the native
// runtime of general actors, and compares each with the result recorded here.
//
//   node tests/actor_retirement_v1.mjs --compiler PATH [--sanitize 1] [--carriers 1,4] [--rounds 3]
//   --emit emit-hosted-nominal-object-v1    for a compiler that writes objects itself
//
// A scenario that gets worse fails the test, and so does a closed gap: update
// RECORDED when one closes. A GAP and a NO COUNTERPART are not passes.
//
// How the scenarios are read here:
// - An instance is a general actor. An incarnation is one of its heaps.
// - The runtime itself is the supervisor: it restarts an actor three times in
//   ten seconds, and the fourth failure ends the instance.
// - "supervisor dies" is the end of the actor that spawned the others.
// - A resource is a child actor that tear_down stops, or a reserved address.
//
// tests/fixtures/actor-retirement-v1/heap-probe.hpp is compiled into the runtime.
// It writes when a heap is mapped, grows and is released into the program's
// output, so one file has these and what the program printed, in order.
import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { chmodSync, closeSync, mkdtempSync, openSync, readFileSync, realpathSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
const root = resolve(import.meta.dirname, '..');
const programs = join(root, 'tests/fixtures/actor-retirement-v1');
const compiler = resolve(option('compiler'));
const emit = option('emit');
const clang = option('cc', 'clang');
const carriers = option('carriers', '1,4').split(',');
const rounds = Number(option('rounds', '3'));
const run = promisify(execFile);
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-actor-retirement-'));

const SHA256 = 'a9c0d5b38a15534951bd4e36b647f9c1b3243f9abb83166949a9a42a6d73528d';
const CONFORMS = 'CONFORMS', NO_PINS = 'NO COUNTERPART at take pin 0.0';
const RECORDED = {
  'clean-stop-retires': CONFORMS,
  'panic-retires-from-ledger': CONFORMS,
  'pinned-deadline-quarantines-then-retires': NO_PINS,
  'restart-beside-quarantined-predecessor': NO_PINS,
  'restart-waits-for-physical-under-tight-budget': CONFORMS,
  'queued-mail-carries-over': CONFORMS,
  'queued-mail-abandoned-at-end': CONFORMS,
  'dead-supervisor-subtree-retires': CONFORMS,
  'negative-reaper-reads-heap': CONFORMS,
  'negative-double-release': CONFORMS,
  'negative-guest-after-panic': CONFORMS,
  'negative-refund-before-quiescence': NO_PINS,
  'negative-timeout-frees-pinned': NO_PINS,
  'negative-notice-before-cleanup': CONFORMS,
  'negative-mail-dropped-at-retirement': CONFORMS,
  'negative-restart-ignores-retiring-charge': NO_PINS,
  'negative-subtree-needs-supervisor': CONFORMS,
};

class Gap extends Error {
  constructor(step, reason) { super(reason); this.step = step; }
}
const need = (condition, step, reason) => { if (!condition) throw new Gap(step, reason); };

// What one run did, in order.
class Log {
  constructor(text) {
    this.lines = text.split('\n').slice(0, -1);
    this.heaps = new Map();
    this.lines.forEach((line, at) => {
      const [, event, id, bytes] = /^~(\w+) (\d+) (\d+)$/.exec(line) ?? [];
      if (!event) return;
      if (event === 'map') this.heaps.set(Number(id), { id: Number(id), mapped: at, grew: [], released: [] });
      else if (event === 'commit') this.heaps.get(Number(id)).grew.push({ at, bytes: Number(bytes) });
      else this.heaps.get(Number(id)).released.push(at);
    });
  }
  count(line) { return this.lines.filter((each) => each === line).length; }
  // Where the program printed `line`, which it does once.
  at(line) {
    assert.equal(this.count(line), 1, `"${line}" in\n${this.lines.join('\n')}`);
    return this.lines.indexOf(line);
  }
  // The heap that was mapped last before this line, or first after it.
  heapBefore(at) { return [...this.heaps.values()].filter(({ mapped }) => mapped < at).at(-1); }
  heapAfter(at) { return [...this.heaps.values()].find(({ mapped }) => mapped > at); }
  releasedBetween(heap, from, to) { return heap.released.length === 1 && heap.released[0] > from && heap.released[0] < to; }
}

// name: how to build and run it. Exit code 2 says that an actor ended after a failure.
const MIB = 1 << 20, LIMIT = 3.5 * MIB;
const PROGRAMS = {
  clean: { code: 0 },
  crash: { code: 0 },
  mail: { code: 0 },
  end: { code: 2 },
  budget: { code: 0, options: ['--actor-heaps-total-bytes', String(LIMIT)] },
  family: { code: 2, source: 'family', fill: ['KIND', '1'] },
  'failing-family': { code: 2, source: 'family', fill: ['KIND', '2'] },
  task: { code: 0 },
  subtree: { code: 0, source: 'subtree', fill: ['KIND', 'actor'] },
  'isolated-subtree': { code: 0, source: 'subtree', fill: ['KIND', 'isolated actor'] },
};
// Neither are these shared scenarios. Tasks hold nothing after a failure.
function tasksEndWithTheirHeap(log) {
  const shown = log.lines.join('\n'), [failed, next] = [log.heaps.get(1), log.heaps.get(2)];
  assert(log.lines.every((line) => !line.startsWith('task ')), shown);
  assert(failed.released[0] < next.mapped && log.count('next') === 2 && log.lines.lastIndexOf('next') > next.mapped, shown);
  assert(next.released[0] < log.at('worker done'), shown);
}
// A stop goes down all levels, each actor first
// handles what it has accepted, and a restart leaves the children alone.
function wholeSubtree(log) {
  const shown = log.lines.join('\n'), rootDone = log.at('root done');
  assert(log.at('actor Root restarted after a failure') < rootDone, shown);
  assert.equal(log.count('middle refuses mail'), 0, shown);
  for (const mail of [1, 2, 3, 4]) assert(log.at(`leaf handles ${mail}`) < log.at('leaf tear_down'), shown);
  assert(log.at('middle tear_down') < log.at('leaf tear_down') && log.at('leaf tear_down') < log.at('leaf done'), shown);
  assert(log.at('leaf done') < log.at('main ends'), shown);
}

// Each takes the log of its program and throws the first step that differs.
const SCENARIOS = {
  'clean-stop-retires': ['clean', (log) => {
    need(log.count('tear_down begins') === 1, 'begin tear_down 0.0', 'tear_down did not run once');
    const begins = log.at('tear_down begins'), [worker, child] = [log.heaps.get(1), log.heaps.get(2)];
    need(log.count('tear_down ends') === 1, 'finish tear_down 0.0', 'tear_down did not finish');
    const ends = log.at('tear_down ends');
    need(log.count('child ends') === 1 && log.releasedBetween(child, begins, ends),
      'drop glue releases resource 0.0', 'tear_down did not release the child');
    need(log.count('worker refuses mail') === 1, 'reaper fences 0.0', 'the ended actor accepts mail');
    need(log.releasedBetween(worker, ends, log.at('worker done')), 'reaper physically retires 0.0',
      'the actor was done before its heap was released');
  }],
  'panic-retires-from-ledger': ['crash', (log) => {
    log.at('address 1 taken');
    need(log.count('address 1 released') === 1, 'reaper releases ledger entry 0.0', 'the address is still reserved');
    need(log.count('address 2 released') === 1, 'reaper releases ledger entry 0.0', 'the suspended receive keeps its address');
    const failed = log.heapAfter(log.at('worker next'));
    need(log.releasedBetween(failed, failed.mapped, log.at('kept 40')), 'reaper physically retires 0.0',
      'the heap of the failed incarnation was not released');
  }],
  'restart-waits-for-physical-under-tight-budget': ['budget', (log) => {
    const [sibling, failed, next] = [1, 2, 3].map((id) => log.heaps.get(id));
    // Both hold the worker's 2 MiB of state while the old heap is still there.
    const copied = Math.max(0, ...next.grew.filter(({ at }) => at < failed.released[0]).map(({ bytes }) => bytes));
    const held = sibling.grew.at(-1).bytes + 2 * MIB + copied;
    need(failed.released[0] < next.mapped, 'reaper physically retires 0.0', 'the successor has its heap before the predecessor '
      + `releases its own; together ${held > LIMIT ? `at least ${held} bytes under a limit of ${LIMIT}` : `${held} bytes`}`);
    need(log.count('kept 524288') === 1, 'supervisor restarts slot 0', 'no successor');
  }],
  'queued-mail-carries-over': ['mail', carriesOver('expected outcome')],
  'negative-mail-dropped-at-retirement': ['mail', carriesOver('reaper detaches mailbox and drops queued mail 0.0')],
  'queued-mail-abandoned-at-end': ['end', (log) => {
    const over = log.at('actor Worker ended after a failure');
    need(log.count('job') === 0, 'supervisor ends instance 0', 'an ended actor received mail');
    need(log.lines.slice(over).includes('actor Worker lost 3 messages that it had not received'),
      'supervisor ends instance 0', '3 accepted messages were dropped and nothing reports them');
  }],
  'dead-supervisor-subtree-retires': ['family', cascades('runtime cascade stops 0.0')],
  'negative-subtree-needs-supervisor': ['failing-family', (log) => {
    for (const child of [4, 5])
      need(log.heaps.get(child).released.length === 1, 'expected outcome', 'a failed child kept its heap');
    cascades('expected outcome')(log);
  }],
  'negative-reaper-reads-heap': ['crash', (log) => {
    // The rule is about resources. Those of a failed incarnation are released by
    // their owner in the runtime's table (mail_drop_slots_locked), and a log
    // cannot show where the runtime looked. It shows that both addresses went
    // without guest code, which alone knows its way around the heap. That the
    // successor gets the last committed state out of the old heap is another
    // matter: atto-spec chapter 18, "Stored state".
    const step = 'reaper releases resource via heap walk 0.0';
    need(log.count('address 1 released') === 1 && log.count('address 2 released') === 1, step, 'an address is still reserved');
    need(!log.lines.some((line) => line.startsWith('guest code of')), step, 'guest code of the failed incarnation ran');
  }],
  'negative-double-release': ['crash', (log) => {
    const step = 'reaper re-releases ledger entry 0.0';
    for (const { id, released } of log.heaps.values())
      need(released.length === 1, step, `heap ${id} was released ${released.length} times`);
    need(log.count('address 1 released') === 1, step, 'the address was not released once');
  }],
  'negative-guest-after-panic': ['crash', (log) => {
    const step = 'guest on_drop after panic 0.0';
    need(!log.lines.some((line) => line.startsWith('guest code of')), step, 'a defer of the failed incarnation ran');
    need(log.count('tear_down') === 1 && log.at('tear_down') > log.at('kept 40'), step, 'tear_down ran for the failed incarnation');
  }],
  'negative-notice-before-cleanup': ['end', (log) => {
    const step = 'runtime publishes complete notice 0.0', done = log.at('worker done');
    need(log.releasedBetween(log.heapBefore(done), 0, done), step, 'the actor was done before its heap was released');
    need(log.count('worker refuses mail') === 1 && log.count('tear_down') === 0, step, 'the ended actor is not over');
  }],
};
function carriesOver(step) {
  return (log) => {
    log.at('accepted 300');
    assert.equal(log.count('actor Worker restarted after a failure'), 3);
    need(log.count('handled 297') === 1, step, 'mail was lost or delivered twice');
    need(log.count('out of order') === 0, step, 'mail arrived out of order');
  };
}
function cascades(step) {
  return (log) => {
    const over = log.at('parent done');
    need(log.lines.slice(over).every((line) => !/^child \d works 2$/.test(line)) && log.count('children refuse mail') === 1,
      step, 'the children still accept mail and work after their parent has ended');
    const done = log.at('children done');
    for (const child of [0, 1])
      need(log.count(`child ${child} works 1`) === 1 && log.at(`child ${child} tear_down`) < done, step,
        'a child did not handle the mail that it had accepted, or skipped tear_down');
    // The gate and the watcher are all that is left.
    need([...log.heaps.values()].filter(({ released: [at] }) => at > done).length === 2, step,
      'a child was done before its heap was released');
  };
}

const text = readFileSync(join(programs, 'actor-incarnation-retirement-v1.json'));
assert.equal(createHash('sha256').update(text).digest('hex'), SHA256, 'the scenarios are the shared ones');
const { vectors } = JSON.parse(text);
assert.deepEqual(vectors.map(({ id }) => id), Object.keys(RECORDED));

const REFUSED = /which general actors do not support yet/;
// A copy of a program with other text in some places.
const source = (name, ...changes) => {
  const path = join(work, `${name}.atto`);
  let text = readFileSync(join(programs, `${name.split('.')[0]}.atto`), 'utf8');
  for (const [from, to] of changes) {
    assert.equal(text.split(from).length, 2, `${from} in ${name}`);
    text = text.replace(from, to);
  }
  writeFileSync(path, text);
  return path;
};
async function compile(path, name) {
  const object = join(work, `${name}.o`);
  if (emit) {
    const { stdout } = await run(compiler, [emit, path], { encoding: 'buffer', maxBuffer: 1 << 26 });
    writeFileSync(object, stdout);
  } else {
    await run(compiler, ['--emit-nominal-llvm-v1', path, '-o', join(work, `${name}.ll`)]);
    await run(clang, ['-Wno-override-module', '-O1', '-c', join(work, `${name}.ll`), '-o', object]);
  }
  return object;
}
const probed = join(work, 'cxx');
writeFileSync(probed, `#!/bin/sh
for each; do case "$each" in */NativeSourceRootV1.cpp) exec ${process.env.CXX ?? 'clang++'} -include '${join(programs, 'heap-probe.hpp')}' "$@";; esac; done
exec ${process.env.CXX ?? 'clang++'} "$@"
`);
chmodSync(probed, 0o755);
async function build(name) {
  const { source: from = name, fill } = PROGRAMS[name];
  const path = fill ? source(`${from}.${name}`, fill) : join(programs, `${from}.atto`);
  const object = await compile(path, name);
  // The objects are not shared with other tests: these have the probe.
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), object, join(work, name)],
    { env: { ...process.env, CXX: probed, SANITIZE: option('sanitize', '0'), ATTO_RUNTIME_OBJECTS: join(work, 'runtime') } });
}
async function execute(name, lanes, round) {
  const path = join(work, `${name}-${lanes}-${round}.log`), file = openSync(path, 'w');
  const child = spawn(join(work, name, 'native-cli'), ['--carriers', lanes, ...(PROGRAMS[name].options ?? []), '--'],
    { stdio: ['ignore', file, file], timeout: 120000 });
  const code = await new Promise((done, failed) => child.on('error', failed).on('close', (status, signal) => done(signal ?? status)));
  closeSync(file);
  const output = readFileSync(path, 'utf8'), log = new Log(output);
  assert.equal(code, PROGRAMS[name].code, `${name} on ${lanes} carriers\n${output}`);
  for (const { id, released } of log.heaps.values()) assert.equal(released.length, 1, `${name}: releases of heap ${id}\n${output}`);
  return log;
}
// Waits for all of them, also after a failure, so that nothing still writes files.
const all = async (started) => {
  const failed = (await Promise.allSettled(started)).find(({ status }) => status === 'rejected');
  if (failed) throw failed.reason;
};
const result = (check, log) => {
  try {
    check(log);
    return [CONFORMS];
  } catch (gap) {
    if (!(gap instanceof Gap)) throw gap;
    return [`GAP at ${gap.step}`, gap.message];
  }
};

try {
  // Nothing that a general actor can own points into its heap after its end.
  // Files, sockets, channels and requests are refused in a receive, here by one
  // example. A task is accepted and ends with the heap: task.atto shows that.
  await compile(source('pin.none', ['statement PIN', 'statement'], ['PIN', '']), 'pin-none');
  await assert.rejects(compile(source('pin.channel', ['statement PIN', 'statement'], ['PIN', 'val c = Channel<int>.bounded(1);']), 'pin-channel'),
    REFUSED, 'a general actor can own a channel now: replay the scenarios with a pin');
  // A thread has copies, where the compiler accepts one.
  // About a second of work; the sanitizers make each round much slower.
  const fill = ['ROUNDS', option('sanitize', '0') === '0' ? '200000000' : '10000000'];
  const threads = await compile(source('thread.accepted', fill), 'thread-accepted').then(() => true, (failure) => {
    assert.match(failure.stderr.toString(), REFUSED);
    return false;
  });
  if (threads) PROGRAMS.thread = { code: 0, source: 'thread', fill, options: ['--threads', '1'] };

  const [first, ...others] = Object.keys(PROGRAMS);
  await build(first); // compiles the shared runtime objects
  await all(others.map(build));
  const logs = Object.fromEntries(Object.keys(PROGRAMS).map((name) => [name, []]));
  for (let round = 0; round < rounds; ++round)
    for (const lanes of carriers)
      await all(Object.keys(PROGRAMS).map(async (name) => logs[name].push(await execute(name, lanes, round))));

  for (const log of logs.thread ?? []) {
    const done = log.at('worker done');
    assert(log.lines[done + 1].startsWith('thread limit reached'), `the thread ended too early to show anything\n${log.lines.join('\n')}`);
    assert(log.heaps.get(1).released[0] < done && log.heaps.get(2).released[0] < done, 'a thread kept the heap of its actor');
  }

  const counts = {}, wrong = [];
  for (const { id, kind, actions } of vectors) {
    let found = [[NO_PINS, 'nothing outside a general actor can hold its memory']];
    if (SCENARIOS[id]) {
      const [program, check] = SCENARIOS[id];
      found = logs[program].map((log) => result(check, log));
    } else assert(actions.includes('take pin 0.0'), `${id} has no check`);
    const [verdict, reason] = found.find(([each]) => each !== RECORDED[id]) ?? found[0];
    const step = / at (.*)$/.exec(verdict)?.[1];
    assert(!step || step === 'expected outcome' || actions.includes(step), `${id} has no step "${step}"`);
    console.log(`retirement-v1 | ${id} | ${kind} | ${verdict}${reason ? `: ${reason}` : ''}`);
    counts[verdict.split(' at ')[0]] = (counts[verdict.split(' at ')[0]] ?? 0) + 1;
    if (verdict !== RECORDED[id]) wrong.push(`${id}: recorded "${RECORDED[id]}", found "${verdict}"`);
  }
  assert.deepEqual(wrong, []);
  logs.task.forEach(tasksEndWithTheirHeap);
  [...logs.subtree, ...logs['isolated-subtree']].forEach(wholeSubtree);
  console.log(`ATTO_ACTOR_RETIREMENT_AS_RECORDED ${Object.entries(counts).map(([verdict, n]) => `${verdict.toLowerCase().replaceAll(' ', '_')}=${n}`).join(' ')} `
    + `threads=${threads ? 'copies' : 'refused'} carriers=${carriers} rounds=${rounds} sanitized=${option('sanitize', '0')}`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
