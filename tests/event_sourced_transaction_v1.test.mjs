// Commits one command for each of several event-sourced actors, on real SQLite files.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_transaction_v1.test.mjs
// ES_HOST=c commits them through the C interface.
// The rows in transaction-vectors-v1.json come from the journal of atto-eventlog.rs.
import {after, describe, test} from 'node:test';
import assert from 'node:assert/strict';
import {execFile, spawn} from 'node:child_process';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {createInterface} from 'node:readline';
import {DatabaseSync} from 'node:sqlite';
import {promisify} from 'node:util';

const run = promisify(execFile);
const root = new URL('..', import.meta.url).pathname;
const fixture = name => readFileSync(join(root, 'tests/fixtures/event-sourced-actor-v1', name), 'utf8');
const compiler = process.env.ATTO_LLVM ?? join(root, 'nominal-compiler/target/debug/atto-llvm');
const cxx = process.env.CXX ?? 'clang++';
const checks = process.env.ES_SANITIZE ?? 'address,undefined', sanitize = checks && [`-fsanitize=${checks}`];
const dir = mkdtempSync(join(tmpdir(), 'atto-transaction-'));
const running = new Set();
let files = 0;
const fresh = suffix => join(dir, `${++files}${suffix}`);

const bank = fixture('bank_account.atto'), publishing = fixture('publishing_account.atto');
const counter = `
use namespace demo.count;
define durable actor Counter implements EventSourced<int, int, int> as
  state { let int total = 0; }
  pure decide(int total, int change): Result<Array<int>, string> {
    if (change == 0) { return Ok([]); }
    if (change < 0) { return Err("no"); }
    if (change == 200) { return Ok([${Array(200).fill('1')}]); }
    return Ok([change]);
  }
  pure apply_event(int total, int event): int { return total + event; }
end`;

const host = (async () => {
  const out = fresh('.host');
  await run(cxx, ['-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pedantic', ...(process.env.ES_HOST === 'c' ? ['-DC_HOST'] : []), ...sanitize, `-I${join(root, 'src/main/cpp/oreslang/runtime')}`,
    join(root, 'tests/event_sourced_transaction_v1_host.cpp'), '-lsqlite3', ...(process.platform === 'linux' ? ['-ldl'] : []), '-o', out]);
  return out;
})();
host.catch(() => {});
const libraries = new Map();
function library(source) {
  if (!libraries.has(source)) libraries.set(source, (async () => {
    const [atto, ir, out] = [fresh('.atto'), fresh('.ll'), fresh('.so')];
    writeFileSync(atto, source);
    await run(compiler, ['--event-sourced-actor-v1', atto, '-o', ir]);
    await run(cxx, ['-O1', '-shared', '-fPIC', '-Wno-override-module', ir, '-o', out]);
    return out;
  })());
  return libraries.get(source);
}

// One running host. Its actors are numbers, in the order given here.
async function start(db, ...actors) {
  const args = [db, 'tenant-a'];
  for (const [source, key] of actors) args.push(await library(source), key);
  const child = spawn(await host, args, {stdio: ['pipe', 'pipe', 'inherit']});
  child.stdin.on('error', () => {}); // The child was killed.
  const lines = createInterface({input: child.stdout})[Symbol.asyncIterator]();
  running.add(child);
  const exited = new Promise(done => child.on('exit', () => { running.delete(child); done(); }));
  const read = async () => { const line = (await lines.next()).value; return line && JSON.parse(line); };
  const say = line => { child.stdin.write(line + '\n'); return read(); };
  const list = commands => commands.map(([actor, bytes]) => `${actor}:${bytes.toString('hex') || '-'}`).join(' ');
  return {
    db, first: await read(), say,
    commit: (operation, ...commands) => say(`commit ${operation} ${list(commands)}`),
    elsewhere: (operation, ...commands) => say(`elsewhere ${operation} ${list(commands)}`),
    submit: (operation, ...command) => say(`submit ${operation} ${list([command])}`),
    kill() { child.kill('SIGKILL'); return exited; },
    close() { child.stdin.end(); return exited; },
  };
}

