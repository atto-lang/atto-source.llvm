// Builds the service host, and runs it until it is interrupted. Used by the tests for
// killed processes and for power loss, so both check the same rules.
import assert from 'node:assert/strict';
import {execFile, spawn} from 'node:child_process';
import {createHash} from 'node:crypto';
import {join} from 'node:path';
import {createInterface} from 'node:readline';
import {DatabaseSync} from 'node:sqlite';
import {promisify} from 'node:util';

const run = promisify(execFile);
const root = new URL('..', import.meta.url).pathname;
const runtime = join(root, 'src/main/cpp/oreslang/runtime');

/// Compiles into `dir` and returns the program. `sanitize` is a list for -fsanitize, or empty.
/// ES_SERVICE_HOST is for hosts in other languages: a command that gets an actor and the
/// program to write. That program takes the arguments of event_sourced_service_v1_host.cpp.
export async function build(dir, sanitize) {
  const actor = join(root, 'tests/fixtures/event-sourced-actor-v1/publishing_account.atto');
  if (process.env.ES_SERVICE_HOST) {
    await run(process.env.ES_SERVICE_HOST, [actor, join(dir, 'host')], {maxBuffer: 1 << 26});
    return join(dir, 'host');
  }
  const compiler = process.env.ATTO_LLVM ?? join(root, 'nominal-compiler/target/debug/atto-llvm');
  const [cc, cxx] = [process.env.CC ?? 'clang', process.env.CXX ?? 'clang++'];
  const flags = ['-O1', '-g', '-pthread', ...(sanitize ? [`-fsanitize=${sanitize}`] : [])];
  const ir = join(dir, `bank${process.env.ATTO_ACTOR_OUTPUT ?? '.ll'}`), host = join(dir, 'host'), objects = [];
  const object = (source, command, options) => {
    objects.push(join(dir, `${objects.length}.o`));
    return run(command, [...flags, `-I${runtime}`, `-I${join(root, 'src/main/cpp')}`, ...options, '-c', source, '-o', objects.at(-1)]);
  };
  await Promise.all([
    run(compiler, ['--event-sourced-actor-v1', actor, '-o', ir]),
    object(join(root, 'tests/event_sourced_service_v1_host.cpp'), cxx, ['-std=c++17', '-Wall', '-Wextra', '-Werror', '-pedantic']),
    ...['NativeOresVM', 'NativeActorScheduler', 'NativeActorFuture'].map(name => object(join(runtime, `${name}.c`), cc, ['-std=c11'])),
  ]);
  await run(cxx, [...flags, '-Wno-override-module', ir, ...objects, '-lsqlite3', '-o', host]);
  return host;
}

const balance_after = now => Array.from({length: now}, (_, i) => i + 1).reduce((sum, n) => n === 1 ? 0 : n % 3 ? sum + n : sum - 1, 0);

/// Many accounts that move money as fast as they can, over several owners of one file.
/// Another actor adds up what the accounts withdraw. It learns that through effects.
export class Accounts {
  known = new Map();
  acknowledged = 0;
  stored_only = 0;
  constructor(host, file, count) { Object.assign(this, {host, file, count}); }

  /// Starts a new owner, checks what it recovered and each reply, and calls
  /// interrupt(child) at a random moment. That must end the process. The process has
  /// ended when this returns, also after a failed check.
  async round(interrupt) {
    const child = spawn(this.host, ['run', this.file, String(this.count)], {stdio: ['ignore', 'pipe', 'inherit']});
    const exited = new Promise(done => child.on('exit', (code, signal) => done(signal ?? code)));
    const opened = new Set(), wanted = this.count + Math.floor(Math.random() * 40);
    let seen = 0, interrupted;
    const stop = async () => {
      await new Promise(done => setTimeout(done, Math.random() * 10));
      this.interrupting = true;
      await interrupt(child);
    };
    this.interrupting = false;
    try {
      for await (const line of createInterface({input: child.stdout})) {
        const [, kind, name, version, balance] = /^(open|ack|lost) (\S+) (\d+) (\d+)$/.exec(line) ?? [];
        if (!kind) continue; // A kill can cut off the last line.
        const now = Number(version), last = this.known.get(name) ?? 0;
        if (kind === 'lost') {
          assert(this.interrupting, `${line} without a reason`);
          continue;
        }
        if (kind === 'open') {
          // A command whose reply nobody saw is stored completely or not at all.
          assert(now === last || now === last + 1, `${name} came back at ${now} after ${last}`);
          if (now > last) this.stored_only++;
          opened.add(name);
        } else {
          assert.equal(now, last + 1, name);
          this.acknowledged++;
        }
        // The first command opens the account. Command n deposits n, or every third withdraws 1.
        assert.equal(Number(balance), balance_after(now), `${name} at ${now}`);
        this.known.set(name, now);
        // Commands of the first accounts can be stored before the last account is open.
        if (++seen >= wanted && opened.size === this.count) interrupted ??= stop();
      }
      assert(interrupted, `the host stopped by itself: ${await exited}`);
      await interrupted;
      assert.equal(await exited, 'SIGKILL');
      assert.equal(opened.size, this.count);
    } finally {
      await Promise.allSettled([interrupted]);
      child.kill('SIGKILL');
      await exited;
    }
  }

  /// Sends the effects that are left. Then each command and each effect must be in the file once.
  async check_file() {
    await run(this.host, ['settle', this.file, String(this.count)]);
    const db = new DatabaseSync(this.file, {readOnly: true});
    const all = (sql, ...values) => db.prepare(sql).all(...values);
    // The key is the last part of the stream ID.
    const streams = new Map(all('SELECT id FROM streams').map(({id}) => [Buffer.from(id).toString('latin1').match(/[a-z]+(-\d+)?$/)[0], id]));
    const count = (sql, ...values) => all(sql, ...values)[0].n;
    for (const [name, known] of this.known) {
      const n = count('SELECT count(*) AS n FROM events WHERE stream=? AND kind>0', streams.get(name));
      assert(n === count('SELECT count(*) AS n FROM operations WHERE stream=?', streams.get(name)) && (n === known || n === known + 1), `${name}: ${n}`);
    }
    const sent = new Map(all('SELECT stream, operation, delivered FROM outbox').map(({stream, operation, delivered}) => {
      const parts = [Buffer.from(stream), Buffer.from(operation), Buffer.alloc(8)];
      const bytes = [Buffer.from('atto-effect-v1\0'), ...parts.flatMap(part => { const n = Buffer.alloc(8); n.writeBigInt64BE(BigInt(part.length)); return [n, part]; })];
      return [createHash('sha256').update(Buffer.concat(bytes)).digest('hex'), delivered];
    }));
    const received = all("SELECT operation FROM operations WHERE stream=? AND operation<>'open'", streams.get('collector')).map(row => row.operation);
    const events = count('SELECT count(*) AS n FROM events WHERE stream=? AND kind=2', streams.get('collector'));
    db.close();
    assert.equal(streams.size, this.count + 1);
    assert([...sent.values()].every(delivered => delivered === 1));
    assert.deepEqual(received.sort(), [...sent.keys()].sort());
    assert.equal(events, sent.size);
    this.effects = sent.size;
  }
}
