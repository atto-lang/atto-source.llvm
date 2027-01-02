#!/usr/bin/env node
// Compiles the versions of two saved actors and a host program, and runs its checks.
//   node tests/saved_actor_host_v1.mjs --compiler PATH [--sanitize 1|thread] [--carriers 1,4] [--kills 20] [--sharing 10] [--also COMMAND] [--power-cuts 20]
// COMMAND is the host of another backend that understands `crash FILE`, like
// verification/Ores.Net.DurableGeneralActors of atto-source.net. Then the two are
// killed in turn on the same file.
// --sharing: how often one of three processes that share a file is killed or frozen.
// --power-cuts also runs scripts/test-saved-actor-power-cut.sh, on Linux with sudo.
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { setTimeout as sleep } from 'node:timers/promises';
import { spawn } from 'node:child_process';
import { mkdirSync, readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { change, clang, image, option, program, root, run, sanitize, work } from './general_actor_harness_v1.mjs';

const programs = join(root, 'tests/fixtures/saved-actors-v1');
const ledger = readFileSync(join(programs, 'ledger.atto'), 'utf8');
const shelf = readFileSync(join(programs, 'shelf.atto'), 'utf8');
const notes = readFileSync(join(programs, 'notes.atto'), 'utf8');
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
  Slow: change(ledger, ['    if text eq "long"', "    if text eq \"slow\" do await process.sleep_async(60000); fi\n    if text eq \"long\""],
    ['    if text eq "throw" do', `    if text eq "stuck" do
      val late = task<int> {
        try { await process.sleep_async(60000); }
        finally { await process.sleep_async(60000); }
        return 1;
      };
      await process.sleep_async(20);
      throw! new Error("asked to fail");
    fi
    if text eq "throw" do`]),
  Faulty: change(ledger, ...names, blocks(up, down), ['    if text eq "long"', "    if text eq \"six\" do panic! new Error(\"a new fault\"); fi\n    if text eq \"long\""]),
  SlowStart: change(ledger, ['  on_start(): void using state.write {', '  susp on_start(): void using state.write {\n    await process.sleep_async(60000);']),
  Counter: change(ledger, ['actor Ledger', 'actor Counter']),
  ShelfV1: shelf,
  ShelfMore: change(shelf, ['new InvertedArray<Row>();\n', 'new InvertedArray<Row>();\n    let int extra = 1;\n']),
  NotesV1: notes,
  // Its arrays have other names, and others are there from the start or gone.
  NotesMoved: change(notes, ['s.words', 's.texts'], ['s.items', 's.list'], [/  state \{[^}]*\}\n/.exec(notes)[0], `  state {
    let InvertedArray<Item> list = new InvertedArray<Item>();
    let Array<int> ids = new Array<int>();
    let Array<double> sums = new Array<double>();
    let double total = -0.0;
    let Array<String> texts = new Array<String>();
    let Mark mark = Mark.None;
  }
  upgrade from (double total, Mark mark, Array<String> words, Array<double> sums, InvertedArray<Item> items, int extra) as |old, s| -> {
    s.texts = take! old.words;
    s.list = take! old.items;
    drop! old.extra;
  }
  upgrade from (double total, Mark mark, Array<String> words, Array<double> sums, InvertedArray<Item> items) as |old, s| -> {
    s.texts = take! old.words;
    s.list = take! old.items;
  }
  downgrade to (double total, Mark mark, Array<String> words, Array<double> sums, InvertedArray<Item> items, int extra) as |cur, s| -> {
    s.words = take! cur.texts;
    s.items = take! cur.list;
    s.extra = 2;
    drop! cur.ids;
  }
`]),
  // These compile, and no table takes them yet.
  Boxed: change(ledger, ['define actor Ledger', 'define class Box as\n  pub let String name;\n  pub constructor(String name) { self.name = name; }\nend\ndefine durable actor Ledger'],
    ['let bool odd = false;', 'let bool odd = false;\n    let Box box = new Box("a");']),
  Maybe: change(ledger, ['define actor Ledger', 'define durable actor Ledger'], ['let bool odd = false;', 'let bool odd = false;\n    let Option<int> maybe = None;']),
  NotesMore: change(notes, ['new InvertedArray<Item>();\n', 'new InvertedArray<Item>();\n    let int extra = 1;\n']),
};
// Three processes send and run messages on one file. They are killed, or stand still until
// the others have taken their shards and then go on. Every accepted message runs once.
async function share(binary, file, times) {
  const tried = new Set(), accepted = new Set(), running = new Set();
  let started = 0, frozen = 0;
  const start = () => {
    const child = spawn(binary, ['share', `p${started++}`, file], { stdio: ['ignore', 'pipe', 'inherit'] });
    let text = '';
    child.stdout.setEncoding('utf8').on('data', (part) => {
      const lines = (text + part).split('\n');
      text = lines.pop();
      child.works ||= lines.some((line) => line[0] === '!');
      for (const line of lines) (line[0] === '?' ? tried : accepted).add(line.slice(1));
    });
    running.add(child);
  };
  try {
    for (let i = 0; i < 3; ++i) start();
    for (let i = 0; i < times; ++i) {
      for (const before = accepted.size, end = Date.now() + 60000; accepted.size < before + 40 || ![...running].every((child) => child.works); await sleep(5)) {
        assert([...running].every((child) => child.exitCode === null && child.signalCode === null), 'no process fails');
        assert(Date.now() < end, 'messages are accepted');
      }
      await sleep(37 * i % 300);
      const child = [...running][i % 3];
      if (i % 2) {
        child.kill('SIGSTOP');
        await sleep(1500); // three leases
        child.kill('SIGCONT');
        ++frozen;
      } else {
        running.delete(child);
        child.kill('SIGKILL');
        await once(child, 'close'); // with all it has said
        start();
      }
    }
  } finally {
    await Promise.all([...running].map((child) => (child.kill('SIGKILL'), once(child, 'close'))));
  }
  const { stdout } = await run(binary, ['ran', file]), ran = new Set();
  for (const line of stdout.trim().split('\n')) {
    const [key, log] = line.split(' '), last = {};
    for (const text of log.split(',').slice(1, -1)) {
      const [sender, n] = text.split('.');
      assert(!(Number(n) <= last[sender]), `${key}: ${text} ran twice or out of order`);
      last[sender] = Number(n);
      ran.add(`${key} ${text}`);
    }
  }
  for (const one of accepted) assert(ran.has(one), `${one} was accepted and did not run`);
  for (const one of ran) assert(tried.has(one), `${one} ran and was not sent`);
  console.log(`PASS shared shards: ${times - frozen} kills, ${frozen} times frozen, ${accepted.size} messages`);
}
// Kill a program that tells and runs messages, and start it again on its file.
async function killed(what, hosts, check, file, kills, rest = []) {
  const accepted = {}, tried = {};
  const answers = hosts.map(() => 0), gains = hosts.map(() => 0); // each begins at message 0, so a slow one may only repeat
  for (let i = 0; i < kills; ++i) {
    const [command, ...first] = hosts[i % hosts.length];
    const child = spawn(command, [...first, file, ...rest], { stdio: ['ignore', 'pipe', 'inherit'] });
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
      if (into === accepted) {
        ++answers[i % hosts.length];
        if (Number(n) >= (into[key] ?? 0)) ++gains[i % hosts.length];
      }
      into[key] = Math.max(into[key] ?? 0, Number(n) + 1);
    }
  }
  assert(!kills || answers.every((count) => count > 0), `messages accepted by each host: ${answers}`);
  const { stdout } = await run(check[0], [...check.slice(1), file, ...rest]);
  for (const line of stdout.trim().split('\n')) {
    const [key, count] = line.split(' ');
    assert(Number(count) >= (accepted[key] ?? 0) && Number(count) <= (tried[key] ?? 0), `${key}: ${accepted[key]} accepted, ${tried[key]} tried, ${count} ran`);
  }
  console.log(`PASS ${what}: ${kills} kills, ${answers.join(' + ')} messages accepted, ${gains.join(' + ')} of them new, by key ${stdout.trim().split('\n').join(', ')}`);
}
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
  await assert.rejects(program('spawned', change(versions.Durable, ['pub fnc main(): int { return 0; }', 'pub susp fnc main(): int { val one = await spawn Ledger(); return 0; }'])),
    /E_PERSISTENCE_IO: spawn has no storage for the durable actor Ledger/);
  await assert.rejects(program('limited', change(versions.Durable, ['state {', 'mailbox { capacity: 4, overflow: #reject }\n  state {'])),
    /E_MAILBOX: the stored inbox of Ledger has no limit yet/);
  const list = Object.entries(made).map(([name, { path, sha256 }]) => `${name}=${path}:${sha256}`);
  await Promise.all(option('carriers', '1,4').split(',').map(async (carriers) => {
    const directory = join(work, `carriers-${carriers}`);
    mkdirSync(directory);
    const { stdout } = await run(binary, [directory, carriers, ...list], { timeout: 300000 });
    assert.match(stdout, /^PASS saved actor host: \d+ checks$/m);
    assert.match(stdout, /^the task cleaned up$/m);
    process.stdout.write(`carriers=${carriers} ${stdout}`);
  }));
  const kills = Number(option('kills', '20'));
  const hosts = [[binary], ...(option('also') ? [option('also').split(' ')] : [])];
  await killed('saved actor host', hosts.map((host) => [...host, 'crash']), [binary, 'check'], join(work, 'killed.db'), kills);
  // Its arrays go from one version to the other and back meanwhile.
  await killed('arrays in two versions', [[binary, 'crash-arrays']], [binary, 'check-arrays'], join(work, 'arrays.db'), kills, list.filter((one) => one.startsWith('Notes')));
  await share(binary, join(work, 'shared.db'), Number(option('sharing', '10')));
  const cuts = option('power-cuts');
  if (cuts)
    process.stdout.write((await run('sudo', ['-E', 'bash', join(root, 'scripts/test-saved-actor-power-cut.sh'), cuts, ...hosts.map((host) => host.join(' '))], { timeout: 600000 })).stdout);
} finally {
  rmSync(work, { recursive: true, force: true });
}
