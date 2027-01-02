// `set a <- b` where `b` is a named Option, Result or send result: both names
// keep the value, and a later write to one does not change the other.
//   ATTOC=./target/debug/attoc node tests/set_arrow_named_guest.mjs
import assert from 'node:assert/strict';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const source = `define actor Worker as receive(ActorMail<int> mail): void { return; } end
fnc opt(Option<int> o): int { match o over on Some(n) -> { return n; } on None -> { return 0; } end }
fnc res(Result<int,string> r): int { match r over on Ok(n) -> { return n; } on Err(e) -> { stdio.println(e); return 0; } end }
fnc both(Option<Result<int,string>> o): int { match o over on Some(r) -> { return res(r); } on None -> { return 9; } end }
fnc sent(Result<Ack, SendError> r): int { match r over on Ok(a) -> { return a.sequence; } on Err(e) -> { return 0 - e.code; } end }
fnc half(int n): Result<int,string> { if n < 8 then return Err("small"); fi return Ok(4); }
pub fnc main(): int {
  let mut Option<int> a = None; let mut Option<int> b = Some(5);
  set a <- b; stdio.println(opt(a)); stdio.println(opt(b));
  set b <- None; stdio.println(opt(a)); stdio.println(opt(b));
  let mut r = half(8); val s = half(7);
  stdio.println(res(r)); set r <- s; stdio.println(res(r)); stdio.println(res(s));
  let mut Option<Result<int,string>> c = None; val Option<Result<int,string>> d = Some(half(8));
  set c <- opt(a) > 0 ? d : c; stdio.println(both(c)); stdio.println(both(d));
  val w = spawn Worker(); let mut x = w.send(1); val y = w.send(2);
  stdio.println(sent(x)); set x <- y; stdio.println(sent(x)); stdio.println(sent(y));
  return 0;
}`;

const work = mkdtempSync(join(tmpdir(), 'atto-set-arrow-'));
try {
  const input = join(work, 'a.atto'), output = join(work, 'a.wasm'), out = [], answers = [7n, -3n];
  writeFileSync(input, source);
  const built = spawnSync(process.env.ATTOC || './target/debug/attoc', [input, '-o', output], {encoding: 'utf8'});
  assert.equal(built.status, 0, built.stderr);
  const wasm = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(output)), {atto: {
    print_i64: v => out.push(`${v}`), print_newline: () => {},
    print_str: (at, size) => out.push(Buffer.from(wasm.exports.memory.buffer, at, size).toString()),
    actor_spawn: () => 1, actor_send_result: () => answers.shift(),
  }});
  assert.equal(wasm.exports.main(), 0n);
  assert.equal(out.join(' '), '5 5 5 0 4 small 0 small 0 4 4 7 -3 -3');
  console.log('PASS set a <- b with named Options, Results and send results');
} finally {
  rmSync(work, {recursive: true, force: true});
}