const i64 = n => { const out = Buffer.alloc(8); out.writeBigInt64BE(BigInt(n)); return out; };
const u32 = n => { const out = Buffer.alloc(4); out.writeUInt32BE(n); return out; };
const open = owner => Buffer.concat([u32(1), u32(Buffer.byteLength(owner)), Buffer.from(owner)]);
const deposit = amount => Buffer.concat([u32(2), i64(amount)]), withdraw = amount => Buffer.concat([u32(3), i64(amount)]);
/// Balances, from states that are all accounts: balance, closed, owner.
const balances = answer => answer.actors.map(actor => Number(Buffer.from(actor.state, 'hex').readBigInt64BE(0)));
const brief = ({status, part, detail, replies}) => [status, part, detail, replies.map(r => [r.version, r.duplicate, r.detail])];
const sql = (file, text, write = false) => {
  const db = new DatabaseSync(file, {readOnly: !write, enableForeignKeyConstraints: !write});
  try { return write ? db.exec(text) : db.prepare(text).all(); } finally { db.close(); }
};
const TABLES = {streams: 'id', events: 'stream,sequence', operations: 'stream,head,operation', outbox: 'entry'};
const rows = file => Object.fromEntries(Object.entries(TABLES).map(([table, order]) => [table, sql(file, `SELECT * FROM ${table} ORDER BY ${order}`)
  .map(row => Object.fromEntries(Object.entries(row).map(([key, value]) => [key, value instanceof Uint8Array ? {blob: Buffer.from(value).toString('hex')} : String(value)])))]));

// Two accounts. Ada has 100 and Bob has 10.
async function accounts(db = fresh('.db'), source = bank) {
  const owner = await start(db, [source, 'ada'], [source, 'bob']);
  await owner.submit('open', 0, open('Ada'));
  await owner.submit('open', 1, open('Bob'));
  await owner.submit('first', 0, deposit(100));
  const answer = await owner.submit('first', 1, deposit(10));
  assert.deepEqual(balances(answer), [100, 10]);
  return owner;
}
const reopen = db => start(db, [bank, 'ada'], [bank, 'bob']);

