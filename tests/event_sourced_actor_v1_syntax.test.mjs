// syntax.json holds small actors and whether atto-source.java accepts each of them.
// This compiler must accept the same ones, so that an actor can move between them.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_actor_v1_syntax.test.mjs
import test from 'node:test';
import assert from 'node:assert/strict';
import {execFile} from 'node:child_process';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {promisify} from 'node:util';

const run = promisify(execFile);
const root = new URL('..', import.meta.url).pathname;
const suffix = process.env.ATTO_ACTOR_OUTPUT ?? '.ll';
const compiler = process.env.ATTO_LLVM ?? join(root, 'nominal-compiler/target/debug/atto-llvm');
// Some compilers start a message with their name.
const message = e => e.stderr.replace(/^\w+: (?=\w)/, m => /^E_/.test(m) ? m : '');
const programs = JSON.parse(readFileSync(join(root, 'tests/fixtures/event-sourced-actor-v1/syntax.json'), 'utf8'));
// The shared lexer has no hex integers and no line breaks inside strings.
const REFUSED_ONLY_HERE = ['i_hex', 't_multi'];

const counter = `define enum Ev { Added { amount: int } }
define durable actor Counter implements EventSourced<int, int, Ev>, Publishes<int, Ev, string> as
  state { let int total = 0; }
  pure decide(int total, int change): Result<Array<Ev>, string> { return Ok([Ev.Added({ amount: change })]); }
  pure apply_event(int total, Ev event): int { return match event over on Ev.Added { amount } -> total + amount; end; }
  pure effects(int after, Ev event): Array<string> { if (after > 9) { return ["big", "total"]; } return []; }
end`, head = 'use namespace demo.count;\n';
for (const [name, source, error] of [
  ['accepted', head + counter],
  ['no namespace', counter, "start the file with its namespace, such as 'use namespace demo.bank;'"],
  ['a folder namespace', 'use folder namespace;\n' + counter, 'start the file with its namespace'],
  ['a reserved namespace', 'use namespace atto.count;\n' + counter, 'the namespace atto is reserved'],
  ['a long namespace', `use namespace ${Array(4).fill('a'.repeat(40)).join('.')};\n` + counter, 'at most 128 bytes'],
  ['effects without Publishes', head + counter.replace(', Publishes<int, Ev, string>', ''), "effects needs 'Publishes<int, Ev, Effect>'"],
  ['Publishes without effects', head + counter.replace(/  pure effects.*\n/, ''), 'must define effects'],
  ['another state', head + counter.replace('Publishes<int', 'Publishes<string'), 'expected int, as in EventSourced'],
  ['another event', head + counter.replace('Publishes<int, Ev', 'Publishes<int, int'), 'expected Ev, as in EventSourced'],
  ['another effect', head + counter.replace('return [];', 'return [1];'), 'expected string, found int'],
  ['one effect', head + counter.replace('return [];', 'return "one";'), "expected '['"],
  ['effects twice', head + counter.replace(/(  pure effects.*\n)/, '$1$1'), 'defined twice'],
  ['a path without a list', head + counter.replace('return [];', ''), 'every path must return'],
]) test(`namespaces and effects: ${name}`, async () => {
  const dir = mkdtempSync(join(tmpdir(), 'atto-event-sourced-effects-')), atto = join(dir, 'a.atto');
  writeFileSync(atto, source);
  const found = await run(compiler, ['--event-sourced-actor-v1', atto, '-o', join(dir, `a${suffix}`)]).then(() => undefined, message);
  rmSync(dir, {recursive: true});
  if (error) assert(found?.startsWith('E_EVENT_SOURCED_ACTOR: ') && found.includes(error), found);
  else assert.equal(found, undefined);
});

test('accepts the same programs as Java, and the output is valid', async () => {
  assert(programs.length >= 200);
  const dir = mkdtempSync(join(tmpdir(), 'atto-event-sourced-syntax-'));
  const wrong = [], queue = [...programs];
  const worker = async () => {
    for (let program; (program = queue.pop());) {
      const [atto, ir] = [join(dir, `${program.name}.atto`), join(dir, `${program.name}${suffix}`)];
      // Most of these programs are older than the rule that the file names its namespace.
      writeFileSync(atto, program.source.startsWith('use ') ? program.source : 'use namespace demo;\n' + program.source);
      const error = await run(compiler, ['--event-sourced-actor-v1', atto, '-o', ir]).then(() => null, message);
      if ((error === null) !== (program.java && !REFUSED_ONLY_HERE.includes(program.name))) wrong.push(`${program.name}: ${error ?? 'accepted'}`);
      if (error !== null && !/^(E_EVENT_SOURCED_ACTOR: |E_CONST_OVERFLOW: |\d+:\d+: E_)/.test(error)) wrong.push(`${program.name}: bad error ${error}`);
      if (error === null && suffix === '.ll') await run(process.env.CC ?? 'clang', ['-Wno-override-module', '-c', ir, '-o', `${ir}.o`]).catch(e => wrong.push(`${program.name}: ${e.stderr}`));
    }
  };
  await Promise.all([worker(), worker(), worker(), worker()]);
  rmSync(dir, {recursive: true, force: true});
  assert.deepEqual(wrong, []);
});
