// Runs actors whose state is reached through handle_state: compiles each
// program to Wasm and delivers its mail the way a host does, one Wasm instance
// per actor.  ATTOC=./target/debug/attoc node tests/actor_handle_state_guest.mjs
import assert from 'node:assert/strict';
import {mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const compiler = process.env.ATTOC || './target/debug/attoc';
const work = mkdtempSync(join(tmpdir(), 'atto-handle-state-'));

function run(module) {
  const out = [], queue = [], actors = [];
  const instance = () => new WebAssembly.Instance(module, {atto: {
    print_i64: v => out.push(`${v}`), print_bool: v => out.push(v ? 'true' : 'false'), print_newline: () => {},
    actor_spawn: type => {
      const wasm = instance();
      wasm.exports.actor_init(type);
      return actors.push({type, wasm, sequence: 0n}) - 1;
    },
    actor_send: (ref, value) => { queue.push([ref, value]); },
  }});
  assert.equal(instance().exports.main(), 0n);
  for (const [ref, value] of queue) { // grows while actors send
    const a = actors[ref];
    a.wasm.exports.actor_receive(a.type, value, a.sequence++);
  }
  return out.join(' ');
}

const counter = (members, receive) => `define actor Counter as
  state { let int total = 0; let bool odd = false; }
  ${members}
  receive(ActorMail<int> mail): void { ${receive} return; }
end
pub fnc main(): int {
  val a = spawn Counter(); val b = spawn Counter();
  a.send(5); b.send(7); a.send(1);
  return 0;
}`;

const cases = {
  'state lasts between messages and is separate for each actor': [counter('',
    `self.handle_state(critical-write |s| -> { s.total = s.total + mail.value; });
     stdio.println(self.handle_state(critical-read |s| -> s.total));`), '5 7 6'],
  'a write guard returns a value': [counter('',
    `val before = self.handle_state(critical-read |s| -> s.total);
     val after = handle_state(critical-write |s| -> { s.total += mail.value; ^ s.total * 10; });
     stdio.println(before); stdio.println(after);`), '0 50 0 70 5 60'],
  'guards in methods, and operands run left to right': [counter(
    `fnc add(int n): int { return self.handle_state(critical-write |s| -> { set s.total <- s.total + n; return s.total; }); }
     fnc get(): int { return self.handle_state(critical-read |s| -> s.total); }`,
    'stdio.println(self.get() * 100 + self.add(mail.value) * 10 + self.get());'), '55 77 566'],
  'locals, branches and loops inside a guard': [counter('',
    `self.handle_state(critical-write |s| -> {
       let int left = mail.value;
       while left > 0 do s.total = s.total + 1; s.odd = !s.odd; set left <- left - 1; if s.total > 6 then break; fi done
     });
     stdio.println(self.handle_state(critical-read |s| -> s.total));
     stdio.println(self.handle_state(critical-read |s| -> s.odd));`), '5 true 7 true 6 false'],
};

// Actors that start and message others of the same file. The host delivers mail
// in the order it was sent, so a child prints after all of the parent's turns
// that were already waiting.
const family = (members, receive, main) => `define actor Child as
  state { let int seen = 0; }
  receive(ActorMail<int> mail): void {
    val seen = self.handle_state(critical-write |s| -> { s.seen = s.seen + 1; return s.seen; });
    stdio.println(mail.value * 10 + seen); return;
  }
end
define actor Parent as
  ${members}
  receive(ActorMail<int> mail): void { ${receive} return; }
end
pub fnc main(): int { ${main} return 0; }`;
Object.assign(cases, {
  'an actor starts another one and sends to it': [family('',
    'val child = spawn Child(); child.send(mail.value); child.send(mail.value + 1);',
    'val p = spawn Parent(); p.send(1); p.send(5);'), '11 22 51 62'],
  'a reference goes through a method, a typed local and a branch': [family(
    `fnc tell(ActorRef<Child> to, int n): int { to.send(n); return n + 1; }`,
    `const ActorRef<Child> a = spawn Child(); val b = spawn Child();
     val n = self.tell(a, mail.value); if n > 3 then b.send(n); else a.send(n); fi`,
    'val p = spawn Parent(); p.send(1); p.send(7);'), '11 22 71 81'],
  'an actor starts more of its own kind': [family('',
    'stdio.println(mail.value); if mail.value > 0 then val next = spawn Parent(); next.send(mail.value - 1); fi',
    'val p = spawn Parent(); p.send(3);'), '3 2 1 0'],
});

let count = 0;
try {
  for (const [name, [source, want]] of Object.entries(cases)) {
    const input = join(work, `${++count}.atto`), output = join(work, `${count}.wasm`);
    writeFileSync(input, source);
    const r = spawnSync(compiler, [input, '-o', output], {encoding: 'utf8', timeout: 20000});
    assert.equal(r.status, 0, `${name}: ${r.stderr}${r.error ?? ''}`);
    assert.equal(run(new WebAssembly.Module(readFileSync(output))), want, name);
  }
  console.log(`PASS ${Object.keys(cases).length} actor programs`);
} finally {
  rmSync(work, {recursive: true});
}