describe('transactions over event-sourced actors', {concurrency: 4, timeout: 120_000}, () => {
  after(() => {
    for (const child of running) child.kill('SIGKILL'); // A test that failed leaves its host.
    rmSync(dir, {recursive: true, force: true});
  });

  test('several programs can open a new file at the same moment', async () => {
    assert.equal((await run(await host, ['together', dir])).stdout, '0\n');
  });

  test('all actors change, and a repeat changes nothing', async () => {
    let owner = await accounts();
    const done = await owner.commit('t', [0, withdraw(5)], [1, deposit(5)]);
    assert.deepEqual([brief(done), balances(done)], [['COMMITTED', null, '', [[4, false, ''], [4, false, '']]], [95, 15]]);
    const again = ['COMMITTED', null, '', [[4, true, ''], [4, true, '']]];
    assert.deepEqual(brief(await owner.commit('t', [0, withdraw(5)], [1, deposit(5)])), again);
    await owner.close();
    owner = await reopen(owner.db);
    assert.deepEqual(balances(owner.first), [95, 15]);
    const before = rows(owner.db);
    const repeat = await owner.commit('t', [1, deposit(5)], [0, withdraw(5)]);
    assert.deepEqual([brief(repeat), balances(repeat)], [again, [95, 15]], 'from the next owner, in another order');
    // The ID belongs to these commands of these actors.
    for (const [part, ...commands] of [[0, [0, withdraw(6)], [1, deposit(6)]], [0, [0, withdraw(5)]], [0, [0, deposit(5)], [1, withdraw(5)]]])
      assert.deepEqual(brief(await owner.commit('t', ...commands)), ['CONFLICT', part, 'OPERATION_CONFLICT', []]);
    assert.equal((await owner.submit('t', 0, withdraw(5))).status, 'CONFLICT', 'also alone');
    assert.deepEqual(brief(await owner.commit('first', [1, withdraw(1)], [0, deposit(1)])), ['CONFLICT', 0, 'OPERATION_CONFLICT', []]);
    assert.deepEqual(rows(owner.db).events, before.events);
    assert.deepEqual(balances(await owner.commit('t2', [1, withdraw(15)], [0, deposit(15)])), [110, 0], 'the owner goes on');
    await owner.close();
  });

  test('if one actor says no, none changes, and the answer is final', async () => {
    let owner = await accounts();
    const before = rows(owner.db).events;
    const poor = duplicate => ['REFUSED', 1, 'insufficient funds', [[3, duplicate, ''], [3, duplicate, 'insufficient funds']]];
    const no = await owner.commit('t', [0, deposit(50)], [1, withdraw(50)]);
    assert.deepEqual([brief(no), balances(no)], [poor(false), [100, 10]]);
    assert(no.replies.every(reply => reply.status === 'REFUSED'));
    const both = await owner.commit('u', [0, withdraw(0)], [1, withdraw(50)]);
    assert.deepEqual(brief(both), ['REFUSED', 0, 'the amount must be positive', [[3, false, 'the amount must be positive'], [3, false, 'insufficient funds']]]);
    const same = await owner.commit('u', [0, withdraw(0)], [1, withdraw(50)]);
    assert(same.status === 'REFUSED' && same.replies.every(reply => reply.duplicate), 'a repeat at once is a repeat');
    assert.deepEqual(rows(owner.db).events, before);
    await owner.submit('more', 1, deposit(1000));
    assert.deepEqual(brief(await owner.commit('t', [0, deposit(50)], [1, withdraw(50)])), poor(true), 'also when there is enough money');
    await owner.close();
    owner = await reopen(owner.db);
    assert.deepEqual(brief(await owner.commit('t', [0, deposit(50)], [1, withdraw(50)])), poor(true), 'also from the next owner');
    assert.deepEqual(balances(await owner.commit('v', [0, deposit(50)], [1, withdraw(50)])), [150, 960]);
    await owner.close();
  });

  test('a fault stores nothing, and the ID can be used again', async () => {
    const owner = await accounts(), most = 2n ** 63n - 1n;
    await owner.commit('t', [0, withdraw(5)], [1, deposit(5)]);
    await owner.submit('max', 1, deposit(most - 15n));
    const before = rows(owner.db);
    const fault = async (part, detail, ...commands) => assert.deepEqual(brief(await owner.commit('f', ...commands)), ['FAULT', part, detail, []]);
    await fault(1, 'ArithmeticOverflowError', [0, withdraw(1)], [1, deposit(1)]);
    await fault(1, 'ArithmeticOverflowError', [0, withdraw(1000)], [1, deposit(1)]);
    await fault(0, 'INVALID_COMMAND: UNKNOWN_CASE', [1, u32(9)], [0, withdraw(1)]);
    await fault(1, 'SAME_ACTOR_TWICE', [0, withdraw(1)], [0, deposit(1)]);
    await fault(null, 'INVALID_TRANSACTION');
    assert.deepEqual(brief(await owner.commit('t', [0, withdraw(5)], [1, deposit(5)])), ['COMMITTED', null, '', [[4, true, ''], [4, true, '']]],
      'it would overflow now, but it is stored already');
    assert.deepEqual(rows(owner.db), before);
    assert.equal((await owner.commit('f', [1, withdraw(1)], [0, deposit(1)])).status, 'COMMITTED');
    assert.deepEqual(brief(await owner.elsewhere('g', [0, deposit(1)], [1, withdraw(1)])), ['FAULT', 1, 'DIFFERENT_STORES', []]);
    await owner.close();
  });

  test('an actor with a new owner stops the transaction, but not the other actors', async () => {
    const owner = await accounts(), next = await start(owner.db, [bank, 'bob']);
    assert.deepEqual(brief(await owner.commit('t', [0, withdraw(5)], [1, deposit(5)])), ['STALE', 1, 'STALE_EPOCH', []]);
    assert.equal((await owner.submit('x', 0, withdraw(1))).status, 'COMMITTED', 'Ada goes on');
    assert.deepEqual(brief(await owner.commit('t', [0, withdraw(5)], [1, deposit(5)])), ['UNAVAILABLE', 1, 'STALE_EPOCH', []]);
    assert.equal((await next.submit('y', 0, deposit(1))).status, 'COMMITTED');
    await Promise.all([owner.close(), next.close()]);
    assert.equal(sql(owner.db, "SELECT count(*) AS n FROM operations WHERE operation='t'")[0].n, 0);
  });

  test('a commit with an unknown outcome is settled before the answer', async () => {
    let owner = await accounts();
    const go = op => owner.commit(op, [0, withdraw(1)], [1, deposit(1)]);
    for (const [i, how] of ['lose 1', 'hide 1', 'lose 2', 'hide 2'].entries()) {
      await owner.say(how);
      assert.deepEqual(brief(await go(how.replace(' ', '-'))), ['COMMITTED', null, '', [[4 + i, false, ''], [4 + i, false, '']]], how);
      await owner.say('lose 1');
      assert((await go(how.replace(' ', '-'))).replies.every(reply => reply.duplicate), 'a retry is a retry, also if its own commit fails first');
    }
    for (const how of ['lose 3', 'hide 3']) {
      await owner.say(how);
      assert.deepEqual(brief(await go('x-' + how[0])), ['OUTCOME_UNKNOWN', null, 'COMMIT_FAILED', []]);
      for (const actor of [0, 1]) assert.equal((await owner.submit('next', actor, deposit(1))).status, 'UNAVAILABLE', 'both have stopped');
      await owner.close();
      owner = await reopen(owner.db);
      const settled = await go('x-' + how[0]);
      assert.deepEqual([settled.status, settled.replies.map(reply => reply.duplicate)], ['COMMITTED', [how[0] === 'h', how[0] === 'h']]);
    }
    assert.deepEqual(balances(await go('last')), [93, 17]);
    await owner.close();
  });

  test('a kill before the commit loses all of it, and a kill after it loses nothing', async () => {
    let owner = await accounts();
    for (const [when, expected] of [['before-append', [100, 10]], ['after-commit', [95, 15]]]) {
      await owner.say(`hold ${when}`);
      assert.equal(await owner.commit('t', [0, withdraw(5)], [1, deposit(5)]), 'holding');
      await owner.kill();
      owner = await reopen(owner.db);
      assert.deepEqual(balances(owner.first), expected, when);
    }
    assert((await owner.commit('t', [0, withdraw(5)], [1, deposit(5)])).replies.every(reply => reply.duplicate));
    await owner.close();
  });

  test('random kills never leave half a transfer, and no reader sees one', async () => {
    const first = await accounts(), {db} = first;
    await first.close();
    let acknowledged = 0, reads = 0, over = false;
    // Every read must find each transfer in both accounts or in none.
    const watching = (async () => {
      const file = new DatabaseSync(db, {readOnly: true});
      const half = file.prepare("SELECT operation FROM operations WHERE operation LIKE 't-%' GROUP BY operation HAVING count(*)<>2");
      for (; !over; reads++) {
        assert.deepEqual(half.all(), []);
        await new Promise(done => setTimeout(done, 1));
      }
      file.close();
    })();
    for (let kills = 0; kills < 20; kills++) {
      const owner = await reopen(db), [ada, bob] = balances(owner.first);
      assert.equal(ada + bob, 110);
      assert(bob - 10 === acknowledged || bob - 10 === acknowledged + 1, `${bob - 10} after ${acknowledged}`);
      const last = acknowledged + 2 + Math.floor(Math.random() * 4);
      for (;;) {
        const next = acknowledged + 1;
        if (next === last) setTimeout(() => owner.kill(), Math.random() * 20); // Transfers continue until it dies.
        const reply = await owner.commit(`t-${next}`, [1, deposit(1)], [0, withdraw(1)]);
        if (reply === undefined) break;
        assert.equal(reply.status, 'COMMITTED');
        acknowledged = next;
        if (acknowledged === 95) break;
      }
      await owner.kill();
      if (acknowledged === 95) break;
    }
    over = true;
    await watching;
    const owner = await reopen(db), [ada, bob] = balances(owner.first);
    console.log(`${acknowledged} transfers, ${reads} reads`);
    assert(acknowledged >= 20 && reads >= 20);
    assert.equal(ada + bob, 110);
    await owner.close();
  });

  test('actors of different types, and effects', async () => {
    const db = fresh('.db'), owner = await start(db, [publishing, 'ada'], [counter, 'transfers']);
    await owner.submit('open', 0, open('Ada'));
    await owner.submit('in', 0, deposit(100));
    const done = await owner.commit('t', [1, i64(7)], [0, withdraw(30)]);
    assert.deepEqual([done.status, done.actors[1].state, done.actors[0].effects.length], ['COMMITTED', i64(7).toString('hex'), 1]);
    assert.match(done.actors[0].effects[0], /^t:0:/);
    assert.deepEqual((await owner.commit('t', [0, withdraw(30)], [1, i64(7)])).actors[0].effects, [], 'a retry sends nothing');
    const no = await owner.commit('u', [0, withdraw(30)], [1, i64(-1)]);
    assert.deepEqual([no.status, no.part, no.detail, no.actors[0].effects], ['REFUSED', 1, 'no', []], 'a refused transaction sends nothing');
    // No events from one of them is a yes.
    const none = await owner.commit('v', [0, withdraw(30)], [1, i64(0)]);
    assert.deepEqual([none.status, none.replies.map(reply => reply.version), none.actors[0].effects.length], ['COMMITTED', [5, 2], 1]);
    await owner.close();
    const next = await start(db, [publishing, 'ada'], [counter, 'transfers']);
    assert.deepEqual(next.first.actors[0].effects.map(effect => effect.split(':')[0]), ['t', 'v']);
    await next.close();
  });

  test('limits hold for the whole commit', async () => {
    const db = fresh('.db'), many = Array.from({length: 65}, (_, i) => [counter, `c-${i}`]);
    const owner = await start(db, ...many), each = (n, value) => Array.from({length: n}, (_, i) => [i, i64(value)]);
    assert.deepEqual(brief(await owner.commit('a', ...each(65, 1))), ['FAULT', null, 'INVALID_TRANSACTION', []]);
    assert.equal((await owner.commit('a', ...each(64, 1))).status, 'COMMITTED');
    assert.deepEqual(brief(await owner.commit('b', ...each(2, 200))), ['FAULT', null, 'TOO_LARGE', []]);
    assert.equal((await owner.commit('b', [0, i64(200)], ...each(50, 1).slice(1))).status, 'COMMITTED', 'the owner goes on');
    await owner.close();
    // The commit also saved the state of the actor with more than 100 new events.
    assert.deepEqual(sql(db, 'SELECT sequence FROM snapshots').map(row => row.sequence), [202]);
    const next = await start(db, ...many);
    assert.deepEqual(next.first.actors.slice(0, 2).map(actor => actor.state), [201, 2].map(n => i64(n).toString('hex')));
    await next.close();
  });

  test('a lost half is noticed', async () => {
    const owner = await accounts();
    await owner.commit('t', [0, withdraw(5)], [1, deposit(5)]);
    sql(owner.db, "DROP TRIGGER operations_no_delete; DELETE FROM operations WHERE operation='t' AND rowid=(SELECT max(rowid) FROM operations)", true);
    assert.deepEqual(brief(await owner.commit('t', [0, withdraw(5)], [1, deposit(5)])), ['UNAVAILABLE', 1, 'CORRUPT_JOURNAL', []]);
    await owner.close();
  });

  test('the file has the rows of the Rust journal', async () => {
    const {steps, rows: expected} = JSON.parse(fixture('transaction-vectors-v1.json')), db = fresh('.db');
    let owner;
    for (const step of steps) {
      if (step.take) {
        await owner?.close();
        owner = await start(db, ...step.take.map(key => [bank, key]));
      } else {
        const commands = step.commands.map(([actor, bytes]) => [actor, Buffer.from(bytes, 'hex')]);
        const answer = step.alone ? await owner.submit(step.operation, ...commands[0]) : await owner.commit(step.operation, ...commands);
        assert.equal(answer.status, step.status, step.operation);
      }
    }
    await owner.close();
    assert.deepEqual(rows(db), expected);
  });
});
