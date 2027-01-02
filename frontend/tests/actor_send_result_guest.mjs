// Runs programs that use what `send` returns: compiles each one to Wasm and
// answers its sends the way the contract in src/wasm.rs asks.
//   ATTOC=./target/debug/attoc node tests/actor_send_result_guest.mjs
import assert from 'node:assert/strict';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const compiler = process.env.ATTOC || './target/debug/attoc';
const work = mkdtempSync(join(tmpdir(), 'atto-send-result-'));

// The host answers the sends with `answers`, in order.
function run(module, answers) {
  const out = [], sent = [];
  let wasm;
  wasm = new WebAssembly.Instance(module, {atto: {
    print_i64: v => out.push(`${v}`), print_bool: v => out.push(v ? 'true' : 'false'), print_newline: () => {},
    print_str: (at, size) => out.push(Buffer.from(wasm.exports.memory.buffer, at, size).toString()),
    actor_spawn: () => 5,
    actor_send: (ref, value) => { sent.push(`ignored ${ref}:${value}`); },
    actor_send_result: (ref, value) => { sent.push(`${ref}:${value}`); return answers.shift(); },
  }});
  const result = wasm.exports.main();
  assert.equal(answers.length, 0);
  return [...out, `=${result}`, ...sent].join(' ');
}

const worker = (main, type = 'int') => `define actor Worker as
  receive(ActorMail<${type}> mail): void { return; }
end
fnc show(Result<Ack, SendError> result): int {
  match result over
    on Ok(ack) -> { return place(ack); }
    on Err(err) -> { stdio.println(err.message); return code(err); }
  end
}
fnc place(Ack ack): int { return ack.sequence; }
fnc code(SendError err): int { return err.code; }
fnc same(SendError err): SendError { stdio.println("once"); return err; }
pub fnc main(): int { val w = spawn Worker(); ${main} }`;

const cases = {
  'an accepted message has its sequence number': [worker('return show(w.send(7));'), [41n], '=41 5:7'],
  'the largest sequence number': [worker('return show(w.send(7));'), [2n ** 63n - 1n], '=9223372036854775807 5:7'],
  'FULL': [worker('return show(w.send(7));'), [-1n], 'FULL: the mailbox is full =1 5:7'],
  'CLOSED': [worker('return show(w.send(7));'), [-2n], 'CLOSED: the actor is stopping =2 5:7'],
  'TERMINATED': [worker('return show(w.send(7));'), [-3n], 'TERMINATED: the actor has ended =3 5:7'],
  'is_ok and is_err': [worker('stdio.println(w.send(1).is_ok()); stdio.println(w.send(2).is_ok()); stdio.println(w.send(3).is_err()); stdio.println(w.send(4).is_err()); return 0;'),
    [0n, -1n, 0n, -3n], 'true false false true =0 5:1 5:2 5:3 5:4'],
  'only a send whose answer is ignored uses actor_send': [worker('w.send(1); val r = w.send(2); w.send(3); return show(r);'), [9n],
    '=9 ignored 5:1 5:2 ignored 5:3'],
  'a bool message': [worker('return w.send(true).is_ok() ? 1 : 0;', 'bool'), [0n], '=1 5:1'],
  'a kept answer may be replaced': [worker('let mut r = w.send(1); set r <- w.send(2); return show(r) + show(r);'), [-1n, 3n], '=6 5:1 5:2'],
  'the error is evaluated once': [worker('match w.send(1) over on Ok(_) -> { return 0; } on Err(e) -> { stdio.println(same(e).message); return 1; } end'), [-3n],
    'once TERMINATED: the actor has ended =1 5:1'],
  'a guard reads the ack': [worker('match w.send(1) over on Ok(a) when a.sequence > 5 -> { return 1; } on Ok(a) -> { return 2; } on _ -> { return 3; } end'), [5n], '=2 5:1'],
};

try {
  for (const [i, [name, [source, answers, expected]]] of Object.entries(cases).entries()) {
    const input = join(work, `${i}.atto`), output = join(work, `${i}.wasm`);
    writeFileSync(input, source);
    const built = spawnSync(compiler, [input, '-o', output], {encoding: 'utf8'});
    assert.equal(built.status, 0, `${name}: ${built.stderr}`);
    assert.equal(run(new WebAssembly.Module(readFileSync(output)), answers), expected, name);
    console.log(`PASS ${name}`);
  }
} finally {
  rmSync(work, {recursive: true, force: true});
}
