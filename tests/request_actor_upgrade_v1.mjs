#!/usr/bin/env node
// An actor that is upgraded starts the request actors of its new code, and that
// code can be unloaded once they have ended.
//
//   node tests/request_actor_upgrade_v1.mjs --compiler PATH [--emit MODE] [--sanitize 1]
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { change, image, program, root, Running, sanitize } from './general_actor_harness_v1.mjs';

const plain = readFileSync(join(root, 'tests/fixtures/request-actor-upgrade-v1/plain.atto'), 'utf8');
// The same with an argument at the start, which the runtime has another table for.
const started = change(plain,
  ['  receive(ActorMail<Ask> mail): void {', '  state { let int base = 0; }\n  init(int base): void using state.write { self.handle_state(critical-write |s| -> { s.base = base; }); return; }\n  receive(ActorMail<Ask> mail): void using state.read { val base = self.handle_state(critical-read |s| -> s.base);'],
  ['mail.value.n + 1', 'mail.value.n + base'], ['spawn Helper()', 'spawn Helper(1)']);
const kinds = { plain: [plain, ['mail.value.n + 1', 'mail.value.n + 2']], started: [started, ['spawn Helper(1)', 'spawn Helper(2)']] };
let passed = 0;
for (const [kind, [source, edit]] of Object.entries(kinds)) {
  // Another request actor before it, so that its place in the table differs.
  const next = change(source, edit, ['define actor Helper', 'define actor Another receives Ask sends int as\n  receive(ActorMail<Ask> mail): void { mail.respond_with(0).unwrap(); }\nend\ndefine actor Helper']);
  const [binary, newer] = [await program(kind, source), await image(`${kind}-next`, next)];
  for (const carriers of ['1', '4']) {
    const app = new Running(binary, carriers);
    await app.line('ready');
    app.send('ask'); await app.line('41 after 1');
    const id = await app.load(newer), { id: client } = await app.actor('Client');
    await app.done(`publish ${client} ${id} 1`, 'ok generation=2');
    await app.adopted('Client', 2);
    app.send('ask'); await app.line('42 after 2');
    app.send('ask'); await app.line('42 after 3');
    await app.done(`rollback ${client} 2`, 'ok generation=3');
    await app.adopted('Client', 3);
    app.send('ask'); await app.line('41 after 4');
    const limit = Date.now() + 10_000;
    for (;;) {
      const [answer] = await app.ask(`unload ${id}`);
      if (answer === 'ok') break;
      assert(answer === 'error 4 BUSY' && Date.now() < limit, answer);
    }
    app.send('ask'); await app.line('41 after 5');
    await app.finish();
    ++passed;
  }
}
console.log(`REQUEST_ACTOR_UPGRADE_V1_PASS runs=${passed} sanitize=${sanitize}`);
