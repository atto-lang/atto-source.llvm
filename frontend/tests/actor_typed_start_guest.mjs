// Runs actors with starting values: compiles each program to Wasm and starts
// and messages its actors the way the contract in src/wasm.rs asks, one Wasm
// instance per actor.
//   ATTOC=./target/debug/attoc node tests/actor_typed_start_guest.mjs
import assert from 'node:assert/strict';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const compiler = process.env.ATTOC || './target/debug/attoc';
const work = mkdtempSync(join(tmpdir(), 'atto-typed-start-'));

function run(module) {
  const out = [], queue = [], actors = [];
  const instance = (values) => {
    let put = [];
    return new WebAssembly.Instance(module, {atto: {
      print_i64: v => out.push(`${v}`), print_bool: v => out.push(v ? 'true' : 'false'), print_newline: () => {},
      actor_init_put: (value, index) => { assert(!(index in put)); put[index] = value; },
      actor_init_get: index => values[index],
      actor_spawn: type => {
        const wasm = instance(put);
        put = [];
        wasm.exports.actor_init(type);
        return actors.push({type, wasm, sequence: 0n}) - 1;
      },
      actor_send: (ref, value) => { queue.push([ref, value]); },
    }});
  };
  let started = 0;
  const start = () => { // grows while actors start others
    for (; started < actors.length; started++) actors[started].wasm.exports.actor_start(actors[started].type);
  };
  assert.equal(instance([]).exports.main(), 0n);
  start();
  for (const [ref, value] of queue) {
    const a = actors[ref];
    a.wasm.exports.actor_receive(a.type, value, a.sequence++);
    start();
  }
  return out.join(' ');
}

const worker = (main, extra = '') => `define actor Worker as
  init { int seed; int step; }
  state { let int count; let bool big; let int mail = 0; }
  on_start(): void {
    const data = self.take_init();
    self.handle_state(critical-write |s| -> { s.count = data.seed - data.step; s.big = data.seed > 100; });
    return;
  }
  receive(ActorMail<int> mail): void {
    self.handle_state(critical-write |s| -> { s.count = s.count + mail.value; s.mail = s.mail + 1; });
    stdio.println(self.handle_state(critical-read |s| -> s.count));
    return;
  }
end
${extra}
fnc mark(int n): int { stdio.println(n); return n; }
pub fnc main(): int { ${main} return 0; }`;

const cases = {
  'each actor has its own values, copied when it is started': [worker(`let int step = 2;
    val a = spawn Worker() with { init { step = step; seed = 40; } };
    step = 9;
    val b = spawn Worker() with { init { seed = 40; step = step; } };
    a.send(0); b.send(0); a.send(1);`), '38 31 39'],
  'values are evaluated once, in the order written': [worker(
    `val a = spawn Worker() with { init { step = mark(3); seed = mark(mark(50) + 1); } }; a.send(0);`), '3 50 51 48'],
  'a value may itself start an actor that has values': [worker(
    `val a = spawn Worker() with { init { step = 1; seed = make(7); } }; a.send(0);`,
    `fnc make(int n): int { val w = spawn Worker() with { init { seed = n; step = 2; } }; w.send(100); return n * 10; }`),
    '105 69'],
  'an actor gives values to those it starts': [worker(`val p = spawn Parent(); p.send(4); p.send(5);`,
    `define actor Parent as
       receive(ActorMail<int> mail): void {
         val w = spawn Worker() with { init { seed = mail.value * 10; step = mail.sequence; } };
         w.send(mail.value);
         return;
       }
     end`), '44 54'],
  'on_start runs without starting values too': [`define actor A as
      state { let int n; }
      on_start(): void { self.handle_state(critical-write |s| -> { s.n = 6; }); return; }
      receive(ActorMail<int> mail): void { stdio.println(self.handle_state(critical-read |s| -> s.n) * mail.value); return; }
    end
    pub fnc main(): int { val a = spawn A(); a.send(7); return 0; }`, '42'],
};

try {
  for (const [i, [name, [source, expected]]] of Object.entries(cases).entries()) {
    const input = join(work, `${i}.atto`), output = join(work, `${i}.wasm`);
    writeFileSync(input, source);
    const built = spawnSync(compiler, [input, '-o', output], {encoding: 'utf8'});
    assert.equal(built.status, 0, `${name}: ${built.stderr}`);
    assert.equal(run(new WebAssembly.Module(readFileSync(output))), expected, name);
    console.log(`PASS ${name}`);
  }
} finally {
  rmSync(work, {recursive: true, force: true});
}
