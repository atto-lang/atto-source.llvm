// Atto programs that send commands to their own event-sourced actors, on a real journal.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_program_v1.test.mjs
// orescranelift works too, with ATTO_ACTOR_OUTPUT=.o. For any other compiler, ATTO_PROGRAM is a
// command that makes one program: ATTO_PROGRAM SOURCE.atto OUTPUT.
import {after, describe, test} from 'node:test';
import assert from 'node:assert/strict';
import {execFile, spawn} from 'node:child_process';
import {cpSync, existsSync, mkdtempSync, readFileSync, realpathSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {DatabaseSync} from 'node:sqlite';
import {promisify} from 'node:util';

const run = promisify(execFile);
const root = new URL('..', import.meta.url).pathname;
const compiler = process.env.ATTO_LLVM ?? join(root, 'nominal-compiler/target/debug/atto-llvm');
// build-native-source-cli.sh takes 1 for the address and undefined-behaviour sanitizers.
const checks = process.env.ES_SANITIZE ?? '', SANITIZE = {'': '0', 'address,undefined': '1', thread: 'thread'}[checks];
const dir = mkdtempSync(join(realpathSync(tmpdir()), 'atto-program-'));
const running = new Set();
let files = 0;
const fresh = suffix => join(dir, `${++files}${suffix}`);

// A copy of the package, so that a test can change a file.
function sources(change = {}) {
  const folder = fresh('.package');
  cpSync(join(root, 'tests/fixtures/event-sourced-program-v1'), folder, {recursive: true});
  for (const [file, text] of Object.entries(change)) writeFileSync(join(folder, file), text);
  return folder;
}
const original = file => readFileSync(join(root, 'tests/fixtures/event-sourced-program-v1', file), 'utf8');
// The compiler from atto-source.cranelift writes an object to its standard output.
const objects = process.env.ATTO_ACTOR_OUTPUT === '.o', whole = process.env.ATTO_PROGRAM;
async function emit(folder, file, out) {
  if (whole) return run(whole, [join(folder, file), out], {maxBuffer: 1 << 26});
  if (!objects) return run(compiler, ['--emit-nominal-llvm-v1', join(folder, file), '-o', out]);
  const {stdout} = await run(compiler, ['emit-hosted-nominal-object-v1', join(folder, file)], {encoding: 'buffer', maxBuffer: 1 << 26});
  writeFileSync(out, stdout);
}
const refusal = (change, file = 'answers.atto') => emit(sources(change), file, fresh('.ll')).then(() => '', error => String(error.stderr));

// One after the other: they share the objects of the runtime.
let queue = Promise.resolve();
const program = (file, change) => queue = queue.catch(() => {}).then(async () => {
  const [ir, object, out] = [fresh('.ll'), fresh('.o'), fresh('.out')];
  if (whole) {
    await emit(sources(change), file, out);
    return out;
  }
  await emit(sources(change), file, objects ? object : ir);
  if (!objects) await run('clang', ['-c', '-O1', '-Wno-override-module', ir, '-o', object]);
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), object, out],
    {env: {ATTO_RUNTIME_OBJECTS: join(dir, 'runtime'), ...process.env, SANITIZE}, maxBuffer: 1 << 26});
  return join(out, 'native-cli');
});
const transfers = program('transfers.atto'), answers = program('answers.atto'), many = program('many.atto'), waits = program('waits.atto'),
  reads = program('reads.atto'), looks = program('looks.atto');
for (const one of [transfers, answers, many, waits, reads, looks]) one.catch(() => {});

/// Runs a program to its end, or kills it `after` milliseconds after it has printed `lines` lines.
async function start(path, args, kill) {
  const child = spawn(path, args, {stdio: ['ignore', 'pipe', 'pipe']});
  running.add(child);
  let out = '', errors = '';
  let timer;
  const look = () => { if (kill && !timer && out.split('\n').length > kill.lines) timer = setTimeout(() => child.kill('SIGKILL'), kill.after); };
  child.stdout.on('data', text => { out += text; look(); });
  child.stderr.on('data', text => { errors += text; });
  look();
  const code = await new Promise(done => child.on('close', (code, signal) => done(signal ?? code)));
  clearTimeout(timer);
  running.delete(child);
  return {code, lines: out.split('\n').slice(0, -1), errors};
}

