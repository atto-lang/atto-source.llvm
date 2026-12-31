#!/usr/bin/env node
// Upgrades one live general actor in a running compiled program.
//
//   node tests/general_actor_upgrade_v1.mjs --compiler PATH [--sanitize 1] [--carriers 2,8] [--rounds 2]
//   --emit emit-hosted-nominal-object-v1    for a compiler that writes objects itself
//   --image-compiler PATH, --image-emit     build the images with another compiler
import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, realpathSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
const root = resolve(import.meta.dirname, '..');
const programs = join(root, 'tests/fixtures/general-actor-upgrade-v1');
const forProgram = { compiler: resolve(option('compiler')), emit: option('emit') };
const forImages = option('image-compiler') ? { compiler: resolve(option('image-compiler')), emit: option('image-emit') } : forProgram;
const clang = option('cc', 'clang');
const sanitize = option('sanitize', '0');
const run = promisify(execFile);
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-actor-upgrade-'));
const v1 = readFileSync(join(programs, 'v1.atto'), 'utf8');
const v2 = readFileSync(join(programs, 'v2.atto'), 'utf8');
const fleet = readFileSync(join(programs, 'fleet.atto'), 'utf8');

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

const change = (text, ...pairs) => {
  for (const [from, to] of pairs) {
    assert(text.includes(from), `the program no longer contains: ${from}`);
    text = text.replaceAll(from, to);
  }
  return text;
};
// Each of these differs from v1 in one thing that a live actor cannot take.
const refused = {
  'mutable-field': change(v1, ['val ActorRef<Log> log;', 'let ActorRef<Log> log;']),
  'renamed-field': change(v1, ['int total = 0', 'int sum = 0'], ['s.total', 's.sum']),
  'new-field': change(v1, ['let int total = 0;', 'let int total = 0;\n  let int extra = 0;']),
  'field-order': change(v1, ['let int total = 0;\n  let String label = "none";', 'let String label = "none";\n  let int total = 0;']),
  'init-argument': change(v1, ['init(ActorRef<Log> log)', 'init(ActorRef<Log> log, int first)'], ['spawn Counter(log)', 'spawn Counter(log, 1)']),
  'one-at-a-time': change(v1, ['define actor Counter', 'define serial actor Counter']),
  // Every field keeps its name and type name; only a type inside it differs (atto-cbc21 HU17).
  'state-nested-field': change(v1, ['Cents { scale: int }', 'Cents { digits: int }']),
  'state-nested-type': change(v1, ['Cents { scale: int }', 'Cents { scale: bool }']),
  'state-nested-variant': change(v1, ['{ Cents { scale: int }, Whole }', '{ Cents { scale: int }, Whole, Tenths }']),
  'no-counter': change(v1, ['define actor Counter', 'define actor Meter'], ['spawn Counter', 'spawn Meter']),
};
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

async function compile(name, source, { compiler, emit }) {
  const guest = join(work, `${name}.atto`), object = join(work, `${name}.o`);
  writeFileSync(guest, source);
  if (emit) {
    const { stdout } = await run(compiler, [emit, guest], { encoding: 'buffer', maxBuffer: 1 << 26 });
    writeFileSync(object, stdout);
  } else {
    await run(compiler, ['--emit-nominal-llvm-v1', guest, '-o', join(work, `${name}.ll`)]);
    await run(clang, ['-Wno-override-module', '-O2', '-fPIC', '-c', join(work, `${name}.ll`), '-o', object]);
  }
  return object;
}
async function image(name, source) {
  const path = join(work, `${name}.image`);
  await run('bash', [join(root, 'scripts/build-actor-image.sh'), await compile(name, source, forImages), path]);
  return { path, sha256: createHash('sha256').update(readFileSync(path)).digest('hex') };
}
async function program(name, source) {
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), await compile(name, source, forProgram), join(work, name)],
    { env: { ...process.env, ATTO_ACTOR_UPGRADE: '1', SANITIZE: sanitize } });
  return join(work, name, 'native-cli');
}

