// Starts event_sourced_calls_v1_host.cpp with three actor types, and writes its requests.
import {execFile, spawn} from 'node:child_process';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {createInterface} from 'node:readline';
import {DatabaseSync} from 'node:sqlite';
import {promisify} from 'node:util';

const run = promisify(execFile);
const root = new URL('..', import.meta.url).pathname;
const compiler = process.env.ATTO_LLVM ?? join(root, 'nominal-compiler/target/debug/atto-llvm');
const cxx = process.env.CXX ?? 'clang++';
const checks = process.env.ES_SANITIZE ?? 'address,undefined', sanitize = checks && [`-fsanitize=${checks}`];
const dir = mkdtempSync(join(tmpdir(), 'atto-calls-'));
const running = new Set();
let files = 0;
export const fresh = suffix => join(dir, `${++files}${suffix}`);

const bank = readFileSync(join(root, 'tests/fixtures/event-sourced-actor-v1/bank_account.atto'), 'utf8');
const mixed = `
use namespace demo.mixed;
define enum Change { Set { open: bool, note: string, by: int }, Silent }
define record Seen as bool open; string note; int by; end
define durable actor Mixed implements EventSourced<Seen, Change, Change> as
  state { let Seen seen = Seen { open: false, note: "", by: 0 }; }
  pure decide(Seen seen, Change change): Result<Array<Change>, string> {
    do match change over
      on Change.Set { open, note, by } -> { return Ok([Change.Set({ open: open, note: note, by: by })]); }
      on Change.Silent -> { return Err(""); }
    end
  }
  pure apply_event(Seen seen, Change event): Seen {
    return match event over
      on Change.Set { open, note, by } -> Seen { open: open, note: note, by: by };
      on Change.Silent -> seen;
    end;
  }
end`;
const number = `
use namespace demo.count;
define durable actor Counter implements EventSourced<int, int, int> as
  state { let int total = 0; }
  pure decide(int total, int change): Result<Array<int>, string> { return Ok([change]); }
  pure apply_event(int total, int event): int { return total + event; }
end`;

const door = `
use namespace demo.door;
define enum Door { Shut, Open { by: string, times: int } }
define durable actor Gate implements EventSourced<Door, int, int> as
  state { let Door door = Door.Shut; }
  pure decide(Door door, int change): Result<Array<int>, string> { return Ok([change]); }
  pure apply_event(Door door, int event): Door {
    return match door over
      on Door.Shut -> Door.Open({ by: "é:", times: event });
      on Door.Open { by, times } -> Door.Open({ by: by, times: event });
    end;
  }
end`;

const host = (async () => {
  const out = fresh('.host');
  await run(cxx, ['-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pedantic', ...({c: ['-DC_HOST'], calls: ['-DC_CALLS']}[process.env.ES_HOST] ?? []), ...sanitize, `-I${join(root, 'src/main/cpp/oreslang/runtime')}`, `-I${join(root, 'tests')}`,
    join(root, 'tests/event_sourced_calls_v1_host.cpp'), '-lsqlite3', ...(process.platform === 'linux' ? ['-ldl'] : []), '-o', out]);
  return out;
})();
host.catch(() => {});
const libraries = Promise.all([bank, mixed, number, door].map(async source => {
  const [atto, ir, out] = [fresh('.atto'), fresh('.ll'), fresh('.so')];
  writeFileSync(atto, source);
  await run(compiler, ['--event-sourced-actor-v1', atto, '-o', ir]);
  await run(cxx, ['-O1', '-shared', '-fPIC', '-Wno-override-module', ir, '-o', out]);
  return out;
}));
libraries.catch(() => {});

export const item = text => `${[...String(text)].length}:${text}`;
export const list = (...texts) => texts.map(item).join('');
export const account = (key, ...command) => list('demo.bank', 'BankAccount.account', key, ...command);
export const open = owner => [1, owner], deposit = amount => [2, amount], withdraw = amount => [3, amount], close = [4];

export const named = key => list('demo.bank', 'BankAccount.account', key);

/// `db` can be several files, separated by commas.
export async function start(db = fresh('.db'), most = 1024) {
  const child = spawn(await host, [db, most, ...await libraries], {stdio: ['pipe', 'pipe', 'inherit']});
  running.add(child);
  child.stdin.on('error', () => {});
  const ended = new Promise(done => child.on('exit', code => { running.delete(child); done(code); }));
  const lines = createInterface({input: child.stdout})[Symbol.asyncIterator]();
  const raw = async request => {
    child.stdin.write(Buffer.from(request).toString('hex') + '\n');
    // The order of the questions is the order of the answers.
    const {value} = await lines.next();
    return value === undefined ? undefined : Buffer.from(value, 'hex').toString(); // undefined: it has ended
  };
  return {
    db, raw,
    submit: (operation, command) => raw(list('submit', operation, command)),
    commit: (operation, ...commands) => raw(list('commit', operation, ...commands)),
    read: (...actors) => raw(list('read', ...actors)),
    fail: (times = 3, skip = 0) => child.stdin.write(`fail ${times} ${skip}\n`),
    busy: step => child.stdin.write(`busy ${step}\n`),
    lose: step => child.stdin.write(`lose ${step}\n`),
    // All of them in one call.
    together: async requests => {
      child.stdin.write(`together ${requests.length}\n`);
      return Promise.all(requests.map(raw));
    },
    commits: async () => { child.stdin.write('commits\n'); return Number((await lines.next()).value); },
    finish: async () => { child.stdin.write('finish\n'); return Number((await lines.next()).value); },
    stop: (when, times = 1) => child.stdin.write(`stop ${when} ${times}\n`),
    kill() { child.kill('SIGKILL'); return ended; },
    close() { child.stdin.end(); return ended; },
  };
}
export const done = list('committed', '');
export const sql = (file, text) => { const db = new DatabaseSync(file, {readOnly: true}); try { return db.prepare(text).all(); } finally { db.close(); } };
export const count = (file, table) => sql(file, `SELECT count(*) AS n FROM ${table}`)[0].n;

export function clean() {
  for (const child of running) child.kill('SIGKILL');
  rmSync(dir, {recursive: true, force: true});
}
