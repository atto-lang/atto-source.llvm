#!/usr/bin/env node
// Deploys to the live actors of a compiled program with the atto-deploy command.
//
//   node tests/atto_deploy_general_actors_v1.mjs --deploy PATH --compiler PATH [--emit MODE]
//        [--sanitize 1] [--carriers 1,8] [--rounds 2] [--only TEXT]
import assert from 'node:assert/strict';
import { createHash, randomBytes } from 'node:crypto';
import { chmodSync, existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { spawn } from 'node:child_process';
import { connect } from 'node:net';
import { join, resolve } from 'node:path';
import { change, clang, forImages, forProgram, image, option, program, root, run, Running, sanitize, work } from './general_actor_harness_v1.mjs';

const client = resolve(option('deploy'));
const [crew, shop] = ['crew', 'shop'].map((name) => readFileSync(join(root, `tests/fixtures/general-actor-upgrade-v1/${name}.atto`), 'utf8'));
// The command builds images with the compiler that this test uses for them.
Object.assign(process.env, { CLANG: clang, ATTO_LLVM: forImages.compiler, ATTO_CRANELIFT: forImages.compiler });
const fromSource = (name) => ['--source', join(work, `${name}.atto`), '--compiler', forImages.emit ? 'atto-cranelift' : 'atto-llvm'];
const pause = (ms) => new Promise((next) => setTimeout(next, ms));
const sockets = mkdtempSync('/tmp/atto-crew.'); // a socket path may have 103 bytes
process.env.ATTO_DEPLOY_DIR = join(sockets, 'd');

// A program with its endpoint, and the operator's commands for it.
class Crew extends Running {
  constructor(binary, carriers, { directory, options = [], service } = {}) {
    if (!service) directory ??= mkdtempSync(join(sockets, 'p'));
    const socket = service ? undefined : join(directory, 'ctl');
    super(binary, carriers, options, service ? ['--actor-control-service', service] : ['--actor-control-socket', socket]);
    Object.assign(this, { directory, socket: socket ?? join(process.env.ATTO_DEPLOY_DIR, service, `${this.child.pid}.sock`), jobs: 0 });
  }
  // The reply of one command, whose exit status must be `code`.
  async deploy(code, ...args) {
    const result = await run(client, [args[0], '--socket', this.socket, ...args.slice(1)], { encoding: 'utf8' })
      .then((ok) => ({ ...ok, code: 0 }), (error) => error);
    assert.equal(result.code, code, `${args.join(' ')}\n${result.stdout}\n${result.stderr}\n${this.errors}`);
    return result.stdout + result.stderr;
  }
  async worker(code, verb, ...args) { return this.deploy(code, verb, '--cohort', 'Worker', ...args); }
  stage(code, { path, sha256 }, cohort = 'Worker') { return this.deploy(code, 'stage', '--cohort', cohort, '--image', path, '--sha256', sha256); }
  async inspect(cohort = 'Worker') {
    const fields = {};
    let found = '';
    for (const line of (await this.deploy(0, 'inspect')).trim().split('\n')) {
      const [key, value] = line.split('\t');
      if (key === 'cohort') found = value;
      else if (found === cohort || key === 'images') fields[key] = value;
    }
    return fields;
  }
  async until_(what, ready) {
    for (const limit = Date.now() + 60000; ;) {
      const value = await ready();
      if (value) return value;
      assert(Date.now() < limit, `${what}\n${this.lines.slice(-20).join('\n')}\n${this.errors}`);
      await pause(10);
    }
  }
  // One job for each of the eight workers. Returns the version that did each.
  async work() {
    this.send('all');
    const job = ++this.jobs;
    const done = await this.until_(`job ${job} is not done`, () => {
      const found = this.lines.slice(this.forgotten).map((line) => /^(\w+) worker (\d) job (\d+)$/.exec(line)).filter((match) => match && Number(match[3]) === job);
      return found.length >= 8 && found;
    });
    assert.deepEqual(done.map((match) => match[2]).sort(), ['0', '1', '2', '3', '4', '5', '6', '7'], 'every worker did its job once and kept its count');
    return done.map((match) => match[1]);
  }
  // Messages whose answers do not matter.
  async push(line) { this.send(line); ++this.jobs; }
  async raw(text, { end = false } = {}) {
    const socket = connect(this.socket);
    let reply = '';
    socket.setEncoding('utf8').on('data', (more) => { reply += more; });
    const closed = new Promise((next) => socket.on('close', next).on('error', next));
    socket.write(text);
    if (end) socket.end();
    await closed;
    return reply;
  }
  refused() { return this.lines.filter((line) => line.startsWith('main CLOSED: ')).length; }
  async kill() { this.child.kill('SIGKILL'); await this.exit; }
}
const all = (version) => Array(8).fill(version);
// The digest of the runtime that this checkout gives a program, as the harness builds it.
const runtime = async (env) => (await run('bash', [join(root, 'scripts/runtime-code.sh')],
  { encoding: 'utf8', env: { ...process.env, SANITIZE: sanitize, ATTO_ACTOR_BOUNDARY: '1', ...env } })).stdout.trim();
const count = (versions, version) => versions.filter((each) => each === version).length;
const digest = (name) => images[name].sha256;

const images = {}, binaries = {};
const scenarios = {
  async 'a version is staged, tried, taken back and promoted'(app) {
    const before = await app.inspect();
    assert.deepEqual([before.actor_type, before.members, before.on_candidate, before.stable, before.candidate, before.images], ['Worker', '8', '0', 'host', 'none', '0']);
    assert.deepEqual(await app.work(), all('v1'));
    await app.stage(0, images.v2);
    assert.equal((await app.inspect()).candidate, digest('v2'));
    assert.deepEqual(await app.work(), all('v1'), 'staging moves nobody');
    await app.worker(1, 'promote');
    await app.stage(1, images.v3);
    await app.worker(0, 'traffic', '--percent', '50');
    const half = await app.inspect();
    assert.equal(half.candidate_bps, '5000');
    assert.equal(count(await app.work(), 'v2'), Number(half.on_candidate));
    await app.worker(0, 'rollback');
    assert.deepEqual(await app.work(), all('v1'));
    await app.worker(0, 'traffic', '--percent', '100');
    assert.deepEqual(await app.work(), all('v2'));
    await app.worker(1, 'abort');
    await app.worker(0, 'promote');
    const after = await app.inspect();
    assert.deepEqual([after.stable, after.candidate, after.on_candidate, after.stable_unhealthy], [digest('v2'), 'none', '0', '0']);
    assert.deepEqual(await app.work(), all('v2'));
    app.send('new'); await app.line('v2 worker 8 job 1');
    // The next version replaces it, and nothing keeps the old one loaded.
    await app.stage(0, images.v3);
    await app.worker(0, 'traffic', '--percent', '100');
    await app.worker(0, 'promote');
    assert.deepEqual(await app.work(), all('v3'));
    await app.until_('the old version stays loaded', async () => (await app.inspect()).images === '1');
    await app.finish();
  },
  async 'a version is built from its source'(app) {
    writeFileSync(join(work, 'broken.atto'), 'define module crew as\n');
    assert.match(await app.deploy(0, 'inspect'), new RegExp(`^runtime_code\\t${await runtime()}$`, 'm'), 'the runtime of this checkout');
    await app.worker(2, 'stage', ...fromSource('broken'));
    await app.worker(1, 'stage', ...fromSource('otherState'));
    assert.deepEqual([(await app.inspect()).candidate, (await app.inspect()).images], ['none', '0']);
    await app.worker(0, 'stage', ...fromSource('v2'));
    await app.worker(0, 'traffic', '--percent', '100');
    assert.deepEqual(await app.work(), all('v2'));
    await app.worker(0, 'promote');
    let over = false;
    const ended = app.worker(0, 'canary', ...fromSource('v3'), '--steps', '50,100', '--samples', '4', '--step-timeout', '60').finally(() => { over = true; });
    ended.catch(() => {});
    while (!over) await app.work();
    await ended;
    assert.deepEqual(await app.work(), all('v3'));
    await app.finish();
  },
  async 'types are deployed one by one'(app) {
    await app.stage(0, images.v2, 'Late');
    await app.deploy(0, 'traffic', '--cohort', 'Late', '--percent', '100');
    await app.deploy(0, 'promote', '--cohort', 'Late');
    assert.equal((await app.inspect('Late')).stable, digest('v2'), 'no actor of this type exists yet');
    await pause(50); // the endpoint unloads what nobody uses
    app.send('late'); await app.line('v2 late 8');
    assert.deepEqual(await app.work(), all('v1'));
    assert.equal((await app.inspect()).stable, 'host');
    await app.finish();
  },
  async 'state moves with the version and back'(app) {
    await app.work();
    await app.stage(0, images.state);
    await app.worker(0, 'traffic', '--percent', '100');
    assert.deepEqual(await app.work(), all('v2'));
    await app.worker(0, 'rollback');
    assert.deepEqual(await app.work(), all('v1'));
    await app.worker(0, 'abort');
    await app.stage(0, images.oneWay);
    await app.worker(1, 'traffic', '--percent', '50');
    await app.worker(0, 'traffic', '--percent', '100');
    assert.deepEqual(await app.work(), all('v2'));
    await app.worker(1, 'rollback');
    await app.worker(0, 'promote');
    assert.deepEqual(await app.work(), all('v2'));
    await app.finish();
  },
  async 'a rollback to the state from before the upgrade'(app) {
    const back = async (code, lose, counts) => {
      const before = await app.inspect(), said = await app.worker(code, 'rollback', '--lose-changes', String(lose));
      if (counts) for (const [key, value] of Object.entries(counts)) assert.match(said, new RegExp(`^${key}\t${value}$`, 'm'));
      else assert.deepEqual(await app.inspect(), before, 'a refused request changes nothing');
      return said;
    };
    await app.work();
    // The way back in the code is not needed for it.
    await app.stage(0, images.oneWay);
    await app.worker(0, 'traffic', '--percent', '100');
    for (let n = 0; n < 3; ++n) assert.deepEqual(await app.work(), all('v2'));
    await app.worker(1, 'rollback');
    assert.match(await back(1, 2), /actor \d+ has changed its state 3 times since the upgrade/);
    assert.deepEqual(await app.work(), all('v2'), 'none went back');
    await back(0, 4, { restored: 8, carried: 0, moved_to_stable: 8 });
    Object.assign(app, { jobs: 1, forgotten: app.lines.length }); // the four others
    assert.deepEqual(await app.work(), all('v1'));
    assert.equal((await app.inspect()).on_candidate, '0');
    await back(0, 0, { restored: 0, carried: 0, moved_to_stable: 0 });
    // An actor that started on the new version has no earlier state.
    await app.worker(0, 'traffic', '--percent', '100');
    app.send('new'); await app.line('v2 worker 8 job 1');
    assert.match(await back(1, 9), /has none from before the upgrade/);
    await back(1, 0);
    await app.finish();
  },
  async 'the state from before the upgrade after a plain rollback'(app) {
    await app.work();
    await app.stage(0, images.state);
    await app.worker(0, 'traffic', '--percent', '50');
    const moved = Number((await app.inspect()).on_candidate);
    await app.work();
    await app.worker(0, 'traffic', '--percent', '100');
    app.send('new'); await app.line('v2 worker 8 job 1');
    await app.work();
    await app.worker(0, 'rollback');
    await app.worker(0, 'abort');
    assert.deepEqual(await app.work(), all('v1'), 'the work since is kept');
    await app.worker(1, 'rollback', '--lose-changes', '1');
    const said = await app.worker(0, 'rollback', '--lose-changes', '3');
    assert.match(said, /^restored\t8$/m);
    // Those that moved first were given their state one job earlier.
    const before = app.lines.length;
    app.send('all');
    const jobs = await app.until_('no jobs', () => {
      const last = app.lines.slice(before).map((line) => /^v1 worker \d job (\d+)$/.exec(line)?.[1]).filter(Boolean);
      return last.length === 8 && last;
    });
    assert.deepEqual([jobs.filter((job) => job === '2').length, jobs.filter((job) => job === '3').length], [moved, 8 - moved]);
    await app.stage(0, images.v2);
    await app.worker(0, 'canary', '--steps', '100', '--samples', '1000', '--step-timeout', '60', '--wait', '0');
    assert.match(await app.worker(2, 'rollback', '--lose-changes', '3'), /a canary is running/);
    await app.worker(0, 'rollback');
    await app.finish();
  },
  async 'a canary promotes a good version'(app) {
    await app.work();
    await app.stage(0, images.v2);
    const ended = app.worker(0, 'canary', '--steps', '50,100', '--samples', '4', '--step-timeout', '60').then(() => true);
    let over = false;
    void ended.then(() => { over = true; }, () => { over = true; });
    while (!over) await app.work();
    await ended;
    const after = await app.inspect();
    assert.deepEqual([after.stable, after.candidate, after.canary, after.canary_failures], [digest('v2'), 'none', 'promoted', '0']);
    assert.deepEqual(await app.work(), all('v2'));
    await app.finish();
  },
  async 'a canary takes a bad version back'(app) {
    await app.work();
    await app.stage(0, images.panics);
    const ended = app.worker(1, 'canary', '--steps', '100', '--samples', '1000', '--step-timeout', '60');
    await app.until_('the canary has not started', async () => (await app.inspect()).canary === 'running');
    await app.worker(1, 'traffic', '--percent', '0', '--epoch', '1');
    app.send('all');
    await ended;
    const after = await app.inspect();
    assert.deepEqual([after.stable, after.candidate, after.canary, after.candidate_bps], ['host', 'none', 'rolled-back', '0']);
    app.send('new'); await app.line('v1 worker 8 job 1');
    await app.until_('the bad version stays loaded', async () => (await app.inspect()).images === '0');
    // The next version starts from a clean record, and a stopped canary drops it.
    await app.stage(0, images.v2);
    await app.worker(0, 'canary', '--steps', '100', '--samples', '1000', '--step-timeout', '60', '--wait', '0');
    await app.worker(0, 'rollback');
    assert.equal((await app.inspect()).candidate, 'none');
    await app.worker(0, 'canary', '--steps', '100', '--samples', '1', '--step-timeout', '1').catch(() => {});
    await app.finish();
  },
  async 'faulty actors are reported'(app) {
    await app.work();
    await app.stage(0, images.fails);
    await app.worker(0, 'traffic', '--percent', '100');
    await app.until_('no failed migration is reported', async () => (await app.inspect()).candidate_unhealthy === '8');
    assert.deepEqual(await app.work(), all('v1'), 'they keep their old code');
    await app.worker(0, 'rollback');
    await app.worker(0, 'abort');
    assert.equal((await app.inspect()).stable_unhealthy, '0');
    await app.finish();
  },
  // UPGRADE-06 in atto-spec conformance/actor-hot-upgrade-v1.json.
  async 'only actors can be deployed'(app) {
    const main = (body) => `\npub fnc main(): int { ${body} }\n`;
    for (const [name, source] of Object.entries({
      functions: `pub fnc worker(int n): int { return n * 2; }\n${main('return worker(4);')}`,
      class: `define class Worker as\n  let int n = 1;\n  pub twice(): int { return self.n * 2; }\nend\n${main('val w = new Worker(); return w.twice();')}`,
    })) {
      writeFileSync(join(work, `${name}.atto`), source);
      assert.match(await app.worker(2, 'stage', ...fromSource(name)), /has no general actors to load; no action taken/, name);
    }
    const after = await app.inspect();
    assert.deepEqual([after.stable, after.candidate, after.epoch, after.images], ['host', 'none', '1', '0']);
    assert.deepEqual(await app.work(), all('v1'));
    await app.worker(0, 'stage', ...fromSource('v2')); // the same command takes an actor
    await app.finish();
  },
  async 'what cannot be done is refused'(app) {
    await app.stage(1, { ...images.v2, sha256: digest('v3') });
    await app.stage(1, images.otherState);
    await app.worker(1, 'promote');
    await app.worker(1, 'abort');
    await app.worker(1, 'traffic', '--percent', '10');
    await app.stage(1, images.noLate, 'Late');
    await app.stage(0, images.v2);
    await app.worker(1, 'traffic', '--percent', '10', '--epoch', '7');
    const after = await app.inspect();
    assert.deepEqual([after.stable, after.candidate_bps, after.epoch], ['host', '0', '1']);
    assert.equal(after.images, '1', 'refused versions are not kept');
    assert.deepEqual(await app.work(), all('v1'));
    await app.finish();
  },
  async 'an operation runs once'(app) {
    await app.stage(0, images.v2);
    const ask = (...fields) => app.raw(`atto-deploy-control/1\t${fields.join('\t')}\n`);
    const [, space, sequence] = /^operation\t(\d+):(\d+)$/m.exec(await ask('issue', 'Worker'));
    const id = [space, sequence];
    assert.match(await ask('receipt', 'Worker', ...id), /OUTCOME_UNKNOWN/);
    // This reply is lost: nobody reads it.
    const deaf = connect(app.socket);
    deaf.on('error', () => {}).write(`atto-deploy-control/1\ttraffic\tWorker\t${id.join('\t')}\t1\t10000\n`);
    await app.until_('the change has not run', async () => (await ask('receipt', 'Worker', ...id)).includes('\tOK\n'));
    deaf.destroy();
    const again = await ask('traffic', 'Worker', ...id, 1, 10000);
    assert.match(again, /\nran\t1\nreplayed\t1\n/);
    assert.match(again, /\nmoved_to_candidate\t8\n/);
    assert.match(await ask('traffic', 'Worker', ...id, 1, 0), /OPERATION_CONFLICT/);
    assert.match(await ask('traffic', 'Worker', space, 999, 1, 0), /INVALID_ARGUMENT/);
    assert.deepEqual(await app.work(), all('v2'));
    await app.finish();
  },
  // A client that says nothing holds up neither the program nor its exit.
  async 'a silent client holds nothing up'(app) {
    const silent = connect(app.socket);
    silent.on('error', () => {}).write('atto-deploy-control/1\tinsp');
    await pause(100);
    const began = Date.now();
    for (let i = 0; i < 20; ++i) await app.work();
    assert.equal((await app.inspect()).members, '8', 'the next client is served when the first has had its time');
    assert(Date.now() - began < 30000);
    for (const bad of ['\n', 'GET / HTTP/1.1\r\n\r\n', 'atto-deploy-control/1\tinspect\nx\n', 'atto-deploy-control/1\tins\0pect\n', randomBytes(5000).toString('latin1')])
      assert(!(await app.raw(bad, { end: true })).includes('\tOK\n'), JSON.stringify(bad.slice(0, 40)));
    const last = connect(app.socket);
    last.on('error', () => {}).write('atto');
    await pause(100);
    await app.finish();
    silent.destroy(); last.destroy();
    assert(!existsSync(app.socket));
  },
};
scenarios['the types that a new source changes are found and deployed'] = async (app) => {
  const compiler = ['--compiler', forImages.emit ? 'atto-cranelift' : 'atto-llvm'];
  const read = async (...args) => {
    const { stdout } = await run(client, ['changed', ...args, ...compiler], { encoding: 'utf8' });
    return Object.fromEntries(stdout.trim().split('\n').slice(1).map((line) => line.split('\t'))
      .map(([state, name]) => (['main', 'runtime'].includes(state) ? [state, name] : [name, state])));
  };
  const changed = (from, to) => read('--from', join(work, `${from}.atto`), '--source', join(work, `${to}.atto`));
  const runs = (to) => read('--socket', app.socket, '--source', join(work, `${to}.atto`)); // compared with the process
  assert.deepEqual(await changed('crew', 'crew'), { Worker: 'unchanged', Late: 'unchanged', main: 'unchanged' });
  assert.deepEqual(await changed('crew', 'v2'), { Worker: 'changed', Late: 'changed', main: 'unchanged' });
  const renamed = await changed('crew', 'noLate');
  assert.deepEqual([renamed.Late, renamed.Later], ['removed', 'added']);
  // `worker` is called only by Worker. `named` is called by Late, and by Worker through `worker`.
  const label = change(crew, ['"v1 worker "', 'worker() + " "'], ['"v1 late "', 'named("late") + " "'],
    ['define actor Worker as', 'fnc named(String what): String { return "v1 " + what; }\nfnc worker(): String { return named("worker"); }\ndefine actor Worker as']);
  const sources = { label, labelWorker: change(label, ['named("worker")', 'named("WORKER")']), labelBoth: change(label, ['"v1 "', '"v2 "']) };
  for (const [name, source] of Object.entries(sources)) writeFileSync(join(work, `${name}.atto`), source);
  assert.deepEqual(await changed('label', 'labelWorker'), { Worker: 'changed', Late: 'unchanged', main: 'unchanged' });
  assert.deepEqual(await changed('label', 'labelBoth'), { Worker: 'changed', Late: 'changed', main: 'unchanged' });
  // The folder of a source does not count.
  const folder = mkdtempSync(join(work, 'folder-'));
  writeFileSync(join(folder, 'other.atto'), crew);
  assert.deepEqual(await read('--from', join(work, 'crew.atto'), '--source', join(folder, 'other.atto')), { Worker: 'unchanged', Late: 'unchanged', main: 'unchanged' });
  if (forImages !== forProgram) return app.finish(); // another compiler than the program's
  assert.deepEqual(await runs('crew'), { Worker: 'unchanged', Late: 'unchanged', main: 'unchanged' });
  const withRuntime = async (env) => read('--socket', app.socket, '--source', join(work, 'crew.atto'), '--runtime', await runtime(env));
  assert.deepEqual(await withRuntime(), { Worker: 'unchanged', Late: 'unchanged', main: 'unchanged', runtime: 'unchanged' });
  assert.equal((await withRuntime({ ATTO_ACTOR_BOUNDARY: '0' })).runtime, 'changed', 'another build of the runtime');
  // Deploying what it names is the whole release.
  await app.work();
  const release = await runs('state');
  assert.deepEqual(release, { Worker: 'changed', Late: 'unchanged', main: 'unchanged' });
  for (const type of Object.keys(release).filter((name) => release[name] === 'changed')) {
    await app.deploy(0, 'stage', '--cohort', type, ...fromSource('state'));
    await app.deploy(0, 'traffic', '--cohort', type, '--percent', '100');
    assert.equal((await runs('state'))[type], 'changed', 'a candidate is not yet what the type runs');
    await app.deploy(0, 'promote', '--cohort', type);
  }
  assert.deepEqual(await app.work(), all('v2'));
  assert.equal((await app.inspect('Late')).stable, 'host');
  assert.deepEqual(await runs('state'), { Worker: 'unchanged', Late: 'unchanged', main: 'unchanged' });
  assert.deepEqual(await runs('crew'), { Worker: 'changed', Late: 'unchanged', main: 'unchanged' });
  app.send('late'); await app.line('v1 late 8');
  await app.finish();
};

// One command for several processes. `busy` are the ones that get messages.
function together(apps, busy, ...args) {
  const child = spawn(client, [args[0], '--cohort', 'Worker', ...apps.flatMap((app) => ['--socket', app.socket]), ...args.slice(1)]);
  const ended = { child, text: '' };
  for (const stream of [child.stdout, child.stderr]) stream.setEncoding('utf8').on('data', (more) => { ended.text += more; });
  ended.load = (async () => { while (ended.code === undefined) { for (const app of busy) await app.work(); await pause(5); } })();
  ended.exit = new Promise((done) => child.on('close', async (code, signal) => { ended.code = code ?? signal; await ended.load; done(ended.code); }));
  return ended;
}
const stageAll = async (apps, version) => { for (const app of apps) await app.stage(0, version); };
const canary = (...more) => ['canary', '--steps', '50,100', '--samples', '4', '--step-timeout', '60', ...more];

// Where the shared rule puts a customer, worked out apart from the runtime:
// contracts/v1/hot-deploy/key-vectors-v1.txt in atto-common-source.
const word = (value) => BigInt.asUintN(64, value);
const customerKey = (customer) => typeof customer === 'bigint' ? word(customer)
  : BigInt(`0x${createHash('sha256').update(customer, 'utf8').digest('hex').slice(0, 16)}`);
function bucket(version, customer) {
  let z = word((customerKey(customer) ^ BigInt(`0x${version.sha256.slice(0, 16)}`)) + 0x9e3779b97f4a7c15n);
  z = word((z ^ (z >> 30n)) * 0xbf58476d1ce4e5b9n);
  z = word((z ^ (z >> 27n)) * 0x94d049bb133111ebn);
  return Number((z ^ (z >> 31n)) % 10000n);
}
const names = ['ann', 'bob', 'chloé', 'dan', '', 'fay'], numbers = [-1n, 0n, 1n, 2n, 3n, 2n ** 63n - 1n];
// The share at which one of these two customers has the version, and the other not.
const between = (version, a, b) => Math.floor((bucket(version, a) + bucket(version, b) + 1) / 2);
const percent = (share) => (share / 100).toFixed(2);
// Asks every actor of the shop. All carts of one customer must run one version,
// unless a canary may be moving them between two answers.
async function customers(app, { moving = false } = {}) {
  const from = app.lines.length;
  app.send('all');
  const answers = await app.until_('the shop does not answer', () => app.lines.length >= from + 18 && app.lines.slice(from));
  assert.equal(answers.length, 18, answers.join('\n'));
  const found = { cart: {}, account: {} };
  for (const answer of answers) {
    const [, version, kind, name] = /^(v\d) (cart|account) (.*?)(?: \d+)?$/.exec(answer);
    assert(moving || [undefined, version].includes(found[kind][name]), `the carts of "${name}" run two versions\n${answers.join('\n')}`);
    found[kind][name] = version;
  }
  return found;
}
const split = (version, share, all) => Object.fromEntries(all.map((each) => [String(each), bucket(version, each) < share ? 'v2' : 'v1']));

// These run the program whose actors belong to customers.
const shops = {
  async 'the actors of a customer move together'(app) {
    const { shopV2: version } = images;
    for (const cohort of ['Cart', 'Account']) await app.deploy(0, 'stage', '--cohort', cohort, '--image', version.path, '--sha256', version.sha256, '--key-argument', '1');
    assert.equal((await app.inspect('Cart')).key, 'argument:1');
    const last = between(version, 'ann', 'bob');
    for (const share of [1, 2000, 5000, 8000, 10000, 0, last]) {
      for (const cohort of ['Cart', 'Account']) await app.deploy(0, 'traffic', '--cohort', cohort, '--percent', percent(share));
      const found = await customers(app), expected = { cart: split(version, share, names), account: split(version, share, numbers) };
      assert.deepEqual(found, expected, `share ${share}`);
      // The two reserved carts belong to nobody yet.
      const carts = 2 * count(Object.values(expected.cart), 'v2') + (share === 10000 ? 2 : 0);
      assert.deepEqual([(await app.inspect('Cart')).members, (await app.inspect('Cart')).on_candidate], ['14', String(carts)]);
    }
    const expected = split(version, last, names);
    assert.notEqual(expected.ann, expected.bob);
    const from = app.lines.length;
    app.send('new');
    await app.until_('no new carts', () => app.lines.length === from + 2);
    assert.deepEqual(app.lines.slice(from).sort(), [`${expected.ann} cart ann 1`, `${expected.bob} cart bob 1`].sort());
    await app.finish();
    assert.deepEqual(app.lines.slice(from + 2).sort(), [`${expected.ann} cart ann 1`, `${expected.bob} cart bob 1`].sort(), 'reserved carts get their version with their customer');
  },
  async 'customers keep their state'(app) {
    const { shopState: version } = images, share = between(version, 'ann', 'bob');
    const stage = ['stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, '--key-argument', '1'];
    await app.deploy(0, ...stage);
    let over = false;
    const ended = app.deploy(0, 'canary', '--cohort', 'Cart', '--steps', `${percent(share)},100`, '--samples', '1', '--step-timeout', '60').finally(() => { over = true; });
    ended.catch(() => {});
    while (!over) await customers(app, { moving: true });
    await ended;
    assert.deepEqual((await customers(app)).cart, split(version, 10000, names));
    const after = await app.inspect('Cart');
    assert.deepEqual([after.stable, after.candidate, after.key], [version.sha256, 'none', undefined]);
    await app.finish();
    assert(app.lines.includes('v2 cart ann 1'));
  },
  async 'a reserved cart changes its state when it learns its customer'(app) {
    const { shopState: version } = images, share = between(version, 'ann', 'bob'), expected = split(version, share, names);
    await app.deploy(0, 'stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, '--key-argument', '1');
    await app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', percent(share));
    assert.deepEqual((await customers(app)).cart, expected);
    const from = app.lines.length;
    await app.finish();
    assert.deepEqual(app.lines.slice(from).sort(), [`${expected.ann} cart ann 1`, `${expected.bob} cart bob 1`].sort());
  },
  async 'a reserved cart handles the mail it got before its customer chose another version'(app) {
    const { shopMail: version } = images, share = between(version, 'ann', 'bob');
    await app.deploy(0, 'stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, '--key-argument', '1');
    await app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', percent(share));
    const from = app.lines.length;
    await app.finish();
    assert.deepEqual(app.lines.slice(from).sort(), ['v1 cart ann 1', 'v1 cart bob 1'], 'the version that the mail was sent to handles it');
  },
  async 'a key that cannot be used is refused'(app) {
    const { shopV2: version } = images;
    const stage = (code, ...more) => app.deploy(code, 'stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, ...more);
    await stage(1, '--key-argument', '3'); // it takes two
    await stage(2, '--key-argument', '0');
    for (const name of ['nobody', 'Customer', 'customer,number', 'none', '1st', '-1', '']) await stage(2, '--key-argument', name);
    await app.deploy(2, 'canary', '--cohort', 'Cart', '--key-argument', '1', '--steps', '100', '--samples', '1', '--step-timeout', '1');
    const ask = (...fields) => app.raw(`atto-deploy-control/1\t${fields.join('\t')}\n`);
    const issue = async () => /^operation\t(\d+):(\d+)$/m.exec(await ask('issue', 'Cart')).slice(1);
    for (const key of ['argument:0', 'argument:', 'argument:x', 'argument:-1', 'argument:18446744073709551616', 'address', '', '1'])
      assert.match(await ask('stage', 'Cart', ...await issue(), 1, version.sha256, version.path, key), /INVALID_ARGUMENT\nran\t0/, key);
    assert.match(await ask('stage', 'Cart', ...await issue(), 1, version.sha256, version.path, 'argument:18446744073709551615'), /INVALID_ARGUMENT\nran\t1/);
    assert.equal((await app.inspect('Cart')).candidate, 'none');
    const id = await issue();
    assert.match(await ask('stage', 'Cart', ...id, 1, version.sha256, version.path, 'argument:2'), /\tOK\nran\t1\nreplayed\t0/);
    assert.match(await ask('stage', 'Cart', ...id, 1, version.sha256, version.path, 'argument:2'), /\tOK\nran\t1\nreplayed\t1/);
    for (const other of [['argument:1'], []]) assert.match(await ask('stage', 'Cart', ...id, 1, version.sha256, version.path, ...other), /OPERATION_CONFLICT/);
    assert.equal((await app.inspect('Cart')).key, 'argument:2');
    await app.deploy(0, 'abort', '--cohort', 'Cart');
    // Without a key each cart is chosen by itself again.
    await stage(0);
    assert.equal((await app.inspect('Cart')).key, undefined);
    await app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', '100');
    assert.deepEqual(Object.values((await customers(app)).cart), Array(6).fill('v2'));
    await app.finish();
  },
  async 'an argument is chosen by its name'(app) {
    const { shopV2, shopRenamed } = images, share = between(shopV2, 'ann', 'bob');
    const stage = (version, code, name) => app.deploy(code, 'stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, '--key-argument', name);
    assert.deepEqual([(await app.inspect('Cart')).arguments, (await app.inspect('Account')).arguments], ['customer:String,number:int', 'customer:int,tier:other']);
    for (const [code, name] of [[2, 'tier'], [1, '2'], [1, '3'], [0, 'customer']]) // an enum is not a key, also by position
      await app.deploy(code, 'stage', '--cohort', 'Account', '--image', shopV2.path, '--sha256', shopV2.sha256, '--key-argument', name);
    await stage(shopV2, 0, 'number');
    assert.equal((await app.inspect('Cart')).key, 'argument:2');
    await app.deploy(0, 'abort', '--cohort', 'Cart');
    await stage(shopV2, 0, 'customer');
    assert.equal((await app.inspect('Cart')).key, 'argument:1');
    await app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', percent(share));
    assert.deepEqual((await customers(app)).cart, split(shopV2, share, names));
    await app.deploy(0, 'rollback', '--cohort', 'Cart');
    await app.deploy(0, 'abort', '--cohort', 'Cart');
    // A version may call it something else. The name in use counts.
    await stage(shopRenamed, 2, 'buyer');
    await stage(shopRenamed, 0, 'customer');
    assert.equal((await app.inspect('Cart')).arguments, 'customer:String,number:int');
    await app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', '100');
    await app.deploy(0, 'promote', '--cohort', 'Cart');
    assert.equal((await app.inspect('Cart')).arguments, 'buyer:String,number:int');
    await stage(shopV2, 2, 'customer');
    await stage(shopV2, 0, 'buyer');
    await app.finish();
  },
  async 'a version built from source is tried by customer'(app) {
    await app.deploy(2, 'canary', '--cohort', 'Cart', ...fromSource('shopV2'), '--key-argument', 'nobody', '--steps', '100', '--samples', '1', '--step-timeout', '60');
    assert.equal((await app.inspect('Cart')).candidate, 'none');
    await app.deploy(0, 'stage', '--cohort', 'Cart', ...fromSource('shopV2'), '--key-argument', 'customer');
    assert.equal((await app.inspect('Cart')).key, 'argument:1');
    await app.finish();
  },
  async 'every process chooses the same customers'(app, start) {
    const { shopV2: version } = images, other = await start(binaries.shop);
    const both = (code, verb, ...args) => app.deploy(code, verb, '--socket', other.socket, '--cohort', 'Cart', ...args);
    const stage = ['--image', version.path, '--sha256', version.sha256];
    await app.deploy(0, 'stage', '--cohort', 'Cart', ...stage, '--key-argument', '1');
    await both(2, 'stage', ...stage);
    await both(2, 'stage', ...stage, '--key-argument', '2');
    assert.equal((await other.inspect('Cart')).candidate, 'none');
    await both(0, 'stage', ...stage, '--key-argument', 'customer');
    for (const share of [3000, between(version, 'ann', 'bob')]) {
      await both(0, 'traffic', '--percent', percent(share));
      for (const each of [app, other]) assert.deepEqual((await customers(each)).cart, split(version, share, names));
    }
    for (const each of [app, other]) await each.finish();
  },
};

// A shop whose carts take an enum. The new version knows one of its two messages,
// at another position. Each reserved cart has one message of either kind.
const orders = {
  async 'old mail of reserved carts stays with the old version'(app) {
    const { ordersV2: version } = images, share = between(version, 'ann', 'bob'), expected = split(version, share, names);
    await app.deploy(0, 'stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, '--key-argument', '1');
    // At 100 percent the reserved carts are to change too, and wait with their old mail.
    for (const each of [10000, 0, 10000, share]) {
      await app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', percent(each));
      assert.deepEqual((await customers(app)).cart, split(version, each, names), `share ${each}`);
    }
    const from = app.lines.length;
    await app.finish();
    assert.deepEqual(app.lines.slice(from).sort(), ['v1 cart ann 1', 'v1 cart bob 1', `${expected.ann} cart ann 2`, `${expected.bob} cart bob 2`].sort());
  },
  async 'a customer with old mail finishes it and then changes'(app) {
    const { ordersV2: version } = images;
    await app.deploy(0, 'stage', '--cohort', 'Cart', '--image', version.path, '--sha256', version.sha256, '--key-argument', '1');
    // Up to 200 messages are always on their way, until the cart has changed and refuses them.
    const from = app.lines.length;
    let sent = 0;
    const more = () => { for (; sent < app.lines.length - from + 200; ++sent) app.send('old'); };
    more();
    const ended = app.deploy(0, 'traffic', '--cohort', 'Cart', '--percent', '100');
    ended.catch(() => {});
    for (const limit = Date.now() + 60000; !app.refused(); await pause(0)) {
      assert(Date.now() < limit, `the cart does not change\n${app.errors}`);
      more();
    }
    await ended;
    await app.until_('a message is lost', () => app.lines.length - from >= sent);
    // The version that knows a message handled it, or its sender was told.
    const handled = app.lines.slice(from).filter((line) => line.startsWith('v'));
    assert(handled.length > 0);
    assert.deepEqual(handled, handled.map((_, i) => `v1 cart ann ${i + 1}`));
    assert.equal(handled.length + app.refused(), sent);
    await app.until_('a cart does not change', async () => (await app.inspect('Cart')).on_candidate === '14');
    assert.deepEqual((await customers(app)).cart, split(version, 10000, names));
    await app.deploy(0, 'promote', '--cohort', 'Cart');
    await app.finish();
  },
};

// "long" gives one worker a job of four seconds, and "held" one of a minute. The versions store their count
// under other names, so that worker cannot change before the job has ended.
const slow = (source, version) => change(source,
  ['  receive(ActorMail<int> mail): void using state.write {\n', `  susp receive(ActorMail<int> mail): void using state.write {
    if mail.value >= 100 do
      defer stdio.println("${version} closed");
      stdio.println("${version} waits");
      await process.sleep_async(mail.value * 40);
    fi
`], ['    if order eq "new" do', '    if order eq "long" do a.send(100); fi\n    if order eq "held" do a.send(1500); fi\n    if order eq "new" do']);
// Once every actor has changed, or has given up doing so.
async function drained(app) {
  return app.until_('actors still change', async () => {
    const { draining, receives_cancelled, messages_lost } = await app.inspect();
    return draining === '0' && { draining, receives_cancelled, messages_lost };
  });
}
const late = {
  async 'actors that finish old work are counted until they change'(start) {
    const app = await start(binaries.slow), { path, sha256 } = images.slowV2;
    app.send('long'); await app.line('v1 waits');
    await app.worker(0, 'stage', '--image', path, '--sha256', sha256);
    assert.equal((await app.inspect()).draining, '0');
    await app.worker(0, 'traffic', '--percent', '100');
    const { draining, on_candidate } = await app.inspect();
    // On a slow computer the job may be over by now.
    assert(draining === '1' || app.lines.some((line) => line.startsWith('v1 worker 100 job ')), `draining=${draining}`);
    assert.equal(on_candidate, '8');
    assert.deepEqual(await drained(app), { draining: '0', receives_cancelled: '0', messages_lost: '0' });
    app.send('all'); await app.line('v2 worker 0 job 2');
    await app.finish();
    assert.equal(app.errors, '');
  },
  async 'lost messages are counted'(start) {
    const app = await start(binaries.slow, ['--actor-drain-ms', '200', '--actor-drain-policy', 'cancel']), { path, sha256 } = images.slowMail;
    // An actor has at most 64 receives at once, so six messages stay in its mailbox.
    for (let i = 0; i < 70; ++i) app.send('held');
    await app.until_('the worker does not take 64 messages', () => app.lines.filter((line) => line === 'v1 waits').length === 64);
    app.send('new'); await app.line('v1 worker 8 job 1'); // everything before it has been sent
    await app.worker(0, 'stage', '--image', path, '--sha256', sha256);
    await app.worker(0, 'traffic', '--percent', '100');
    await app.until_('the worker does not change', () => app.errors.endsWith('\n'));
    assert.deepEqual(await drained(app), { draining: '0', receives_cancelled: '64', messages_lost: '6' });
    await app.worker(0, 'promote');
    assert.equal((await app.inspect()).messages_lost, '6', 'a promotion keeps the count');
    await app.finish();
  },
  async 'a deploy decides that late actors give way'(start) {
    const app = await start(binaries.slow, ['--actor-drain-ms', '200']);
    const stage = (version, ...more) => app.worker(0, 'stage', '--image', version.path, '--sha256', version.sha256, ...more);
    await app.work();
    await stage(images.slowV2, '--drain-policy', 'cancel');
    assert.equal((await app.inspect()).drain, 'cancel');
    app.send('long'); await app.line('v1 waits');
    await app.worker(0, 'traffic', '--percent', '100');
    await app.worker(0, 'promote'); // the worker keeps the policy that it was moved with
    assert.equal((await app.inspect()).drain, undefined);
    await app.until_('the worker does not change', () => app.errors.endsWith('\n'));
    assert.equal(app.errors, 'actor Worker changes its code late: receives cancelled=1 messages lost=0\n');
    await app.line('v1 closed'); // the report comes first
    assert.deepEqual(await drained(app), { draining: '0', receives_cancelled: '1', messages_lost: '0' });
    assert.deepEqual(await app.work(), all('v2'), 'the count moved along');
    // The next deploy has not asked for it, and the program was not started so.
    await stage(images.slowV3);
    assert.equal((await app.inspect()).drain, undefined);
    assert.equal((await app.inspect()).receives_cancelled, '0', 'the count starts again with each deploy');
    app.send('long'); await app.line('v2 waits');
    await app.worker(0, 'traffic', '--percent', '100');
    await app.until_('the worker does not give up', () => app.errors.includes('Worker did not finish its receives in time and keeps its old code'));
    assert.equal((await app.inspect()).candidate_unhealthy, '1');
    assert.deepEqual(await drained(app), { draining: '0', receives_cancelled: '0', messages_lost: '0' });
    assert.equal(app.errors.match(/changes its code late/g).length, 1);
    await app.finish();
    assert(app.lines.some((line) => line.startsWith('v2 worker 100 job ')), 'the old job ended on the old code');
  },
  async 'late actors give way in a canary and on the way back'(start) {
    const app = await start(binaries.slow, ['--actor-drain-ms', '200']);
    const stage = (version) => app.worker(0, 'stage', '--image', version.path, '--sha256', version.sha256, '--drain-policy', 'cancel');
    await stage(images.slowV2);
    app.send('long'); await app.line('v1 waits');
    let over = false;
    const ended = app.worker(0, ...canary()).finally(() => { over = true; });
    ended.catch(() => {});
    while (!over) await app.work();
    await ended;
    await app.until_('the worker does not change', () => app.lines.includes('v1 closed') && app.errors.includes('receives cancelled=1'));
    assert.deepEqual(await app.work(), all('v2'));
    await stage(images.slowV3);
    await app.worker(0, 'traffic', '--percent', '100');
    assert.deepEqual(await app.work(), all('v3'));
    app.send('long'); await app.line('v3 waits');
    await app.worker(0, 'rollback');
    await app.until_('the worker does not go back', () => app.lines.includes('v3 closed') && app.errors.match(/receives cancelled=1/g).length === 2);
    assert.deepEqual(await app.work(), all('v2'));
    await app.worker(0, 'abort');
    await app.finish();
    assert(!app.lines.some((line) => / worker 100 /.test(line)));
  },
  async 'a deploy decides that late actors keep their code'(start) {
    const app = await start(binaries.slow, ['--actor-drain-ms', '200', '--actor-drain-policy', 'cancel']);
    const stage = (...more) => app.worker(0, 'stage', '--image', images.slowV2.path, '--sha256', images.slowV2.sha256, ...more);
    await stage('--drain-policy', 'roll-back');
    assert.equal((await app.inspect()).drain, 'roll-back');
    app.send('long'); await app.line('v1 waits');
    await app.worker(0, 'traffic', '--percent', '100');
    await app.until_('the worker does not give up', () => app.errors.endsWith('\n'));
    assert.equal(app.errors, 'actor Worker did not finish its receives in time and keeps its old code\n');
    await app.until_('the job is lost', () => app.lines.some((line) => line.startsWith('v1 worker 100 job ')));
    await app.worker(0, 'rollback');
    await app.worker(0, 'abort');
    // The program was started with the other policy, and that counts again.
    await stage();
    const waits = app.lines.length;
    app.send('long'); await app.until_('no second job', () => app.lines.slice(waits).includes('v1 waits'));
    await app.worker(0, 'traffic', '--percent', '100');
    await app.until_('the worker does not change', () => app.errors.includes('changes its code late: receives cancelled=1 messages lost=0'));
    await app.finish();
  },
  async 'a drain policy that cannot be used is refused'(start) {
    const app = await start(binaries.slow), other = await start(binaries.slow), version = images.slowV2;
    const given = ['--image', version.path, '--sha256', version.sha256];
    for (const policy of ['wait', 'Cancel', '']) await app.worker(2, 'stage', ...given, '--drain-policy', policy);
    await app.worker(2, 'traffic', '--percent', '100', '--drain-policy', 'cancel');
    await app.worker(2, ...canary('--drain-policy', 'cancel'));
    const ask = (...fields) => app.raw(`atto-deploy-control/1\t${fields.join('\t')}\n`);
    const issue = async () => /^operation\t(\d+):(\d+)$/m.exec(await ask('issue', 'Worker')).slice(1);
    const stage = (id, ...more) => ask('stage', 'Worker', ...id, 1, version.sha256, version.path, ...more);
    for (const more of [['drain:'], ['drain:wait'], ['cancel'], ['drain:cancel', 'drain:cancel'], ['drain:cancel', 'drain:roll-back'], ['drain:cancel', ''], ['argument:1', 'argument:1']])
      assert.match(await stage(await issue(), ...more), /INVALID_ARGUMENT\nran\t0/, more.join());
    assert.equal((await app.inspect()).candidate, 'none');
    const id = await issue();
    assert.match(await stage(id, 'drain:cancel'), /\tOK\nran\t1\nreplayed\t0/);
    assert.match(await stage(id, 'drain:cancel'), /\tOK\nran\t1\nreplayed\t1/);
    for (const more of [[], ['drain:roll-back']]) assert.match(await stage(id, ...more), /OPERATION_CONFLICT/);
    // All processes of a deploy treat their actors the same.
    const both = (code, ...args) => app.worker(code, 'stage', '--socket', other.socket, ...given, ...args);
    await both(2);
    await both(2, '--drain-policy', 'roll-back');
    assert.equal((await other.inspect()).candidate, 'none');
    await both(0, '--drain-policy', 'cancel');
    assert.equal((await other.inspect()).drain, 'cancel');
    for (const each of [app, other]) await each.finish();
  },
};

// These run the program several times, some on one store.
const restarts = {
  async 'a canary in several processes promotes in all of them'(start) {
    const apps = [await start(binaries.crew), await start(binaries.crew), await start(binaries.crew)];
    const ended = together(apps, apps, ...canary(...fromSource('v2')));
    assert.equal(await ended.exit, 0, ended.text);
    assert.equal(ended.text.match(/^outcome\tpromoted$/gm).length, 3, ended.text);
    for (const app of apps) { assert.deepEqual(await app.work(), all('v2')); await app.finish(); }
  },
  async 'one bad process takes the version back from all of them'(start) {
    const apps = [await start(binaries.crew), await start(binaries.crew), await start(binaries.crew)];
    await apps[2].work(); // the version fails only in actors that have worked before
    await stageAll(apps, images.panics);
    // Messages only until the first failure: afterwards each actor has worked.
    const ended = together(apps, [], ...canary());
    await apps[0].until_('the canary has not started', async () => (await Promise.all(apps.map((app) => app.inspect()))).every((each) => each.canary === 'running'));
    await apps[2].push('all');
    assert.equal(await ended.exit, 1, ended.text);
    assert.match(ended.text, /taking the new version back everywhere/);
    assert.equal(ended.text.match(/^outcome\trolled-back$/gm).length, 3, ended.text);
    for (const app of apps) {
      const after = await app.inspect();
      assert.deepEqual([after.stable, after.candidate, after.candidate_bps], ['host', 'none', '0']);
      await app.finish();
    }
  },
  async 'without the command every process goes back'(start) {
    const apps = [await start(binaries.crew), await start(binaries.crew)];
    await stageAll(apps, images.v2);
    const ended = together(apps, [apps[0]], 'canary', '--steps', '50,100', '--samples', '4', '--step-timeout', '3');
    await apps[0].until_('the first process does not wait', async () => (await apps[0].inspect()).canary_waiting === '1');
    const [waits, other] = [await apps[0].inspect(), await apps[1].inspect()];
    // One without an actor in this step has nothing to wait for. That is rare: 1 process in 256.
    assert.deepEqual([waits.canary_step, other.canary_step, other.canary_waiting], ['1/2', '1/2', other.on_candidate === '0' ? '1' : '0'], 'the other process has not passed the step');
    ended.child.kill('SIGKILL');
    await ended.exit;
    for (const app of apps) {
      await app.until_('the version stays', async () => (await app.inspect()).canary === 'rolled-back');
      assert.deepEqual(await app.work(), all('v1'));
    }
    // What they refuse together changes nothing in any of them.
    await apps[0].stage(0, images.v2);
    const refused = together(apps, [], ...canary());
    assert.equal(await refused.exit, 2, refused.text);
    assert.equal((await apps[0].inspect()).candidate_bps, '0');
    for (const app of apps) await app.finish();
  },
  async 'the processes of a service are found by its name'(start, directory) {
    const service = `crew-${randomBytes(4).toString('hex')}`;
    const call = async (code, ...args) => {
      const result = await run(client, [...args, '--service', service], { encoding: 'utf8' }).then((ok) => ({ ...ok, code: 0 }), (error) => error);
      assert.equal(result.code, code, `${args.join(' ')}\n${result.stdout}\n${result.stderr}`);
      return result.stdout + result.stderr;
    };
    const fresh = (options = []) => start(binaries.crew, options, service);
    const listed = (text) => [...text.matchAll(/^process\t(.*)$/gm)].map((match) => match[1]).sort();
    assert.match(await call(2, 'inspect'), /no process of service/);
    // All at once: none of them takes the socket of another for a dead one.
    const apps = await Promise.all([fresh(), fresh(), fresh(), fresh()]);
    assert.deepEqual(listed(await call(0, 'inspect', '--expect', '4')), apps.map((app) => app.socket).sort());
    const other = await start(binaries.crew, [], `${service}-2`); // another service
    const image = ['--image', images.v2.path, '--sha256', images.v2.sha256];
    assert.match(await call(2, 'stage', '--cohort', 'Worker', ...image, '--expect', '5'), /4 processes of service .* found, not 5/);
    await call(0, 'stage', '--cohort', 'Worker', ...image);
    await call(0, 'traffic', '--cohort', 'Worker', '--percent', '100');
    for (const app of apps) assert.deepEqual(await app.work(), all('v2'));
    assert.deepEqual(await other.work(), all('v1'));
    await call(0, 'rollback', '--cohort', 'Worker');

    // One dies. It is missed until another starts, which also clears its socket away.
    const gone = apps.pop();
    await gone.kill();
    assert(existsSync(gone.socket));
    await call(2, 'promote', '--cohort', 'Worker');
    assert.match(await call(2, 'inspect'), /outcome\tunreachable/);
    apps.push(await fresh());
    assert(!existsSync(gone.socket));
    // The new one lacks the version that the others have staged.
    await call(2, 'traffic', '--cohort', 'Worker', '--percent', '50');
    await call(0, 'stage', '--cohort', 'Worker', ...image);
    await call(0, 'traffic', '--cohort', 'Worker', '--percent', '100');
    await call(0, 'promote', '--cohort', 'Worker');
    for (const app of apps) { assert.deepEqual(await app.work(), all('v2')); await app.finish(); }
    assert(apps.every((app) => !existsSync(app.socket)), 'a program that ends removes its socket');
    await call(2, 'inspect');
    await other.finish();
    // A store belongs to one process, found by name or not.
    const store = join(directory, 'store');
    mkdirSync(store, { mode: 0o700 });
    await (await fresh(['--actor-store', store])).finish();
    for (const [options, why] of [[['--actor-control-service', 'Crew'], /needs a name/],
      [['--actor-control-service', service, '--actor-control-socket', join(directory, 's')], /use one of/],
      [['--actor-store', store], /needs --actor-control-socket or --actor-control-service/]]) {
      const failed = await run(binaries.crew, [...options, '--'], { encoding: 'utf8' }).then(() => assert.fail('started'), (error) => error);
      assert.match(failed.stderr, why);
    }
  },
  async 'promoted versions survive a restart'(start, directory) {
    const store = join(directory, 'store');
    mkdirSync(store, { mode: 0o700 });
    const options = ['--actor-store', store, '--actor-confirm-ms', '50'];
    let app = await start(binaries.crew, options);
    for (const [cohort, version] of [['Worker', images.state], ['Late', images.v2]]) {
      await app.stage(0, version, cohort);
      await app.deploy(0, 'traffic', '--cohort', cohort, '--percent', '100');
      await app.deploy(0, 'promote', '--cohort', cohort);
    }
    await app.stage(0, images.v3); // never promoted
    await app.worker(0, 'traffic', '--percent', '100');
    await app.kill();
    // No actor of Late exists for a while, and its version stays all the same.
    app = await start(binaries.crew, options);
    assert.deepEqual(await app.work(), all('v2'));
    await app.until_('the start is not confirmed', async () => !(await app.inspect('Late')).unconfirmed_starts);
    const late = await app.inspect('Late');
    assert.deepEqual([late.members, late.stable, late.after_restart], ['0', digest('v2'), digest('v2')]);
    assert.equal((await app.inspect()).stable, digest('state'));
    await pause(200);
    app.send('late'); await app.line('v2 late 8');
    app.send('new'); await app.line('v2 worker 8 job 1');
    // Another version on top of the stored one.
    await app.stage(0, images.v2onState);
    await app.worker(0, 'traffic', '--percent', '100');
    await app.worker(0, 'promote');
    assert.deepEqual(await app.work(), all('v4'));
    await app.finish();
    for (let i = 0; i < 5; ++i) {
      app = await start(binaries.crew, options);
      assert.deepEqual(await app.work(), all('v4'), 'a program that returns has started well');
      await app.finish();
    }
    // An ordinary release replaces what was deployed to the one before it.
    app = await start(binaries.release, options);
    assert.deepEqual(await app.work(), all('v9'));
    assert.equal((await app.inspect()).after_restart, 'host');
    await app.finish();
    app = await start(binaries.crew, options);
    assert.deepEqual(await app.work(), all('v1'));
    await app.finish();
  },
  async 'only signed versions are taken'(start, directory) {
    const call = async (...args) => (await run(client, args, { encoding: 'utf8' })).stdout;
    const keys = Object.fromEntries(await Promise.all(['ours', 'next', 'theirs'].map(async (name) => {
      const path = join(directory, `${name}.pem`), line = (await call('keygen', '--out', path, '--name', name)).match(/^trusted\t(.*)$/m)[1];
      const sign = async (image, cohort = 'Worker') => (await call('sign', '--key', path, '--cohort', cohort, '--sha256', image.sha256)).match(/^signature\t(.*)$/m)[1];
      return [name, { path, line, sign }];
    })));
    const trust = (name, ...lines) => { const path = join(directory, name); writeFileSync(path, lines.join('\n'), { mode: 0o644 }); return ['--actor-control-trust', path]; };
    const [ours, both, others] = [trust('1', '# who may deploy', '', keys.ours.line, ''), trust('2', keys.ours.line, keys.next.line), trust('3', keys.next.line)];
    const store = join(directory, 'store');
    mkdirSync(store, { mode: 0o700 });
    const kept = ['--actor-store', store, '--actor-confirm-ms', '50'];
    let app = await start(binaries.crew, [...ours, ...kept]);
    assert.deepEqual([(await app.inspect()).trusted_keys, (await app.inspect('Late')).trusted_keys], ['1', '1']);
    const ask = (...words) => app.raw(['atto-deploy-control/1', ...words].join('\t') + '\n');
    const { v2, v3 } = images;
    const space = (await ask('issue', 'Worker')).match(/^operation\t(\d+):\d+$/m)[1], id = [space, 1, 1];
    const stage = (image, ...rest) => ask('stage', 'Worker', ...id, image.sha256, image.path, ...rest);

    // Refused before any code of the image is loaded, whatever else is right.
    const good = await keys.ours.sign(v2);
    for (const [why, ...rest] of [['no signature'], ['no signature, other options', 'drain:cancel'],
      ['another key', `signature:${await keys.theirs.sign(v2)}`], ['for another actor type', `signature:${await keys.ours.sign(v2, 'Late')}`],
      ['for another image', `signature:${await keys.ours.sign(v3)}`], ['cut short', `signature:${good.slice(2)}`],
      ['upper case', `signature:${good.toUpperCase()}`], ['nothing signed', `signature:${'0'.repeat(128)}`]])
      assert.match(await stage(v2, ...rest), /^atto-deploy-control\/1\t1\tINVALID_ARTIFACT\nran\t0\nerror\t/, why);
    // The longest request there is. What the actor type takes from a customer is another question.
    assert.match(await stage(v2, 'argument:1', 'drain:roll-back', `signature:${good}`), /\t7\tINVALID_ARGUMENT\n(reason\t.*\n)?ran\t1\n/);
    id[1] = (await ask('issue', 'Worker')).match(/^operation\t\d+:(\d+)$/m)[1];
    for (const rest of [['signature:'], [`signature:${good}`, `signature:${good}`]]) assert.match(await stage(v2, ...rest), /\t7\tINVALID_ARGUMENT\n/);
    assert.deepEqual([(await app.inspect()).images, (await app.inspect()).candidate], ['0', 'none']);
    assert.match(await app.stage(2, v2), /takes only signed images/);
    // None of that used the operation up. A request that is sent again needs its signature again.
    const whole = ['drain:cancel', `signature:${good}`];
    assert.match(await stage(v2, ...whole), /\t0\tOK\nran\t1\nreplayed\t0\n/);
    assert.match(await stage(v2, 'drain:cancel'), /\t1\tINVALID_ARTIFACT\nran\t0\n/);
    assert.match(await stage(v2, ...whole.reverse()), /\t0\tOK\nran\t1\nreplayed\t1\n/);
    await app.worker(0, 'abort');
    const args = (key, image) => ['--image', image.path, '--sha256', image.sha256, '--sign-with', key.path];
    await app.worker(1, 'stage', ...args(keys.theirs, v2));
    await app.worker(0, 'stage', ...args(keys.ours, v2));
    await app.worker(0, 'traffic', '--percent', '100');
    await app.worker(0, 'promote');
    assert.deepEqual(await app.work(), all('v2'));
    const after = await app.inspect();
    assert.deepEqual([after.stable, after.after_restart], [digest('v2'), digest('v2')]);
    await app.worker(0, 'canary', ...fromSource('v3'), '--sign-with', keys.ours.path, '--steps', '100', '--samples', '1', '--step-timeout', '1', '--wait', '0');
    await app.worker(0, 'rollback');
    await app.kill();

    // The next process checks the stored image again.
    const begins = async (options, version, restart, reported = version === 'v1') => {
      app = await start(binaries.crew, [...options, ...kept]);
      assert.deepEqual(await app.work(), all(version));
      assert.equal((await app.inspect()).after_restart, restart);
      assert.equal(/actor Worker starts on the program's own version: no trusted key signed the stored one/.test(app.errors), reported, app.errors);
      await app.finish();
    };
    await begins(ours, 'v2', digest('v2'));
    await begins(both, 'v2', digest('v2'));
    await begins(others, 'v1', 'host');
    await begins(ours, 'v2', digest('v2'));
    await begins([], 'v2', digest('v2'));
    await begins(ours, 'v2', digest('v2')); // a start without keys keeps the signature
    // Someone who can write to the store still cannot bring in an image.
    const record = join(store, 'Worker.record'), signed = readFileSync(record, 'utf8');
    assert.match(signed, /\nsignature\t[0-9a-f]{128}\noperation\t\d+:\d+\tpromote\t\d+\nend\n$/);
    writeFileSync(join(store, `${v3.sha256}.image`), readFileSync(v3.path));
    for (const text of [signed.replace(digest('v2'), digest('v3')), signed.replace(digest('v2'), digest('v3')).replace(/signature.*\n/, '')]) {
      writeFileSync(record, text);
      await begins(ours, 'v1', 'host');
    }
    await begins([], 'v3', digest('v3'));

    // A process that cannot check a signature does not take it, and the command knows that before it sends one.
    app = await start(binaries.crew);
    assert.equal((await app.inspect()).trusted_keys, '0');
    id[0] = (await ask('issue', 'Worker')).match(/^operation\t(\d+):\d+$/m)[1];
    assert.match(await stage(v2, `signature:${good}`), /^atto-deploy-control\/1\t7\tINVALID_ARGUMENT\nran\t0\nerror\tno keys are trusted here/);
    assert.equal((await app.inspect()).images, '0');
    await app.worker(0, 'stage', ...args(keys.ours, v2));
    await app.finish();

    // No check, no start.
    const socket = ['--actor-control-socket', join(directory, 'other')];
    for (const [options, why] of [[[...trust('4', keys.ours.line, 'hello'), ...socket], /--actor-control-trust needs .*: line 2 is not one/],
      [[...trust('5', '# nobody'), ...socket], /--actor-control-trust needs a file/], [['--actor-control-trust', join(directory, 'none'), ...socket], /--actor-control-trust needs a file/],
      [ours, /--actor-control-trust needs --actor-control-socket/], [[...ours, '--actor-control-fd', '3'], /--actor-control-trust needs --actor-control-socket/]]) {
      const other = new Running(binaries.crew, '1', [], options);
      assert.notEqual(await other.exit, 0, options.join(' '));
      assert.match(other.errors, why);
    }
  },
  async 'a version that never starts well is given up'(start, directory) {
    const store = join(directory, 'store');
    mkdirSync(store, { mode: 0o700 });
    const options = ['--actor-store', store, '--actor-confirm-ms', '600000'];
    let app = await start(binaries.crew, options);
    await app.stage(0, images.v2);
    await app.worker(0, 'traffic', '--percent', '100');
    await app.worker(0, 'promote');
    await app.kill();
    for (const expected of ['v2', 'v2', 'v2', 'v1']) {
      app = await start(binaries.crew, options);
      assert.deepEqual(await app.work(), all(expected));
      await app.kill();
    }
    // A damaged copy is reported and never run.
    app = await start(binaries.crew, options);
    await app.stage(0, images.v2);
    await app.worker(0, 'traffic', '--percent', '100');
    await app.worker(0, 'promote');
    await app.kill();
    for (const name of readdirSync(store).filter((each) => each.endsWith('.image'))) { chmodSync(join(store, name), 0o600); writeFileSync(join(store, name), 'damaged'); }
    app = await start(binaries.crew, options);
    assert.deepEqual(await app.work(), all('v1'));
    assert.match(app.errors, /^actor Worker starts on the program's own version: its stored version is not usable$/m);
    // One process for each store and each socket.
    for (const [args, words] of [
      [['--actor-control-socket', join(directory, 'other'), '--actor-store', store], /another process uses the --actor-store directory/],
      [['--actor-control-socket', app.socket], /--actor-control-socket needs/],
      [['--actor-control-socket', 'relative'], /--actor-control-socket needs/],
      [['--actor-control-socket', join(directory, 'other'), '--actor-store', join(directory, 'missing')], /--actor-store needs an absolute directory/],
      [['--actor-store', store], /--actor-store needs --actor-control-socket/],
      [['--actor-control-socket', join(directory, 'other'), '--actor-control-fd', '3'], /use one of/],
      [['--actor-control-socket', join(directory, 'other'), '--actor-confirm-ms', '0'], /invalid --actor-confirm-ms/],
    ]) {
      const other = new Running(binaries.crew, '1', [], args);
      assert.notEqual(await other.exit, 0, args.join(' '));
      assert.match(other.errors, words);
    }
    await app.finish();
  },
};

try {
  binaries.crew = await program('crew', crew); // also compiles the runtime that the other shares
  const order = '-> { stdio.println("v1 cart " + line); }';
  const ordersV1 = change(shop, ['define actor Cart as', 'define enum Order { Old, Now }\ndefine actor Cart as'],
    ['receive(ActorMail<int> mail): void using state.write {\n    val String line', 'receive(ActorMail<Order> mail): void using state.write {\n    val String line'],
    ['stdio.println("v1 cart " + line);', `do match mail.value over\n      on Old ${order}\n      on Now ${order}\n    end`],
    ...[...'abcdef'].flatMap((each) => [1, 2].map((number) => [`${each}${number}.send(0)`, `${each}${number}.send(Order.Now)`])),
    ['cart.send(0)', 'cart.send(Order.Now)'], ['other.send(0)', 'other.send(Order.Now)'],
    ['first.send(0);', 'first.send(Order.Old);\n  first.send(Order.Now);'], ['second.send(0);', 'second.send(Order.Old);\n  second.send(Order.Now);'],
    ['    if order eq "new" do', '    if order eq "old" do\n      do match a1.send(Order.Old) over\n        on Ok(ack) -> { }\n        on Err(err) -> { stdio.println("main " + err.message); }\n      end\n    fi\n    if order eq "new" do']);
  const ordersV2 = change(ordersV1, ['enum Order { Old, Now }', 'enum Order { Now, Later }'], ['"v1 ', '"v2 '],
    [`on Old ${order.replace('v1', 'v2')}`, 'on Later -> { stdio.println("wrong " + line); }'], ['Order.Old', 'Order.Now']);
  [binaries.slow, binaries.release, binaries.shop, binaries.orders] = await Promise.all([program('slow', slow(crew, 'v1')), program('release', change(crew, ['"v1 worker', '"v9 worker'])), program('shop', shop), program('orders', ordersV1)]);
  const jobs = (version, blocks) => change(crew, ['"v1 worker', `"${version} worker`], ['let int jobs = 0;', 'let int ended = 0;'], ['s.jobs', 's.ended'],
    ['state { let int ended = 0; }', `state { let int ended = 0; }\n  ${blocks}`]);
  const up = 'upgrade from (int jobs) as |old, s| -> { s.ended = old.jobs; }', down = 'downgrade to (int jobs) as |cur, s| -> { s.jobs = cur.ended; }';
  await Promise.all(Object.entries({
    v2: change(crew, ['"v1 ', '"v2 ']),
    v3: change(crew, ['"v1 ', '"v3 ']),
    state: jobs('v2', `${up}\n  ${down}`),
    oneWay: jobs('v2', up),
    v2onState: change(jobs('v4', ''), ['"v1 late', '"v4 late']),
    fails: jobs('v2', `upgrade from (int jobs) as |old, s| -> { s.ended = Integer.div_trunc(old.jobs, old.jobs - old.jobs); }\n  ${down}`),
    panics: change(crew, ['stdio.println("v1 worker " + to_string(mail.value) + " job " + to_string(jobs));', 'if jobs > 0 do panic! new Error("asked to fail"); fi']),
    otherState: change(crew, ['let int jobs = 0;', 'let String jobs = "";'], ['{ set s.jobs <- s.jobs + 1; return s.jobs; }', '{ set s.jobs <- "x"; return 1; }']),
    shopV2: change(shop, ['"v1 ', '"v2 ']),
    shopRenamed: change(shop, ['"v1 ', '"v3 '], ['init(String customer, int number)', 'init(String buyer, int number)'], ['copy!(customer)', 'copy!(buyer)']),
    shopState: change(shop, ['"v1 ', '"v2 '], ['let int asked = 0; let String customer = ""; }', 'let int total = 0; let String customer = ""; }\n  upgrade from (int asked, String customer) as |old, s| -> { s.total = old.asked; s.customer = old.customer; }\n  downgrade to (int asked, String customer) as |cur, s| -> { s.asked = cur.total; s.customer = cur.customer; }'], ['s.asked + 1', 's.total + 1'], ['set s.asked', 'set s.total'], ['to_string(s.asked)', 'to_string(s.total)']),
    shopMail: change(shop, ['"v1 ', '"v2 '], ['receive(ActorMail<int> mail): void using state.write', 'receive(ActorMail<String> mail): void using state.write'])
      .replace(/\b([a-f][12]|cart|other|first|second)\.send\(0\)/g, '$1.send("")'),
    ordersV2,
    slowMail: change(jobs('v2', `${up}\n  ${down}`), ['receive(ActorMail<int> mail): void using state.write', 'receive(ActorMail<String> mail): void using state.write'],
      ['to_string(mail.value) + " job', 'mail.value + " job'], ['worker.send(made)', 'worker.send(to_string(made))']).replace(/\b([a-h])\.send\((\d)\)/g, '$1.send("$2")'),
    slowV2: slow(jobs('v2', `${up}\n  ${down}`), 'v2'),
    slowV3: slow(change(crew, ['"v1 worker', '"v3 worker'], ['state { let int jobs = 0; }', `state { let int jobs = 0; }
  upgrade from (int ended) as |old, s| -> { s.jobs = old.ended; }
  downgrade to (int ended) as |cur, s| -> { s.ended = cur.jobs; }`]), 'v3'),
    noLate: change(crew, ['define actor Late', 'define actor Later'], ['spawn Late()', 'spawn Later()']),
  }).map(async ([name, source]) => { images[name] = await image(name, source); }));
  const carriers = option('carriers', '1,2,8').split(','), rounds = Number(option('rounds', '2')), only = option('only', '');
  const chosen = [scenarios, shops, orders, late, restarts].flatMap(Object.keys).filter((name) => name.includes(only));
  const cases = carriers.flatMap((each) => Array.from({ length: rounds }, () => chosen.map((name) => [name, each])).flat());
  const total = cases.length, failed = [];
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let next; (next = cases.shift());) {
      const [name, each] = next;
      let app;
      const started = [];
      const start = async (binary, options = [], directory = undefined, service = undefined) => {
        const one = app = new Crew(binary, each, { directory, options, service });
        started.push(one);
        await one.line('ready');
        return one;
      };
      try {
        if (scenarios[name]) await scenarios[name](await start(binaries.crew));
        else if (orders[name]) await orders[name](await start(binaries.orders));
        else if (shops[name]) await shops[name](await start(binaries.shop), start);
        else if (late[name]) await late[name]((binary, options) => start(binary, options));
        else {
          const directory = mkdtempSync(join(sockets, 'r'));
          await restarts[name]((binary, options, service) => start(binary, options, service ? undefined : options && directory, service), directory);
        }
      } catch (error) {
        for (const each of started) each.child.kill('SIGKILL');
        failed.push(`${name} on ${each} carriers: ${error.message}\n${app?.lines.slice(-20).join('\n')}\n${app?.errors}`);
      }
    }
  }));
  if (failed.length) throw new Error(failed.join('\n\n'));
  console.log(`ATTO_DEPLOY_GENERAL_ACTORS_PASS runs=${total} scenarios=${chosen.length} carriers=${carriers} sanitized=${sanitize}`);
} catch (error) {
  console.error(error.stderr?.toString() || error.stack);
  process.exitCode = 1;
} finally {
  rmSync(sockets, { recursive: true });
  if (option('keep')) console.error(`kept ${work}`);
  else rmSync(work, { recursive: true });
}
process.exit();