// The running program: its lines, and the operator's end of the socket.
class Running {
  constructor(binary, carriers) {
    this.child = spawn(binary, ['--carriers', carriers, '--actor-control-fd', '3', '--'], { stdio: ['pipe', 'pipe', 'pipe', 'pipe'] });
    this.lines = []; this.answers = []; this.errors = ''; this.waiting = [];
    const split = (stream, into) => {
      let rest = '';
      stream.setEncoding('utf8').on('data', (text) => {
        const parts = (rest + text).split('\n');
        rest = parts.pop();
        into.push(...parts);
        this.wake();
      });
    };
    split(this.child.stdout, this.lines);
    split(this.child.stdio[3], this.answers);
    this.child.stdio[3].on('error', () => {});
    this.child.stderr.setEncoding('utf8').on('data', (text) => { this.errors += text; });
    this.exit = new Promise((done) => this.child.on('close', (code, signal) => { this.closed = true; this.wake(); done(code ?? signal); }));
  }
  wake() { for (const check of this.waiting.splice(0)) check(); }
  async until(what, ready) {
    const limit = Date.now() + 60000;
    for (;;) {
      const value = ready();
      if (value) return value;
      assert(!this.closed && Date.now() < limit, `${what}\nprogram output:\n${this.lines.join('\n')}\n${this.errors}`);
      await new Promise((next) => { this.waiting.push(next); setTimeout(next, 500).unref(); });
    }
  }
  send(line) { this.child.stdin.write(`${line}\n`); }
  line(text) { return this.until(`no line "${text}"`, () => this.lines.includes(text)); }
  async ask(request) {
    this.child.stdio[3].write(`${request}\n`);
    const last = await this.until(`no answer to "${request}"`, () => this.answers.findIndex((line) => /^(ok|error)/.test(line)) + 1);
    return this.answers.splice(0, last);
  }
  async done(request, answer) { assert.deepEqual(await this.ask(request), [answer], request); }
  async actor(type) {
    const line = (await this.ask('actors')).find((each) => each.startsWith('actor ') && each.split(' ')[2] === type);
    if (!line) return undefined;
    const [, id, , ...fields] = line.split(' ');
    return { id, ...Object.fromEntries(fields.map((field) => field.split('=')).map(([key, value]) => [key, Number(value ?? 1)])) };
  }
  async adopted(type, generation) {
    for (const limit = Date.now() + 60000; ;) {
      const actor = await this.actor(type);
      if (actor.adopted === generation) return actor;
      assert(Date.now() < limit, `${type} did not take up generation ${generation}`);
    }
  }
  async leases(id) {
    const line = (await this.ask('images')).find((each) => each.startsWith(`image ${id} `));
    return Number(line.split('leases=')[1]);
  }
  async load({ path, sha256 }) {
    const [answer] = await this.ask(`load ${sha256} ${path}`);
    assert.match(answer, /^ok image=\d+$/);
    return Number(answer.split('=')[1]);
  }
  async finish(code = 0) {
    this.send('end');
    assert.equal(await this.exit, code, this.errors);
  }
}

// These scenarios run the fleet program; the others run v1.
const fleets = new Set(['a type is rolled out by share']);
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
    await app.done(`rollout 1 ${other} 100 7 0 Worker`, 'error 2 INCOMPATIBLE');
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
  // The operator goes away; the program does not notice.
  async 'operator disconnects'(app) {
    app.child.stdio[3].end();
    app.send('add'); await app.line('log1 v1 none 1');
    await app.finish();
  },
};

try {
  const binary = await program('v1', v1), fleetBinary = await program('fleet', fleet);
  const images = {};
  await Promise.all(Object.entries({
    v2, ...refused, ...unloadable,
    fleet2: change(fleet, ['"v1 worker', '"v2 worker']),
    fleetState: change(fleet, ['let int jobs = 0;', 'let int jobs = 0;\n  let bool busy = false;']),
  }).map(async ([name, source]) => { images[name] = await image(name, source); }));
  const text = join(work, 'text.image');
  writeFileSync(text, 'not a shared object');
  images.text = { path: text, sha256: createHash('sha256').update('not a shared object').digest('hex') };
  const carriers = option('carriers', '1,2,8').split(','), rounds = Number(option('rounds', '2'));
  const cases = carriers.flatMap((count) => Array.from({ length: rounds }, () => Object.keys(scenarios).map((name) => [name, count])).flat());
  const total = cases.length;
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let next; (next = cases.shift());) {
      const [name, count] = next, app = new Running(fleets.has(name) ? fleetBinary : binary, count);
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
