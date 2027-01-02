// Compiles event-sourced actors with atto-llvm and runs them on real SQLite files.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_actor_v1.test.mjs
// Another compiler with the same option works too. ATTO_ACTOR_OUTPUT=.o if it writes objects.
// ES_HOST=c runs the actors through the C interface. ES_HOST=path/to/command gives another
// host: `command ACTOR.atto OUTPUT` writes a program that does the same as
// event_sourced_c_host.cpp.
// The storage vectors come from atto-spec. In v1, the Java runtime produced the encoded
// values. In v2, the journal of atto-eventlog.rs produced the rows.
import {after, describe, test} from 'node:test';
import assert from 'node:assert/strict';
import {execFile, spawn} from 'node:child_process';
import {createHash} from 'node:crypto';
import {copyFileSync, mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {createInterface} from 'node:readline';
import {DatabaseSync} from 'node:sqlite';
import {promisify} from 'node:util';

const run = promisify(execFile);
const root = new URL('..', import.meta.url).pathname;
const fixtures = join(root, 'tests/fixtures/event-sourced-actor-v1');
const compiler = process.env.ATTO_LLVM ?? join(root, 'nominal-compiler/target/debug/atto-llvm');
const cxx = process.env.CXX ?? 'clang++';
const sanitize = (process.env.ES_SANITIZE ?? 'address,undefined') && [`-fsanitize=${process.env.ES_SANITIZE ?? 'address,undefined'}`];
const fixture = name => readFileSync(join(fixtures, name), 'utf8');
const vectors = JSON.parse(fixture('storage-vectors-v1.json')), journal = JSON.parse(fixture('storage-vectors-v2.json'));
const bank_source = fixture('bank_account.atto'), publishing_source = fixture('publishing_account.atto');
const dir = mkdtempSync(join(tmpdir(), 'atto-event-sourced-'));
after(() => rmSync(dir, {recursive: true, force: true}));
let files = 0;
const fresh = suffix => join(dir, `${++files}${suffix}`);

const host = process.env.ES_HOST ?? 'cpp';
const host_objects = Promise.all((host === 'cpp' ? ['event_sourced_actor_v1_host'] : host === 'c' ? ['event_sourced_c_host', 'event_sourced_host_library'] : []).map(async name => {
  const out = fresh('.o');
  await run(cxx, ['-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pedantic', ...sanitize,
    `-I${join(root, 'src/main/cpp/oreslang/runtime')}`, '-c', join(root, `tests/${name}.cpp`), '-o', out]);
  return out;
}));
host_objects.catch(() => {});

async function compile(source) {
  const [atto, ir] = [fresh('.atto'), fresh(process.env.ATTO_ACTOR_OUTPUT ?? '.ll')];
  writeFileSync(atto, source);
  await run(compiler, ['--event-sourced-actor-v1', atto, '-o', ir]);
  return ir;
}
const built = new Map();
function build(source) {
  if (!built.has(source)) built.set(source, (async () => {
    const out = fresh('.host');
    if (host !== 'cpp' && host !== 'c') {
      const atto = fresh('.atto');
      writeFileSync(atto, source);
      await run(host, [atto, out]);
      return out;
    }
    const [ir, objects] = [await compile(source), await host_objects];
    await run(cxx, ['-O1', '-Wno-override-module', ...sanitize, ir, ...objects, '-lsqlite3', '-o', out]);
    return out;
  })());
  return built.get(source);
}

// One running host. ask() sends a line and returns the answer's words.
async function start(source, db, key = 'account-42') {
  const child = spawn(await build(source), [db, 'tenant-a', key], {stdio: ['pipe', 'pipe', 'inherit']});
  child.stdin.on('error', () => {}); // The child was killed.
  const lines = createInterface({input: child.stdout})[Symbol.asyncIterator]();
  const exited = new Promise(done => child.on('exit', done));
  const read = async () => (await lines.next()).value;
  const effects_of = words => words.map(word => {
    const [id, operation, position, type, value] = word.split(':');
    return {id, operation, position, type: Buffer.from(type, 'hex').toString(), value};
  });
  const owner = {
    first: await read(),
    async say(line) {
      child.stdin.write(line + '\n');
      const answer = await read();
      if (answer === undefined || !answer.includes(' ')) return answer;
      const [status, version, age, state, detail, ...effects] = answer.split(' ');
      return {status, version: Number(version), duplicate: age === 'duplicate', state, detail: detail === '-' ? '' : Buffer.from(detail, 'hex').toString(),
        ...(effects.length && {effects: effects_of(effects)})};
    },
    ask: (operation, command, how = 'submit') => owner.say(`${how} ${operation} ${command.toString('hex') || '-'}`),
    kill() { child.kill('SIGKILL'); return exited; },
    close() { child.stdin.end(); return exited; },
  };
  if (owner.first.startsWith('ready ')) {
    const [, version, state, replayed, epoch, ...effects] = owner.first.split(' ');
    Object.assign(owner, {version: Number(version), state, replayed: Number(replayed), epoch: Number(epoch), effects: effects_of(effects)});
  }
  return owner;
}

const sha = bytes => createHash('sha256').update(bytes).digest('hex');
const i64 = n => { const out = Buffer.alloc(8); out.writeBigInt64BE(BigInt(n)); return out; };
const digest = (name, ...parts) => sha(Buffer.concat([Buffer.from(`${name}\0`), ...parts.flatMap(part => [i64(part.length), part])]));
function parse_type(text) {
  const [form, ...lines] = text.split('\n');
  if (lines.length === 0) return {form: 'scalar', cases: [{name: '', fields: [['', text]]}]};
  const fields = part => part === '' ? [] : part.split(',').map(field => field.split(':'));
  return {form, cases: lines.slice(0, -1).map(line => form === 'record' ? {name: '', fields: fields(line)}
    : {name: line.slice(0, line.indexOf('{')), fields: fields(line.slice(line.indexOf('{') + 1, -1))})};
}
function encode(text, value) {
  const {form, cases} = parse_type(text);
  const one = form === 'enum' ? cases.find(c => c.name === value.case) : cases[0];
  const out = form === 'enum' ? [Buffer.from([0, 0, 0, cases.indexOf(one) + 1])] : [];
  for (const [name, type] of one.fields) {
    const field = form === 'scalar' ? value : value.fields[name];
    const bytes = Buffer.alloc(type === 'int' ? 8 : type === 'bool' ? 1 : 4);
    if (type === 'int') bytes.writeBigInt64BE(BigInt(field));
    else if (type === 'bool') bytes[0] = Number(field);
    else bytes.writeUInt32BE(Buffer.byteLength(field));
    out.push(bytes, type === 'string' ? Buffer.from(field) : Buffer.alloc(0));
  }
  return Buffer.concat(out);
}

const command = (name, fields = {}) => encode('enum\nOpen{owner:string}\nDeposit{amount:int}\nWithdraw{amount:int}\nClose{}\n', {case: name, fields});
const account = (owner, balance, closed = false) => encode('record\nbalance:int,closed:bool,owner:string\n', {fields: {owner, balance, closed}}).toString('hex');
const int = n => encode('int', String(n));
const counter = ({event = 'Added { amount: int }, Reset', decide = 'if (change == 0) { return Ok([Ev.Reset]); } return Ok([Ev.Added({ amount: change })]);',
  apply = 'on Ev.Added { amount } -> total + amount; on Ev.Reset -> 0;', initial = '0', name = 'Counter'} = {}) => `
use namespace demo.count;
define enum Ev { ${event} }
define durable actor ${name} implements EventSourced<int, int, Ev> as
  state { let int total = ${initial}; }
  pure decide(int total, int change): Result<Array<Ev>, string> { ${decide} }
  pure apply_event(int total, Ev event): int { return match event over ${apply} end; }
end`;
const first_counter = counter({event: 'Added { amount: int }', decide: 'return Ok([Ev.Added({ amount: change })]);', apply: 'on Ev.Added { amount } -> total + amount;'});

const TABLES = {streams: 'id', events: 'stream,sequence', operations: 'stream,head,operation', outbox: 'entry', snapshots: 'stream'};
function open(file, work, options = {}) {
  const db = new DatabaseSync(file, options);
  try { return work(db); } finally { db.close(); }
}
const rows = file => open(file, db => Object.fromEntries(Object.entries(TABLES).map(([table, order]) =>
  [table, db.prepare(`SELECT * FROM ${table} ORDER BY ${order}`).all().map(row => Object.fromEntries(Object.entries(row)
    .map(([key, value]) => [key, value instanceof Uint8Array ? {blob: Buffer.from(value).toString('hex')} : String(value)])))])), {readOnly: true});
function load(stream) {
  const file = fresh('.db');
  open(file, db => {
    db.exec('PRAGMA user_version=1');
    for (const sql of [...journal.schema].sort((a, b) => a.includes('TRIGGER') - b.includes('TRIGGER') || a.includes('INDEX') - b.includes('INDEX'))) db.exec(sql);
    for (const [table, list] of Object.entries(stream.rows)) for (const row of list) {
      const values = Object.entries(row).map(([key, value]) => value.blob !== undefined ? Buffer.from(value.blob, 'hex') : key === 'operation' ? value : BigInt(value));
      db.prepare(`INSERT INTO ${table} VALUES(${values.map(() => '?').join(',')})`).run(...values);
    }
  }, {enableForeignKeyConstraints: false});
  return file;
}
// The shared rows have made-up replay rules. Every compiler has its own.
function with_rules(stored, rules) {
  const out = structuredClone(stored);
  for (const row of out.snapshots) {
    row.state.blob = rules + row.state.blob.slice(64);
    const event = out.events.find(e => e.sequence === row.sequence).digest.blob;
    row.digest.blob = digest('atto-journal-snapshot-v1', Buffer.from(event, 'hex'), i64(row.sequence), i64(row.epoch), Buffer.from([0, 0, 0, 1]), Buffer.from(row.state.blob, 'hex'));
  }
  return out;
}

// For transactions between journals. The Rust journal also adds them to every file, and the vectors are older.
const promises = [
  "CREATE TRIGGER prepared_streams_wait BEFORE UPDATE OF head ON streams WHEN NEW.head<>OLD.head AND EXISTS(SELECT 1 FROM prepared WHERE stream=NEW.id) BEGIN SELECT RAISE(ABORT,'the stream waits for a transaction'); END",
  'CREATE TABLE prepared( stream BLOB PRIMARY KEY REFERENCES streams(id), operation TEXT NOT NULL, request BLOB NOT NULL, expected INTEGER NOT NULL, home BLOB NOT NULL, change BLOB NOT NULL, digest BLOB NOT NULL ) WITHOUT ROWID',
];

describe('event-sourced actors', {concurrency: 4}, () => {
  test('the C interface refuses a wrong order of calls, and threads can share a store', {skip: host !== 'c'}, async () => {
    const [ir, [, library]] = [await compile(bank_source), await host_objects], nodes = fresh('.o');
    const options = ['-std=c++17', '-g', '-Wall', '-Wextra', '-Werror', '-pedantic', '-Wno-override-module', ...sanitize, `-I${join(root, 'src/main/cpp/oreslang/runtime')}`];
    await run(cxx, [...options, '-DATTO_EVENT_SOURCED_NODES="event_sourced_nodes_fixture.hpp"', `-I${join(root, 'tests')}`,
      '-c', join(root, 'tests/event_sourced_host_library.cpp'), '-o', nodes]);
    for (const [built, args] of [[library, []], [nodes, ['nodes']]]) {
      const out = fresh('.host');
      await run(cxx, [...options, join(root, 'tests/event_sourced_c_host_order.cpp'), ir, built, '-lsqlite3', '-o', out]);
      assert.equal((await run(out, [fresh('.db'), ...args])).stdout, 'ok\n');
    }
  });

  test('values have the bytes that Java writes, and no others are read', {skip: host !== 'cpp'}, async () => {
    const child = spawn(await build(bank_source), ['--types'], {stdio: ['pipe', 'pipe', 'inherit']});
    const h = text => Buffer.from(text).toString('hex') || '-';
    const asked = [];
    for (const {type, value, encoding, identity} of vectors.values) {
      assert.equal(encode(type, value).toString('hex'), encoding);
      asked.push([`value ${h(type)} ${encoding}`, `${encoding} ${identity}`]);
    }
    for (const {type, bytes, error} of vectors.invalid_bytes) asked.push([`value ${h(type)} ${bytes || '-'}`, error]);
    for (const type of vectors.invalid_types) asked.push([`value ${h(type)} -`, 'UNSUPPORTED_TYPE']);
    for (const {from, to, allowed} of vectors.type_changes) asked.push([`extends ${h(to)} ${h(from)}`, String(allowed)]);
    // Every way to pad the last SHA-256 block.
    for (let length = 0; length < 130; length++) {
      const bytes = Buffer.alloc(length, length + 1);
      asked.push([`sha256 ${bytes.toString('hex') || '-'}`, sha(bytes)]);
    }
    child.stdin.end(asked.map(([line]) => line + '\n').join(''));
    const answers = [];
    for await (const line of createInterface({input: child.stdout})) answers.push(line);
    assert.deepEqual(answers.map((answer, i) => [asked[i][0], answer]), asked);
  });

  test('fields are stored in the same order as in Java', async () => {
    const {declared, type} = vectors.field_order;
    const zero = {int: '0', bool: 'false', string: '""'};
    const out = await compile(`use namespace demo;
      define record Order as ${declared.map(f => f + ';').join(' ')} end
      define durable actor Orders implements EventSourced<Order, int, int> as
        state { let Order order = Order { ${declared.map(f => f.replace(/:(.*)/, (_, t) => `: ${zero[t]}`)).join(', ')} }; }
        pure decide(Order order, int c): Result<Array<int>, string> { return Ok([]); }
        pure apply_event(Order order, int e): Order { return order; }
      end`);
    // An object holds the text itself. In LLVM IR, each byte is an escape.
    const bytes = out.endsWith('.ll') ? [...type, '\0'].map(c => '\\' + c.charCodeAt(0).toString(16).toUpperCase().padStart(2, '0')).join('') : type + '\0';
    assert(readFileSync(out).includes(bytes));
  });

  const program_of = (stream, type) => stream === journal.streams[0] ? publishing_source : type.includes('Reset') ? counter() : first_counter;

  for (const stream of journal.streams) test(`${stream.name}: the file has the rows of the Rust journal`, async () => {
    const db = fresh('.db');
    let owner;
    for (const step of stream.steps) {
      if (step.do === 'take') {
        await owner?.close();
        const source = program_of(stream, step.event_type);
        // Owners on one disk count up by one, and the shared epochs have gaps.
        if (Number(step.epoch) > 1) {
          if (!owner) await (await start(source, db, stream.stream.key)).close();
          open(db, file => file.exec(`UPDATE streams SET epoch=${step.epoch - 1}`));
        }
        owner = await start(source, db, stream.stream.key);
        assert.equal(owner.epoch, Number(step.epoch));
      } else if (step.do === 'snapshot') assert.equal(await owner.say('save'), 'saved');
      else if (step.do === 'delivered') {
        assert.equal(owner.effects.find(e => e.operation === step.operation_id && e.position === step.position).id, step.effect_id);
        assert.equal((await owner.say(`confirm ${step.operation_id} ${step.position}`)).status, 'COMMITTED');
      } else {
        const reply = await owner.ask(step.operation_id, encode(stream.command_type, step.command)), {answer} = step;
        assert.deepEqual([reply.status, reply.duplicate], [answer.status, answer.duplicate ?? false], step.operation_id);
        if (answer.version) assert.equal(reply.version, Number(answer.version));
        if (answer.status === 'REFUSED') assert.equal(reply.detail, answer.reason);
        assert.equal(reply.state, answer.status === 'COMMITTED' && !answer.duplicate ? encode(stream.state_type, step.state).toString('hex') : '-');
      }
    }
    await owner.close();
    const found = rows(db);
    assert.deepEqual(found, with_rules(stream.rows, found.snapshots[0].state.blob.slice(0, 64)));
    const schema = open(db, file => file.prepare("SELECT sql FROM sqlite_master WHERE sql IS NOT NULL AND name NOT LIKE 'sqlite_%' ORDER BY type DESC,name").all().map(r => r.sql));
    assert.deepEqual(schema.filter(one => !one.includes(' prepared')), journal.schema);
    assert.deepEqual(schema.filter(one => one.includes(' prepared')), promises);
  });

  test('takes over a file of the Rust journal', async () => {
    const [stream, evolved] = journal.streams, db = load(stream);
    const owner = await start(publishing_source, db);
    const state = (balance) => encode(stream.state_type, {fields: {owner: 'Zoë', balance}}).toString('hex');
    assert.deepEqual([owner.epoch, owner.version, owner.state, owner.replayed], [9, 5, state(0), 5], 'the saved state has other rules');
    assert.deepEqual(owner.effects.map(e => [e.operation, e.type, e.value]), [['op-7', stream.effect_type, encode(stream.effect_type, {fields: {amount: 70, balance: 0, owner: 'Zoë'}}).toString('hex')]]);
    assert.deepEqual(await owner.ask('op-2', command('Withdraw', {amount: 5})), {status: 'REFUSED', version: 2, duplicate: true, state: '-', detail: 'not enough money'});
    assert.equal((await owner.ask('op-8', command('Deposit', {amount: 4}))).state, state(4));
    await owner.close();
    assert.deepEqual(rows(db).events.slice(0, 5), stream.rows.events);
    const next = await start(first_counter, load(evolved), evolved.stream.key);
    assert.deepEqual([next.version, next.state], [7, int(16).toString('hex')]);
    await next.close();
  });

  test('a kill before the commit loses the command, and a kill after it does not', async () => {
    const db = fresh('.db'), deposit = command('Deposit', {amount: 7});
    let owner = await start(bank_source, db);
    await owner.ask('open', command('Open', {owner: 'Ada'}));
    assert.equal(await owner.ask('d', deposit, 'hold-before'), 'holding');
    await owner.kill();
    owner = await start(bank_source, db);
    assert.deepEqual([owner.version, owner.state], [2, account('Ada', 0)]);
    assert.equal(await owner.ask('d', deposit, 'hold-after'), 'holding');
    await owner.kill();
    owner = await start(bank_source, db);
    assert.deepEqual([owner.version, owner.state], [3, account('Ada', 7)]);
    const retry = await owner.ask('d', deposit);
    assert.deepEqual([retry.status, retry.version, retry.duplicate], ['COMMITTED', 3, true]);
    await owner.close();
  });

  test('a commit with an unknown outcome is settled before the answer', async () => {
    const db = fresh('.db');
    let owner = await start(publishing_source, db);
    await owner.ask('open', command('Open', {owner: 'Ada'}));
    await owner.ask('in', command('Deposit', {amount: 10}));
    for (const [i, how] of ['lose 1', 'hide 1', 'lose 2', 'hide 2'].entries()) {
      assert.equal(await owner.say(how), 'armed');
      const reply = await owner.ask(how.replace(' ', '-'), command('Withdraw', {amount: 1}));
      assert.deepEqual([reply.status, reply.version, reply.duplicate, reply.effects?.length], ['COMMITTED', 4 + i, false, 1], how);
      assert.equal(await owner.say('lose 1'), 'armed');
      const retry = await owner.ask('in', command('Deposit', {amount: 10}));
      assert.deepEqual([retry.version, retry.duplicate], [3, true], 'a retry is a retry, also if its own commit fails first');
    }
    assert.equal(await owner.say('lose 3'), 'armed');
    assert.equal((await owner.ask('lost', command('Withdraw', {amount: 1}))).status, 'OUTCOME_UNKNOWN');
    assert.equal((await owner.ask('next', command('Withdraw', {amount: 1}))).status, 'UNAVAILABLE', 'the owner has stopped');
    await owner.close();
    owner = await start(publishing_source, db);
    assert.deepEqual([owner.version, owner.effects.length], [7, 4], 'each was stored once');
    assert.equal((await owner.ask('lost', command('Withdraw', {amount: 1}))).version, 8);
    await owner.close();
  });

  test('random kills lose no acknowledged command and repeat none', async () => {
    const db = fresh('.db');
    let acknowledged = 0, balance = 0, resent = 0;
    const stored = owner => owner.version === 0 ? 0 : owner.version - 1; // The event type takes the first version.
    for (let kills = 0; kills < 25; kills++) {
      const owner = await start(bank_source, db);
      // One more command than was acknowledged can be stored.
      assert(stored(owner) === acknowledged || stored(owner) === acknowledged + 1, `${owner.version} after ${acknowledged}`);
      if (stored(owner) > acknowledged) resent++;
      const last = acknowledged + 2 + Math.floor(Math.random() * 4);
      for (;;) {
        const next = acknowledged + 1;
        if (next === last + 1) setTimeout(() => owner.kill(), Math.random() * 20); // Commands continue until it dies.
        const reply = await owner.ask(`op-${next}`, next === 1 ? command('Open', {owner: 'Ada'}) : command('Deposit', {amount: next}));
        if (reply === undefined) break;
        if (next > 1) balance += next;
        assert.deepEqual([reply.status, reply.version], ['COMMITTED', next + 1]);
        assert.equal(reply.state, reply.duplicate ? '-' : account('Ada', balance));
        acknowledged = next;
      }
    }
    const owner = await start(bank_source, db);
    console.log(`25 kills, ${acknowledged} acknowledged commands, ${resent} kills between commit and reply`);
    assert(acknowledged >= 50);
    assert(stored(owner) - acknowledged <= 1);
    await owner.close();
  });

  test('an owner that was replaced can neither write nor look up', async () => {
    const db = fresh('.db'), open = command('Open', {owner: 'Ada'});
    const [old, older] = [await start(bank_source, db), await start(bank_source, db)].reverse();
    assert.equal((await older.ask('open', open)).status, 'STALE');
    await old.ask('open', open);
    const owner = await start(bank_source, db);
    assert.deepEqual([older.epoch, old.epoch, owner.epoch], [1, 2, 3]);
    assert.deepEqual([(await old.ask('open', open)).status, (await old.ask('x', command('Close'))).status], ['STALE', 'UNAVAILABLE']);
    assert.equal((await owner.ask('d', command('Deposit', {amount: 1}))).version, 3);
    await Promise.all([older.close(), old.close(), owner.close()]);
  });

  test('a refusal is final, and a fault stores nothing', async () => {
    const db = fresh('.db'), max = 2n ** 63n - 1n;
    let owner = await start(bank_source, db);
    await owner.ask('open', command('Open', {owner: 'Ada'}));
    const refused = duplicate => ({status: 'REFUSED', version: 2, duplicate, state: '-', detail: 'insufficient funds'});
    assert.deepEqual(await owner.ask('w', command('Withdraw', {amount: 5})), refused(false));
    await owner.ask('max', command('Deposit', {amount: max}));
    assert.deepEqual(await owner.ask('w', command('Withdraw', {amount: 5})), refused(true), 'also when there is enough money');
    await owner.close();
    owner = await start(bank_source, db);
    assert.deepEqual(await owner.ask('w', command('Withdraw', {amount: 5})), refused(true), 'also from the next owner');
    const before = rows(db);
    const fault = async (op, bytes, detail) => assert.deepEqual(await owner.ask(op, bytes), {status: 'FAULT', version: 0, duplicate: false, state: '-', detail});
    await fault('one', command('Deposit', {amount: 1}), 'ArithmeticOverflowError');
    await fault('big', command('Open', {owner: 'x'.repeat(1 << 20)}), 'INVALID_COMMAND: TOO_LARGE');
    await fault('bad', Buffer.from('00000009', 'hex'), 'INVALID_COMMAND: UNKNOWN_CASE');
    await fault('Zoë', command('Close'), 'INVALID_COMMAND: INVALID_NAME');
    await fault('x'.repeat(129), command('Close'), 'INVALID_COMMAND: INVALID_NAME');
    // Deciding the same command again would overflow now, but it is stored already.
    assert.deepEqual(await owner.ask('max', command('Deposit', {amount: max})), {status: 'COMMITTED', version: 3, duplicate: true, state: '-', detail: ''});
    assert.equal((await owner.ask('max', command('Deposit', {amount: 1}))).status, 'CONFLICT');
    assert.deepEqual(rows(db), before);
    assert.equal((await owner.ask('one', command('Withdraw', {amount: 1}))).status, 'COMMITTED', 'the ID of a fault can be used');
    const none = await start(counter({decide: 'return Ok([]);'}), db, 'counter');
    for (const duplicate of [false, true]) {
      const reply = await none.ask('a', int(1));
      assert.deepEqual([reply.status, reply.version, reply.duplicate], ['COMMITTED', 0, duplicate]);
    }
    await Promise.all([owner.close(), none.close()]);
  });

  test('limits', async () => {
    const list = n => `return Ok([${Array(n).fill('Ev.Added({ amount: change })')}]);`, db = fresh('.db');
    const many = await start(counter({decide: `if (change == 0) { ${list(256)} } ${list(255)}`}), db, 'many');
    // The event type is stored with the first command, and takes one of the 256 places.
    assert.equal((await many.ask('a', int(0))).detail, 'TOO_LARGE');
    assert.equal((await many.ask('b', int(1))).version, 256);
    assert.equal((await many.ask('a', int(0))).version, 512);
    const owner = await start(bank_source, db);
    assert.equal((await owner.ask('a', command('Open', {owner: 'x'.repeat(65536)}))).detail, 'TOO_LARGE');
    // This event fits, but the state does not fit in a snapshot. Then there is none.
    assert.equal((await owner.ask('a', command('Open', {owner: 'x'.repeat(65500)}))).status, 'COMMITTED');
    assert.equal(await owner.say('save'), 'saved');
    await Promise.all([many.close(), owner.close()]);
    assert.equal(rows(db).snapshots.length, 1);
    const again = await start(bank_source, db);
    assert.deepEqual([again.replayed, again.state], [2, account('x'.repeat(65500), 0)]);
    await again.close();
  });

  test('effects are sent until a receiver has stored them', async () => {
    const db = fresh('.db'), type = journal.streams[0].effect_type;
    const receipt = (amount, balance) => encode(type, {fields: {owner: 'Ada', amount, balance}}).toString('hex');
    let sender = await start(publishing_source, db);
    await sender.ask('open', command('Open', {owner: 'Ada'}));
    assert.equal((await sender.ask('in', command('Deposit', {amount: 100}))).effects, undefined);
    const {effects: [first]} = await sender.ask('out-1', command('Withdraw', {amount: 30}));
    assert.deepEqual([first.type, first.value], [type, receipt(30, 70)]);
    assert.equal((await sender.ask('out-1', command('Withdraw', {amount: 30}))).effects, undefined, 'a retry publishes nothing');
    assert.equal(await sender.ask('out-2', command('Withdraw', {amount: 20}), 'hold-after'), 'holding');
    await sender.kill();
    sender = await start(publishing_source, db);
    assert.deepEqual(sender.effects.map(e => [e.operation, e.value]), [['out-1', receipt(30, 70)], ['out-2', receipt(20, 50)]], 'the second one was never sent');
    assert.deepEqual(sender.effects[0], first, 'the ID stays the same');
    // The receiver is a different kind of actor in another file. It uses the effect's ID.
    const other = fresh('.db'), receiver = await start(counter(), other, 'savings');
    for (const [effect, amount] of [[first, 30], [sender.effects[1], 20], [first, 30]]) assert.equal((await receiver.ask(effect.id, int(amount))).status, 'COMMITTED');
    await receiver.close();
    assert.equal((await sender.say('confirm out-1 0')).status, 'COMMITTED');
    assert.equal((await sender.say('confirm out-1 0')).status, 'COMMITTED');
    assert.equal((await sender.say('confirm out-1 1')).detail, 'UNKNOWN_EFFECT');
    await sender.close();
    const [last, savings] = [await start(publishing_source, db), await start(counter(), other, 'savings')];
    assert.deepEqual(last.effects.map(e => e.operation), ['out-2']);
    assert.equal(savings.state, int(50).toString('hex'), 'each transfer arrived once');
    assert.equal((await sender.say('confirm out-2 0')), undefined);
    await Promise.all([last.close(), savings.close()]);
  });

  test('a start reads few events, and gives the same state as reading all of them', async () => {
    const db = fresh('.db');
    let owner = await start(first_counter, db, 'c'), total = 0;
    for (let n = 1; n <= 230; n++) { total += n; await owner.ask(`op-${n}`, int(n)); }
    await owner.close();
    owner = await start(first_counter, db, 'c');
    assert.deepEqual([owner.version, owner.state, owner.replayed], [231, int(total).toString('hex'), 31]);
    await owner.close();
    open(db, file => file.exec('DELETE FROM snapshots'));
    owner = await start(first_counter, db, 'c');
    assert.deepEqual([owner.version, owner.state, owner.replayed], [231, int(total).toString('hex'), 231]);
    assert.equal((await owner.ask('op-7', int(7))).duplicate, true);
    await owner.close();
  });

  test('a changed program replays, and keeps or refuses old events', async () => {
    const db = fresh('.db');
    const open = async (source, check, commands = []) => {
      const owner = await start(source, db, 'c');
      if (typeof check === 'string') return assert.equal(owner.first, `failed ${check}`);
      assert.deepEqual([owner.version, BigInt('0x' + owner.state), owner.replayed], [check[0], BigInt(check[1]), check[2]]);
      for (const [op, n] of commands) assert.equal((await owner.ask(op, int(n))).status, 'COMMITTED');
      await owner.say('save');
      await owner.close();
    };
    const changes = [source => source.replace('return Ok([Ev', 'if (change < 0) { return Err("no"); } return Ok([Ev'),
      source => source.replaceAll('change', 'delta').replace('define enum', '// comment\ndefine enum'),
      source => source.replace('total + amount', 'total + amount * 2'), source => source.replace('int total = 0', 'int total = 100')].map(change => change(first_counter));
    await Promise.all(changes.map(build));
    await open(first_counter, [0, 0, 0], [['a', 5], ['b', 6]]);
    await open(first_counter, [3, 11, 0]);
    await open(changes[0], [3, 11, 0]);
    await open(changes[1], [3, 11, 0]);
    await open(changes[2], [3, 22, 3]);
    await open(changes[3], [3, 111, 3]);
    await open(counter(), [3, 11, 3], [['r', 0], ['c', 3]]);
    await open(counter({event: 'Reset, Added { amount: int }'}), 'EVENT_TYPE_CHANGED');
    await open(counter({event: 'Plus { amount: int }, Reset', decide: 'return Ok([Ev.Reset]);', apply: 'on Ev.Plus { amount } -> total + amount; on Ev.Reset -> 0;'}), 'EVENT_TYPE_CHANGED');
    // The older program does not know the event "Reset".
    await open(first_counter, 'UNKNOWN_CASE');
    await open(counter(), [6, 3, 0]);
    await open(counter({name: 'Other'}), [0, 0, 0]);
    await open(counter().replace('demo.count', 'demo.other'), [0, 0, 0]);
    const text = first_counter.replace('<int, int, Ev>', '<string, int, Ev>').replace('int total = 0', 'string total = "s"').replace('decide(int', 'decide(string')
      .replace('apply_event(int total, Ev event): int', 'apply_event(string total, Ev event): string').replace('total + amount', 'total').replace('Added { amount: int }', 'Added { amount: int }, Reset')
      .replace('-> total;', '-> total; on Ev.Reset -> "reset";');
    const changed = await start(text, db, 'c');
    assert.deepEqual([changed.version, changed.state, changed.replayed], [6, encode('string', 'reset').toString('hex'), 6]);
    const retry = await changed.ask('a', int(5));
    assert.deepEqual([retry.status, retry.version, retry.duplicate], ['COMMITTED', 2, true]);
    await changed.close();
  });

  test('damaged data stops the owner', async () => {
    const good = fresh('.db');
    const owner = await start(bank_source, good);
    await owner.ask('open', command('Open', {owner: 'Ada'}));
    await owner.ask('d', command('Deposit', {amount: 1000}));
    await owner.say('save');
    await owner.ask('close', command('Close'));
    await owner.close(); // Five events. The saved state has three of them.
    const free = 'DROP TRIGGER events_no_update; DROP TRIGGER events_no_delete;', bad = 'CORRUPT_JOURNAL';
    for (const [sql, code, replay = code] of [
      ["UPDATE events SET payload=x'00' WHERE sequence=5", bad],
      ['UPDATE events SET schema=2 WHERE sequence=5', bad],
      ['UPDATE events SET epoch=2 WHERE sequence=5', bad],
      ["UPDATE events SET operation='other' WHERE sequence=5", bad],
      ['DELETE FROM events WHERE sequence=5', bad],
      ['DELETE FROM events WHERE sequence=4', bad],
      ['UPDATE streams SET head=4', bad],
      ['UPDATE streams SET head=6', bad],
      ["UPDATE streams SET digest=zeroblob(32)", bad],
      // Only a full replay reads older events.
      ["UPDATE events SET payload=x'00' WHERE sequence=2", null, bad],
      ['DELETE FROM events WHERE sequence=2', null, bad],
      // A saved state that does not belong to its event is not used.
      ["UPDATE snapshots SET state=zeroblob(109)", null],
      ['UPDATE snapshots SET sequence=2', null],
    ]) {
      const db = fresh('.db');
      copyFileSync(good, db);
      open(db, file => file.exec(free + sql), {enableForeignKeyConstraints: false});
      for (const [source, expected] of [[bank_source, code], [bank_source.replace('owner: "", balance: 0', 'owner: "?", balance: 0'), replay]]) {
        const opened = await start(source, db);
        if (expected) assert.equal(opened.first, `failed ${expected}`, sql);
        else assert.equal(opened.version, 5, sql);
        await opened.close();
      }
    }
    for (const sql of ['CREATE TABLE command_v2_events(version INTEGER)', 'PRAGMA user_version=1', 'PRAGMA user_version=2']) {
      const db = fresh('.db');
      open(db, file => file.exec(sql));
      assert.equal((await start(bank_source, db)).first, 'failed NOT_A_JOURNAL', sql);
    }
    // The actor may live in another one of them.
    const db = fresh('.db');
    copyFileSync(good, db);
    open(db, file => file.exec('PRAGMA user_version=16'));
    assert.equal((await start(bank_source, db)).first, 'failed ONE_OF_SEVERAL_JOURNALS');
  });
});
