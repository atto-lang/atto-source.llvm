#!/usr/bin/env node
// Runs compiled programs in chosen orders (AttoScheduleControlV1.h).
//
//   node tests/schedule_control_v1.mjs --compiler PATH
//   --emit emit-hosted-nominal-object-v1    for a compiler that writes objects itself
//   --emit-race emit-race-nominal-object-v1 and this with calls for array accesses
import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { closeSync, mkdtempSync, openSync, readFileSync, readSync, realpathSync, rmSync, truncateSync, writeFileSync, writeSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { createInterface } from 'node:readline';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
const root = resolve(import.meta.dirname, '..');
const compiler = resolve(option('compiler')), emit = option('emit'), emitRace = option('emit-race');
const run = promisify(execFile);
const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-schedule-'));
const objects = process.env.ATTO_RUNTIME_OBJECTS ?? join(work, 'runtime');

async function build(name, control) {
  const source = join(root, 'tests/fixtures/schedule-control-v1', `${name}.atto`);
  const object = join(work, `${name}-${control}.o`);
  const elements = control === '2';
  if (emit) {
    writeFileSync(object, (await run(compiler, [elements ? emitRace : emit, source], { encoding: 'buffer', maxBuffer: 1 << 26 })).stdout);
  } else {
    await run(compiler, ['--emit-nominal-llvm-v1', source, '-o', `${object}.ll`]);
    await run(option('cc', 'clang'), ['-Wno-override-module', '-O2',
      ...(elements ? ['-fsanitize-coverage=func,trace-loads,trace-stores'] : []), '-c', `${object}.ll`, '-o', object]);
  }
  const output = join(work, `${name}-${control}`);
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), object, output],
    { env: { ...process.env, ATTO_SCHEDULE_CONTROL: control, ATTO_RUNTIME_OBJECTS: objects } });
  return join(output, 'native-cli');
}
let runs = 0;
async function play(binary, ...plan) {
  const at = join(work, `run-${runs++}`);
  writeFileSync(`${at}.plan`, plan.map((line) => `${line}\n`).join(''));
  const code = await run(binary, ['--schedule-plan', `${at}.plan`, '--schedule-trace', `${at}.trace`, '--'])
    .then(() => 0, (error) => error.code);
  const text = readFileSync(`${at}.trace`, 'utf8');
  const lines = text.trimEnd().split('\n').map((line) => line.split(' '));
  assert.deepEqual(lines[0], ['atto-schedule', '1']);
  const all = (kind) => lines.filter((line) => line[0] === kind).map((line) => line.slice(1));
  return { code, text, all, final: all('Z').find(([actor]) => actor === '1')?.[2] };
}
const seeds = Array.from({ length: 24 }, (_, i) => `random ${i + 1}`);

