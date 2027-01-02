#!/usr/bin/env node
// Compiles the versions of two saved actors and a host program, and runs its checks.
//   node tests/saved_actor_host_v1.mjs --compiler PATH [--sanitize 1|thread] [--carriers 1,4] [--kills 20] [--also COMMAND] [--power-cuts 20]
// COMMAND is the host of another backend that understands `crash FILE`, like
// verification/Ores.Net.DurableGeneralActors of atto-source.net. Then the two are
// killed in turn on the same file.
// --power-cuts also runs scripts/test-saved-actor-power-cut.sh, on Linux with sudo.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdirSync, readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { change, clang, image, option, program, root, run, sanitize, work } from './general_actor_harness_v1.mjs';

const programs = join(root, 'tests/fixtures/saved-actors-v1');
const ledger = readFileSync(join(programs, 'ledger.atto'), 'utf8');
const shelf = readFileSync(join(programs, 'shelf.atto'), 'utf8');
const names = [['s.log', 's.history'], ['String log', 'String history'], ['s.count', 's.total'], ['int count', 'int total'],
  ['let bool odd = false;', 'let bool odd = false;\n    let String tag = "v2";']];
const up = 'upgrade from (String log, int count, bool odd) as |old, s| -> { s.history = old.log; s.total = old.count; s.odd = old.odd; }';
const down = 'downgrade to (String log, int count, bool odd) as |cur, s| -> { s.log = cur.history; s.count = cur.total; s.odd = cur.odd; drop! cur.tag; }';
const blocks = (...lines) => ['  on_start', `  ${lines.join('\n  ')}\n\n  on_start`];
const versions = {
  V2: change(ledger, ...names, blocks(up, down)),
  OneWay: change(ledger, ...names, blocks(up)),
  Fails: change(ledger, ...names, blocks(up.replace('= old.count', '= Integer.div_trunc(old.count, old.count - 3)'), down)),
  More: change(ledger, ['let bool odd = false;', 'let bool odd = false;\n    let int extra = 7;\n    let String word = "new";']),
  Lost: change(ledger, ['    let int count = 0;\n', ''], ['      set s.count <- s.count + 1;\n', '']),
  Numbers: change(ledger, ['ActorMail<String>', 'ActorMail<int>'], ['val text = mail.value', 'val text = to_string(mail.value)']),
  Init: change(ledger, ['  on_start', '  init(int first): void using state.write { self.handle_state(critical-write |s| -> { set s.count <- first; }); }\n\n  on_start']),
  StartFails: change(ledger, ['set s.log <- s.log + "start,";', 'set s.count <- Integer.div_trunc(s.count, s.count);']),
  Durable: change(ledger, ['define actor Ledger', 'define durable actor Ledger'],
    ['    if text eq "wait"', `    self.send(text);
    self.send(Integer.div_trunc(20, 2));
    self.send(text eq "one");
    if text eq "late" do await process.sleep_async(5); self.send("later"); fi
    if text eq "wait"`]),
  EarlyOutput: change(ledger, ['  on_start(): void using state.write {', `  fnc announce(): void { self.send("early"); }
  on_start(): void using state.write {
    self.announce();`]),
  // The deploys of tests/saved_actor_host_v1_test.cpp.
  Slow: change(ledger, ['    if text eq "long"', "    if text eq \"slow\" do await process.sleep_async(60000); fi\n    if text eq \"long\""]),
  Faulty: change(ledger, ...names, blocks(up, down), ['    if text eq "long"', "    if text eq \"six\" do panic! new Error(\"a new fault\"); fi\n    if text eq \"long\""]),
  SlowStart: change(ledger, ['  on_start(): void using state.write {', '  susp on_start(): void using state.write {\n    await process.sleep_async(60000);']),
  Counter: change(ledger, ['actor Ledger', 'actor Counter']),
  ShelfV1: shelf,
  ShelfMore: change(shelf, ['new InvertedArray<Row>();\n', 'new InvertedArray<Row>();\n    let int extra = 1;\n']),
};
try {
  const host = join(work, 'host.o');
  const flags = sanitize === '0' ? ['-O2'] : ['-O1', '-g', sanitize === 'thread' ? '-fsanitize=thread' : '-fsanitize=address,undefined'];
  const made = {};
  const compiled = [run(clang.replace(/clang$/, 'clang++'), [...flags, '-std=c++17', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-I', join(root, 'src/main/cpp'), '-c',
    join(root, 'tests/saved_actor_host_v1_test.cpp'), '-o', host])];
  const waiting = Object.entries(versions);
  for (let i = 0; i < 4; ++i)
    compiled.push((async () => { for (let next; (next = waiting.shift());) made[next[0]] = await image(...next); })());
  await Promise.all(compiled);
  process.env.ATTO_SAVED_ACTOR_HOST = host;
  const binary = await program('ledger', ledger);
  const list = Object.entries(made).map(([name, { path, sha256 }]) => `${name}=${path}:${sha256}`);
  await Promise.all(option('carriers', '1,4').split(',').map(async (carriers) => {
    const directory = join(work, `carriers-${carriers}`);
    mkdirSync(directory);
    const { stdout } = await run(binary, [directory, carriers, ...list], { timeout: 300000 });
    assert.match(stdout, /^PASS saved actor host: \d+ checks$/m);
    assert.match(stdout, /^the task cleaned up$/m);
    process.stdout.write(`carriers=${carriers} ${stdout}`);
  }));
  // Kill a program that tells and runs messages, and start it again on its file.
  const file = join(work, 'killed.db'), accepted = {}, tried = {};
  const kills = Number(option('kills', '20'));
  const hosts = [[binary], ...(option('also') ? [option('also').split(' ')] : [])];
  const gains = hosts.map(() => 0);
  for (let i = 0; i < kills; ++i) {
    const child = spawn(hosts[i % hosts.length][0], [...hosts[i % hosts.length].slice(1), 'crash', file], { stdio: ['ignore', 'pipe', 'inherit'] });
    let text = '', killer;
    child.stdout.setEncoding('utf8').on('data', (part) => {
      text += part;
      killer ??= setTimeout(() => child.kill('SIGKILL'), 5 + 37 * i % 200); // it has begun
    });
    const signal = await new Promise((done) => child.on('close', (code, signal) => done(signal ?? code)));
    assert.equal(signal, 'SIGKILL');
    for (const line of text.split('\n').slice(0, -1)) {
      const [key, n] = line.replace('?', '').split(' ');
      const into = line[0] === '?' ? tried : accepted;
      if (into === accepted && Number(n) >= (into[key] ?? 0)) ++gains[i % hosts.length];
      into[key] = Math.max(into[key] ?? 0, Number(n) + 1);
    }
  }
  assert(!kills || gains.every((gain) => gain > 0), `new messages by host: ${gains}`);
  const { stdout } = await run(binary, ['check', file]);
  for (const line of stdout.trim().split('\n')) {
    const [key, count] = line.split(' ');
    assert(Number(count) >= (accepted[key] ?? 0) && Number(count) <= tried[key], `${key}: ${accepted[key]} accepted, ${tried[key]} tried, ${count} ran`);
  }
  console.log(`PASS saved actor host: ${kills} kills, ${gains.join(' + ')} new messages, by key ${stdout.trim().split('\n').join(', ')}`);
  const cuts = option('power-cuts');
  if (cuts)
    process.stdout.write((await run('sudo', ['-E', 'bash', join(root, 'scripts/test-saved-actor-power-cut.sh'), cuts, ...hosts.map((host) => host.join(' '))], { timeout: 600000 })).stdout);
} finally {
  rmSync(work, { recursive: true, force: true });
}