function version(file) {
  const db = new DatabaseSync(file, {readOnly: true, timeout: 5000});
  try { return db.prepare('PRAGMA user_version').get().user_version; } finally { db.close(); }
}

/// The balances, added up from the stored events alone, and the number of operations.
function stored(file) {
  const db = new DatabaseSync(file, {readOnly: true, timeout: 5000});
  try {
    db.exec('BEGIN');
    const balances = new Map();
    for (const {stream, kind, payload} of db.prepare('SELECT hex(stream) AS stream, kind, payload FROM events ORDER BY sequence').all()) {
      const amount = kind === 2 || kind === 3 ? Number(Buffer.from(payload).readBigInt64BE(0)) : 0;
      const now = (balances.get(stream) ?? 0) + (kind === 2 ? amount : -amount);
      assert(now >= 0, 'an account was below zero');
      balances.set(stream, now);
    }
    return {balances: [...balances.values()].sort((a, b) => a - b), operations: db.prepare("SELECT count(*) AS n FROM operations WHERE operation NOT IN ('place', 'no transaction')").get().n,
      half: db.prepare("SELECT count(*) AS n FROM (SELECT operation, request FROM operations WHERE operation LIKE 'transfer-%' GROUP BY operation, request HAVING count(*) <> 2)").get().n};
  } finally { db.close(); }
}
const sum = numbers => numbers.reduce((a, b) => a + b, 0);

/// What transfers.atto prints, computed without it, and the balances after each step.
const expected = (() => {
  const lines = [], balance = [0, 0, 0, 0], steps = ['has 0 0 0 0'];
  const step = () => steps.push(['has', ...balance].join(' '));
  for (let i = 0; i < 4; ++i) {
    lines.push(`open ${i} committed`, `first ${i} committed`);
    balance[i] = 100;
    step();
  }
  for (let i = 0; i < 40; ++i) {
    const from = i % 4, to = (from + 1 + i % 3) % 4, amount = i * 37 % 90 + 1;
    if (amount > balance[from]) { lines.push(`transfer ${i} refused 0 insufficient funds`); continue; }
    balance[from] -= amount;
    balance[to] += amount;
    lines.push(`transfer ${i} committed`);
    step();
  }
  return {lines, steps, balances: balance.sort((a, b) => a - b)};
})();