try {
  // The first program of each kind compiles the runtime, so only then in parallel.
  const [update, ordinary] = await Promise.all([build('lost-update', '1'), build('lost-update', '0')]);
  const [deadlock, sleep] = await Promise.all([build('deadlock', '1'), build('sleep-is-not-a-lock', '1')]);

  // The same plan gives the same run, record for record.
  const first = await play(update), second = await play(update);
  assert.equal(first.code, 0);
  assert.equal(first.text, second.text);
  assert.equal(first.final, '70', 'the two withdrawals overlap in the runtime\'s own order');
  assert.deepEqual(first.all('n').find(([, part]) => part === 'state').slice(2).join(' '), 'let balance:int;');
  assert(first.all('n').some(([, part, count]) => part === 'mailbox' && count === '512'));

  // Other orders reach the other result, and the steps of a random run can be
  // written as picks that repeat it.
  const played = await Promise.all(seeds.map((seed) => play(update, seed)));
  assert.deepEqual([...new Set(played.map((each) => each.final))].sort(), ['40', '70']);
  const other = played.find((each) => each.final === '40');
  const again = await play(update, ...other.all('D').map(([lane], step) => `pick ${step} ${lane}`));
  assert.equal(again.text, other.text);
  assert.equal(again.all('V').length, 0);
  assert.deepEqual((await play(update, 'pick 0 77')).all('V'), [['0', '77']]);

  // A lock-order deadlock ends the run instead of hanging it.
  assert.equal((await play(deadlock)).code, 0);
  const stuck = (await Promise.all(seeds.map((seed) => play(deadlock, seed)))).filter((each) => each.code === 97);
  assert(stuck.length > 0, 'no order reached the deadlock');
  assert.deepEqual(stuck[0].all('F'), [['deadlock']]);

  // Time only passes when the plan or an idle program lets it.
  const timed = await Promise.all(seeds.map((seed) => play(sleep, seed)));
  assert(timed.some((each) => each.all('E').some(([, ok]) => ok === '0')), 'the report never overtook the job');
  assert(timed.some((each) => each.all('E').every(([, ok]) => ok === '1')), 'the report always overtook the job');

  // One process can make many runs, each as if it had been started for it.
  // The offsets are those of AttoScheduleBlock.
  const planAt = 64, inAt = planAt + (1 << 17), outAt = inAt + (1 << 16), traceAt = outAt + 2 * (1 << 20) + (1 << 18);
  const path = join(work, 'block');
  writeFileSync(path, '');
  truncateSync(path, traceAt + (1 << 20));
  const block = openSync(path, 'r+');
  const server = spawn(update, ['--schedule-serve', path, '--'], { stdio: ['pipe', 'pipe', 'inherit'] });
  const answers = createInterface({ input: server.stdout })[Symbol.asyncIterator]();
  const order = Array.from({ length: 48 }, (_, i) => i % 2 ? ['', first] : [`${seeds[i / 2]}\n`, played[i / 2]]);
  for (const [plan, expected] of order) {
    const sizes = Buffer.alloc(16);
    sizes.writeBigUInt64LE(BigInt(plan.length));
    writeSync(block, sizes, 0, 16, 0);
    writeSync(block, plan, planAt);
    server.stdin.write('\n');
    assert.match((await answers.next()).value, /^\d+$/);
    assert.equal((await answers.next()).value, 'exit 0');
    const size = Buffer.alloc(8);
    readSync(block, size, 0, 8, 32);
    const trace = Buffer.alloc(Number(size.readBigUInt64LE()));
    readSync(block, trace, 0, trace.length, traceAt);
    assert.equal(trace.toString(), expected.text);
  }
  closeSync(block);
  server.stdin.end();
  assert.equal(await new Promise((done) => server.on('close', done)), 0);

  // A run can be cut short, and a bad plan is refused.
  const cut = await play(update, 'turns 4');
  assert.deepEqual([cut.code, cut.all('F')], [98, [['turns']]]);
  writeFileSync(join(work, 'bad.plan'), 'pick one 1\n');
  for (const args of [['--schedule-plan', join(work, 'bad.plan'), '--schedule-trace', join(work, 'bad.trace')],
    ['--schedule-plan', join(work, 'bad.plan')]])
    await assert.rejects(run(update, [...args, '--']), /invalid --schedule-plan or --schedule-trace/);

  // With 2 a turn also names the elements of arrays that it used.
  if (!emit || emitRace) {
    const shelf = await play(await build('arrays', '2'));
    assert.equal(shelf.code, 0);
    assert.deepEqual(shelf.all('n').filter(([, part]) => part === 'cells').map((line) => line.slice(2)), [[], ['2', '1', '1']]);
    const [receive] = shelf.all('B').find(([, actor, role]) => actor === '1' && role === '1');
    const turns = [[]];
    for (const line of shelf.text.split('\n').map((text) => text.split(' ')))
      if (line[0] === 'D') turns.push([]);
      else if (line[1] === receive && 'rwv'.includes(line[0])) turns.at(-1).push([line[0], ...line.slice(2)].join(' '));
    assert.deepEqual(turns.filter((turn) => turn.length), [
      ['r 2 1 1'],
      ['w 2 2 2', // the commit in the middle of the turn
        'v 2 2 2', 'w 2 -1 -1', 'w 2 4 4'],
      ['r 2 -1 -1', 'r 2 0 4'],
      ['w 0 -1 -1', 'w 0 0 0', 'w 1 -1 -1', 'w 1 0 0', 'r 2 0 1'],
      ['v 2 0 0', 'w 2 -1 -1', 'w 2 1 4'], // another array, whose first element is the same
    ]);
  }

  // An ordinary build has none of this.
  await run(ordinary, ['--']);
  await assert.rejects(run(ordinary, ['--schedule-plan', join(work, 'run-0.plan'), '--schedule-trace', join(work, 'x'), '--']));
  assert.equal((await run('nm', [ordinary], { maxBuffer: 1 << 26 })).stdout.includes('atto_schedule'), false);
  console.log(`schedule control: ${runs} runs of ${!emit || emitRace ? 4 : 3} programs`);
} finally {
  rmSync(work, { recursive: true, force: true });
}
