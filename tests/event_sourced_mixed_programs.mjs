// The same Atto program from several compilers uses the same journals, in turn and at once,
// while the processes are killed at random moments.
//   node tests/event_sourced_mixed_programs.mjs PROGRAMS.json [ROUNDS]
// PROGRAMS.json has one command for each compiler, for tests/fixtures/event-sourced-program-v1/transfers.atto:
//   {"llvm": ["out/native-cli", "@journals@"], "java": ["java", "-cp", "...", "@journals@", "transfers.atto"]}
// "@journals@" becomes one --journal for each file.
import assert from 'node:assert/strict';
import {spawn} from 'node:child_process';
import {existsSync, mkdtempSync, readFileSync, rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {DatabaseSync} from 'node:sqlite';

const programs = Object.entries(JSON.parse(readFileSync(process.argv[2], 'utf8'))), rounds = Number(process.argv[3] ?? 2);
assert(programs.length >= 2, 'one compiler alone is not enough');
for (const [name, command] of programs) assert(command.includes('@journals@'), `${name} gets no journals`);

// What transfers.atto prints, computed without it.
const expected = [], balance = [100, 100, 100, 100];
for (let i = 0; i < 4; ++i) expected.push(`open ${i} committed`, `first ${i} committed`);
for (let i = 0; i < 40; ++i) {
  const from = i % 4, to = (from + 1 + i % 3) % 4, amount = i * 37 % 90 + 1;
  if (amount > balance[from]) { expected.push(`transfer ${i} refused 0 insufficient funds`); continue; }
  balance[from] -= amount;
  balance[to] += amount;
  expected.push(`transfer ${i} committed`);
}
balance.sort((a, b) => a - b);

/// Runs a program to its end, or kills it `after` milliseconds after it has printed `lines` lines.
async function run([name, command], files, kill) {
  const [program, ...args] = command.flatMap(word => word === '@journals@' ? files.flatMap(file => ['--journal', file]) : [word]);
  const child = spawn(program, args, {stdio: ['ignore', 'pipe', 'pipe']});
  let out = '', errors = '', timer;
  const look = () => { if (kill && !timer && out.split('\n').length > kill.lines) timer = setTimeout(() => child.kill('SIGKILL'), kill.after); };
  child.stdout.on('data', text => { out += text; look(); });
  child.stderr.on('data', text => { errors += text; });
  const code = await new Promise((done, failed) => { child.on('error', failed); child.on('close', (code, signal) => done(signal ?? code)); });
  clearTimeout(timer);
  const lines = out.split('\n').slice(0, -1);
  assert(code === 0 || (kill && code === 'SIGKILL'), `${name} ended with ${code}: ${errors}`);
  assert.deepEqual(lines, expected.slice(0, lines.length), `${name} gives the same answers`);
  if (code === 0) assert.equal(lines.length, expected.length, name);
  return {name, killed: code !== 0, lines};
}

function rows(file, query) {
  const db = new DatabaseSync(file, {readOnly: true, timeout: 5000});
  try { return db.prepare(query).all(); } finally { db.close(); }
}
// Zero while a killed program has not finished making the file.
function waiting(file) {
  if (!existsSync(file)) return 0;
  try { return rows(file, 'SELECT 1 FROM prepared').length; } catch (error) {
    if (/no such table/.test(error.message) || error.errcode === 776) return 0;
    throw error;
  }
}

const totals = Object.fromEntries(programs.map(([name]) => [name, {kills: 0, left_open: 0, went_on: 0}]));
let together = 0, last;
const began = Date.now();
for (let round = 0; round < rounds; ++round) {
  const dir = mkdtempSync(join(tmpdir(), 'atto-mixed-')), files = [1, 2, 3].map(number => join(dir, `${number}.db`));
  for (let seen = 0, turn = round; seen < expected.length; ++turn) {
    const kill = {lines: seen + 1 + Math.floor(Math.random() * 4), after: Math.random() * 6};
    const all = turn % (programs.length * 2 + 1) === programs.length * 2;
    const results = await Promise.all((all ? programs : [programs[turn % programs.length]]).map(program => run(program, files, kill)));
    if (all) ++together;
    for (const {name, killed, lines} of results) {
      if (killed) ++totals[name].kills;
      if (lines.length > seen && !all && last && last !== name) ++totals[name].went_on;
      seen = Math.max(seen, lines.length);
    }
    last = all ? undefined : results[0].name;
    if (!all && files.some(waiting)) ++totals[last].left_open;
  }
  // Each of them sees the whole history, and nothing changes any more.
  for (const program of programs) await run(program, files);
  const stored = new Map();
  for (const file of files) {
    assert.equal(waiting(file), 0, 'an account waits for a decision');
    for (const {stream, kind, payload} of rows(file, 'SELECT hex(stream) AS stream, kind, payload FROM events ORDER BY stream, sequence')) {
      const amount = kind === 2 || kind === 3 ? Number(Buffer.from(payload).readBigInt64BE(0)) : 0;
      const now = (stored.get(stream) ?? 0) + (kind === 2 ? amount : -amount);
      assert(now >= 0, 'an account was below zero');
      stored.set(stream, now);
    }
  }
  assert.deepEqual([...stored.values()].sort((a, b) => a - b), balance, 'money was lost or made');
  rmSync(dir, {recursive: true});
}
console.log(`${rounds} rounds in ${Math.round((Date.now() - began) / 1000)} s, ${together} times all at once`);
console.table(totals);
for (const [name, {kills, went_on}] of Object.entries(totals)) assert(kills && went_on, `${name} was never killed, or never went on after another one`);