describe('Atto programs with event-sourced actors', {concurrency: 4, timeout: 600_000}, () => {
  after(() => {
    for (const child of running) child.kill('SIGKILL');
    rmSync(dir, {recursive: true, force: true});
  });

  test('each kind of answer', async () => {
    const result = await start(await answers, ['--journal', fresh('.db')]);
    assert.deepEqual(result, {code: 0, errors: '', lines: ['committed', 'committed', 'committed', 'conflict',
      'refused 0:insufficient funds 1:the amount must be positive', 'fault command 1: SAME_ACTOR_TWICE', 'fault INVALID_TRANSACTION', 'committed',
      'refused 0:the account is closed']});
  });

  test('a repeat gives the same answers and changes nothing', async () => {
    assert(expected.lines.some(line => line.includes('refused')) && expected.lines.length === 48);
    const db = fresh('.db');
    for (let round = 0; round < 2; ++round) {
      const {code, lines, errors} = await start(await transfers, ['--journal', db]);
      assert.deepEqual({code, lines, errors}, {code: 0, lines: expected.lines, errors: ''});
      assert.deepEqual(stored(db), {balances: expected.balances, operations: 8 + 2 * 40, half: 0});
    }
  });

  test('killed at random moments, it never loses, repeats or halves a transfer', async () => {
    const path = await transfers;
    let kills = 0;
    // A fast computer finishes after a few kills, and then starts over with a new journal. A very
    // fast one finishes most of them without any.
    for (let journals = 0; kills < 40 && (journals < 40 || kills < 20); ++journals) {
      assert(journals < 80, `only ${kills} kills`);
      const db = fresh('.db');
      let most = 0, seen = [];
      while (seen.length < expected.lines.length) {
        const {code, lines} = await start(path, ['--journal', db],
          // While it starts and repeats old steps, or in the middle of new ones.
          kills % 4 === 0 ? {lines: 0, after: Math.random() * 60} : {lines: seen.length + Math.floor(Math.random() * 2), after: Math.random() * 4});
        if (code === 'SIGKILL') ++kills;
        else assert.equal(code, 0);
        assert.deepEqual(lines, expected.lines.slice(0, lines.length), 'every answer stays the same');
        if (lines.length > seen.length) seen = lines;
        if (!existsSync(db)) continue;
        let now;
        try { now = stored(db); } catch (error) {
          // Killed while it made the file. The next start finishes that, and a reader cannot (776: SQLITE_READONLY_ROLLBACK).
          if (/no such table/.test(error.message) || error.errcode === 776) continue;
          throw error;
        }
        assert(now.operations >= most, 'an operation is lost');
        most = now.operations;
        assert.equal(now.half, 0, 'one account has the transfer and the other one does not');
        // Each account gets its first 100 in a step of its own.
        assert.equal(sum(now.balances) % 100, 0, 'money appeared or disappeared');
      }
      assert.equal((await start(path, ['--journal', db])).code, 0);
      assert.deepEqual(stored(db), {balances: expected.balances, operations: 88, half: 0});
    }
  });

  test('32 transfers at once, killed at random moments', async () => {
    const path = await many;
    let db = fresh('.db');
    const finished = () => start(path, ['--journal', fresh('.db')]);
    await finished(); // macOS checks a new program at its first start
    const begin = Date.now();
    assert.deepEqual(await finished(), {code: 0, lines: ['ended'], errors: ''});
    const whole = Date.now() - begin;
    let kills = 0, most = 0;
    for (let i = 0; i < 20 || kills < 5; ++i) {
      assert(i < 100, `only ${kills} kills`);
      // Later, so that it gets further than the time before.
      const {code} = await start(path, ['--journal', db], {lines: 0, after: whole * (0.1 + Math.random() * 0.8)});
      if (code === 'SIGKILL') ++kills;
      let now;
      try { now = stored(db); } catch (error) { if (/no such table|unable to open/.test(error.message) || error.errcode === 776) continue; throw error; }
      assert(now.operations >= most, 'an operation is lost');
      most = now.operations;
      assert.equal(now.half, 0, 'one account has the transfer and the other one does not');
      assert.equal(sum(now.balances) % 100, 0, 'money appeared or disappeared');
      // A repeat is too fast to be killed, so begin again.
      if (code === 0) [db, most] = [fresh('.db'), 0];
    }
    assert.deepEqual(await start(path, ['--journal', db]), {code: 0, lines: ['ended'], errors: ''});
    assert.deepEqual(stored(db), {balances: [...Array(32).fill(30), ...Array(32).fill(70)], operations: 32 * 21, half: 0});
  });

  test('two running programs share the actors', async () => {
    const db = fresh('.db'), path = await transfers;
    const both = await Promise.all([start(path, ['--journal', db]), start(path, ['--journal', db])]);
    // They take the actors from each other all the time, and neither of them notices.
    for (const one of both) assert.deepEqual(one, {code: 0, lines: expected.lines, errors: ''});
    assert.deepEqual(stored(db), {balances: expected.balances, operations: 88, half: 0});
  });

  test('the actors can live in several journals, in a fixed order', async () => {
    const path = await transfers, files = [1, 2, 3].map(() => fresh('.db')), args = files.flatMap(file => ['--journal', file]);
    for (let kills = 0, seen = 0; seen < expected.lines.length;) {
      const {code, lines} = await start(path, args, kills < 10 ? {lines: seen + 1, after: Math.random() * 20} : undefined);
      if (code === 'SIGKILL') ++kills;
      else assert.equal(code, 0);
      assert.deepEqual(lines, expected.lines.slice(0, lines.length));
      seen = Math.max(seen, lines.length);
    }
    for (let round = 0; round < 2; ++round) {
      assert.deepEqual(await start(path, args), {code: 0, lines: expected.lines, errors: ''});
      const all = files.map(stored).map(one => one.balances);
      assert(all.filter(one => one.length).length > 1, 'they are not all in one file');
      assert.deepEqual(all.flat().sort((a, b) => a - b), expected.balances);
    }
    for (const wrong of [args.slice(0, 4), args.slice(0, 2), [...args.slice(2), ...args.slice(0, 2)], [...args, '--journal', fresh('.db')]]) {
      const {code, lines, errors} = await start(path, wrong);
      assert.deepEqual([code, lines], [1, []]);
      assert.match(errors, /cannot use the journals: JOURNAL_ORDER: this is not journal 1 of [124]|cannot use the journals: JOURNAL_ORDER: this is not journal 1 of 3/);
    }
    assert.deepEqual(await start(path, args), {code: 0, lines: expected.lines, errors: ''});
    // Older programs know only version 1, so they cannot start an account again that is in another file.
    for (const file of files) assert.equal(version(file), 16);
    const one = fresh('.db');
    assert.equal((await start(path, ['--journal', one])).code, 0);
    assert.equal(version(one), 1);
    for (const both of [[one, fresh('.db')], [fresh('.db'), one]]) {
      const {code, lines, errors} = await start(path, both.flatMap(file => ['--journal', file]));
      assert.deepEqual([code, lines], [1, []]);
      assert.match(errors, /a journal with actors cannot become one of several/);
    }
    assert.deepEqual(await start(path, ['--journal', one]), {code: 0, lines: expected.lines, errors: ''});
  });

  test('a transfer that a killed program left open ends while another program runs', async () => {
    const path = await transfers, idle = await waits, files = [1, 2, 3].map(() => fresh('.db')), args = files.flatMap(file => ['--journal', file]);
    const open = () => files.flatMap(file => {
      const db = new DatabaseSync(file, {readOnly: true, timeout: 5000});
      try { return db.prepare('SELECT operation FROM prepared').all(); } finally { db.close(); }
    });
    await start(path, args, {lines: 8, after: 0});
    for (let tries = 0; open().length === 0; ++tries) {
      assert(tries < 400, 'no transfer was open after a kill');
      const {code} = await start(path, args, {lines: 8 + tries % 20, after: Math.random() * 20});
      if (code === 0) for (const file of files) rmSync(file); // All are done, so begin again.
      if (code === 0) await start(path, args, {lines: 8, after: 0});
    }
    const child = spawn(idle, args, {stdio: ['ignore', 'pipe', 'inherit']});
    running.add(child);
    let said = '';
    child.stdout.on('data', text => { said += text; });
    for (const end = Date.now() + 25_000; open().length; await new Promise(done => setTimeout(done, 100))) assert(Date.now() < end, 'it is still open');
    assert.equal(child.exitCode, null);
    child.kill('SIGKILL');
    await new Promise(done => child.on('close', done));
    assert.equal(said, 'ready\n');
    running.delete(child);
    assert.deepEqual(await start(path, args), {code: 0, lines: expected.lines, errors: ''});
    assert.deepEqual(files.map(stored).flatMap(one => one.balances).sort((a, b) => a - b), [0, ...expected.balances].sort((a, b) => a - b));
  });

  test('accounts that are read together are from one moment', async () => {
    for (const journals of [1, 3]) {
      const args = Array.from({length: journals}, () => ['--journal', fresh('.db')]).flat();
      for (let round = 0; round < 2; ++round)
        assert.deepEqual(await start(await reads, args), {code: 0, lines: [round ? '3 Zoë 7:x false' : '3  false', 'Zoë 7:x 50 50'], errors: ''});
    }
  });

  test('another program never sees half of a transfer, also if the first one is killed', async () => {
    const [path, reader] = [await transfers, await looks];
    await start(reader, ['--journal', fresh('.db')]); // macOS checks a new program at its first start
    for (const journals of [1, 3]) {
      // On a busy computer, one of them can be done before the other one has begun. Then begin again.
      for (let tries = 0, both = false; !both; ++tries) {
        assert(tries < 20, 'they never ran at the same time');
        const args = Array.from({length: journals}, () => ['--journal', fresh('.db')]).flat();
        let ended = false, kills = 0, at = 0;
        const writer = (async () => {
          for (let code = ''; code !== 0;) {
            ({code} = await start(path, args, kills < 15 ? {lines: kills * 2, after: Math.random() * 20} : undefined));
            if (code === 'SIGKILL') ++kills;
            else assert.equal(code, 0);
          }
        })().finally(() => { ended = true; });
        const seen = new Set();
        do {
          const {code, lines, errors} = await start(reader, args);
          assert.deepEqual([code, lines.length, errors], [0, 100, '']);
          for (const line of lines) {
            // The accounts as they were after one of the steps, and never after an earlier one than before.
            const now = expected.steps.indexOf(line, at);
            assert(now >= 0, `after step ${at}: ${line}`);
            at = now;
            seen.add(line);
          }
        } while (!ended);
        await writer;
        both = kills >= 5 && seen.size > 2;
        assert.deepEqual((await start(reader, args)).lines, Array(100).fill(expected.steps.at(-1)));
        assert.deepEqual(await start(path, args), {code: 0, lines: expected.lines, errors: ''});
      }
    }
  });

  test('a program without its journal does not start', async () => {
    const path = await answers;
    const none = await start(path, []);
    assert.deepEqual([none.code, none.lines], [1, []]);
    assert.match(none.errors, /start it with --journal PATH/);
    const other = fresh('.txt');
    writeFileSync(other, 'This is a letter and not a journal. '.repeat(100));
    const wrong = await start(path, ['--journal', other]);
    assert.deepEqual([wrong.code, wrong.lines], [1, []]);
    assert.match(wrong.errors, /cannot open the journal/);
    assert.equal(readFileSync(other, 'utf8').length, 3600);
    const nodes = await start(path, ['--journal', dir]);
    assert.deepEqual([nodes.code, nodes.lines], [1, []]);
    assert.match(nodes.errors, /it is a folder, and this program was built without ATTO_EVENTLOG/);
  });

  test('what the compiler refuses', async () => {
    const bank = original('bank_account.atto');
    assert.match(await refusal({'bank_account.atto': bank.replace('balance + amount', 'nothing + amount')}), /bank_account\.atto: E_EVENT_SOURCED_ACTOR/);
    assert.match(await refusal({'bank_account.atto': bank.replace('pub durable', 'durable')}), /BankAccount/);
    const publishing = readFileSync(join(root, 'tests/fixtures/event-sourced-actor-v1/publishing_account.atto'), 'utf8');
    assert.match(await refusal({'bank_account.atto': publishing}), /E_EVENT_SOURCED_CALL: \w+ publishes messages/);
    // An actor cannot start a transaction while it decides or applies an event.
    for (const [from, to, message] of [
      ['use namespace demo.bank;', 'use namespace demo.bank;\nimport transaction from std.distributed.transaction;', /expected 'define'/],
      ['if (account.closed) {', 'const other = BankAccount.ref_for("bob");\n    if (account.closed) {', /unknown name 'BankAccount'/],
      ['if (account.closed) {', 'await transaction.submit("x", 1);\n    if (account.closed) {', /only const, if, do match and return/],
      ['return match event over', 'const sent = transaction.commit("x", 1);\n    return match event over', /unknown name 'transaction'/],
    ]) {
      assert(bank.includes(from));
      assert.match(await refusal({'bank_account.atto': bank.replace(from, to)}), message);
    }
    // The state of a public actor is private unless the file says something else.
    assert.match(await refusal({'bank_account.atto': bank.replace('define pub record', 'define record')}, 'reads.atto'), /class Account/);
    const again = {'copy.atto': bank, 'main.atto': `import class BankAccount as One from "./bank_account.atto";
import class BankAccount as Two from "./copy.atto";
pub fnc main(): int { return 0; }`};
    assert.match(await refusal(again, 'main.atto'), /E_DUPLICATE_NAME: (Bank)?Account is declared in two files of one namespace/);
  });
});
