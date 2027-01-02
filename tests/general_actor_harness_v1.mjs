// Compiles programs with general actors and runs them, for the tests of live upgrades.
//   --compiler PATH [--emit MODE]           the compiler of the program
//   --image-compiler PATH [--image-emit MODE]   another one for the images
//   --cc PATH, --sanitize 1
import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, realpathSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { promisify } from 'node:util';

export const option = (name, value) => {
  const at = process.argv.indexOf(`--${name}`);
  return at < 0 ? value : process.argv[at + 1];
};
export const root = resolve(import.meta.dirname, '..');
export const forProgram = { compiler: resolve(option('compiler')), emit: option('emit') };
export const forImages = option('image-compiler') ? { compiler: resolve(option('image-compiler')), emit: option('image-emit') } : forProgram;
export const clang = option('cc', 'clang');
export const sanitize = option('sanitize', '0');
export const run = promisify(execFile);
export const work = mkdtempSync(join(realpathSync(tmpdir()), 'atto-actor-upgrade-'));

export const change = (text, ...pairs) => {
  for (const [from, to] of pairs) {
    assert(text.includes(from), `the program no longer contains: ${from}`);
    text = text.replaceAll(from, to);
  }
  return text;
};
// The shelf with its arrays in other fields, and with the way back.
export const shelfMoved = (source) => change(source, ['v1', 'v3'], ['s.items', 's.goods'], ['s.names', 's.titles'], ['s.log', 's.history'], [/  state \{[^}]*\}\n/.exec(source)[0], `  state {
    let InvertedArray<Item> goods = new InvertedArray<Item>();
    let Array<String> titles = new Array<String>();
    let int extra = 5;
    let Array<bool> flags = new Array<bool>();
    let Array<String> notes = new Array<String>();
    let Array<int> history = new Array<int>();
  }
  upgrade from (Array<int> log, Array<bool> flags, InvertedArray<Item> items, Array<String> names) as |old, s| -> {
    s.history = take! old.log;
    s.goods = take! old.items;
    s.titles = take! old.names;
  }
  downgrade to (Array<int> log, Array<bool> flags, InvertedArray<Item> items, Array<String> names) as |cur, s| -> {
    s.log = take! cur.history;
    s.items = take! cur.goods;
    s.names = take! cur.titles;
    drop! cur.extra;
    drop! cur.notes;
  }
`]);
// `edit` may change the LLVM IR of a program or image before it is compiled.
async function compile(name, source, { compiler, emit }, edit) {
  const guest = join(work, `${name}.atto`), object = join(work, `${name}.o`);
  writeFileSync(guest, source);
  if (emit) {
    const { stdout } = await run(compiler, [emit, guest], { encoding: 'buffer', maxBuffer: 1 << 26 });
    writeFileSync(object, stdout);
  } else {
    await run(compiler, ['--emit-nominal-llvm-v1', guest, '-o', join(work, `${name}.ll`)]);
    if (edit) writeFileSync(join(work, `${name}.ll`), edit(readFileSync(join(work, `${name}.ll`), 'utf8')));
    await run(clang, ['-Wno-override-module', '-O2', '-fPIC', '-c', join(work, `${name}.ll`), '-o', object]);
  }
  return object;
}
export async function image(name, source, edit) {
  const path = join(work, `${name}.image`);
  await run('bash', [join(root, 'scripts/build-actor-image.sh'), await compile(name, source, forImages, edit), path]);
  return { path, sha256: createHash('sha256').update(readFileSync(path)).digest('hex') };
}
export async function program(name, source, edit) {
  await run('bash', [join(root, 'scripts/build-native-source-cli.sh'), await compile(name, source, forProgram, edit), join(work, name)],
    { env: { ...process.env, ATTO_ACTOR_UPGRADE: '1', ATTO_ACTOR_BOUNDARY: '1', SANITIZE: sanitize, ATTO_RUNTIME_OBJECTS: process.env.ATTO_RUNTIME_OBJECTS ?? join(work, 'runtime') } });
  return join(work, name, 'native-cli');
}

export async function server(name, source) {
  await run('bash', [join(root, 'scripts/build-native-source-http.sh'), await compile(name, source, forProgram), join(work, name)],
    { env: { ...process.env, ATTO_ACTOR_UPGRADE: '1', SANITIZE: sanitize, CLANG: clang, CXX: clang.replace(/clang(?=(-\d+)?$)/, 'clang++') }, maxBuffer: 1 << 26 });
  return join(work, name, 'native-http-server');
}

// The running program: its lines, and the operator's end of the socket.
export class Running {
  constructor(binary, carriers, options = [], control = ['--actor-control-fd', '3']) {
    this.child = spawn(binary, ['--carriers', carriers, ...options, ...control, '--'], { stdio: ['pipe', 'pipe', 'pipe', 'pipe'] });
    this.lines = []; this.answers = []; this.errors = ''; this.waiting = [];
    const split = (stream, into) => {
      let rest = '';
      stream.setEncoding('utf8').on('data', (text) => {
        const parts = (rest + text).split('\n');
        rest = parts.pop();
        into.push(...parts);
        this.wake();
      });
    };
    split(this.child.stdout, this.lines);
    split(this.child.stdio[3], this.answers);
    this.child.stdio[3].on('error', () => {});
    this.child.stdin.on('error', () => {}); // a write to a program that was killed would hide why
    this.child.stderr.setEncoding('utf8').on('data', (text) => { this.errors += text; });
    this.exit = new Promise((done) => this.child.on('close', (code, signal) => { this.closed = true; this.wake(); done(code ?? signal); }));
  }
  wake() { for (const check of this.waiting.splice(0)) check(); }
  async until(what, ready) {
    const limit = Date.now() + 60000;
    for (;;) {
      const value = ready();
      if (value) return value;
      assert(!this.closed && Date.now() < limit, `${what}\nprogram output:\n${this.lines.join('\n')}\n${this.errors}`);
      await new Promise((next) => { this.waiting.push(next); setTimeout(next, 500).unref(); });
    }
  }
  send(line) { this.child.stdin.write(`${line}\n`); }
  line(text) { return this.until(`no line "${text}"`, () => this.lines.includes(text)); }
  async ask(request) {
    this.child.stdio[3].write(`${request}\n`);
    const last = await this.until(`no answer to "${request}"`, () => this.answers.findIndex((line) => /^(ok|error)/.test(line)) + 1);
    return this.answers.splice(0, last);
  }
  async done(request, answer) { assert.deepEqual(await this.ask(request), [answer], request); }
  async actor(type) {
    const line = (await this.ask('actors')).find((each) => each.startsWith('actor ') && each.split(' ')[2] === type);
    if (!line) return undefined;
    const [, id, , ...fields] = line.split(' ');
    return { id, ...Object.fromEntries(fields.map((field) => field.split('=')).map(([key, value]) => [key, Number(value ?? 1)])) };
  }
  async adopted(type, generation) {
    for (const limit = Date.now() + 60000; ;) {
      const actor = await this.actor(type);
      if (actor.adopted === generation) return actor;
      assert(Date.now() < limit, `${type} did not take up generation ${generation}`);
    }
  }
  async leases(id) {
    const line = (await this.ask('images')).find((each) => each.startsWith(`image ${id} `));
    return Number(line.split('leases=')[1]);
  }
  async load({ path, sha256 }) {
    const [answer] = await this.ask(`load ${sha256} ${path}`);
    assert.match(answer, /^ok image=\d+$/);
    return Number(answer.split('=')[1]);
  }
  async finish(code = 0) {
    this.send('end');
    assert.equal(await this.exit, code, this.errors);
  }
}
