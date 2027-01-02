#!/usr/bin/env node
// Moments in the life of an actor that the other suites do not reach: it fails or
// stops while new code waits for it, or is told to stop while it starts. The
// program checks itself against the shared supervisor state machines
// (docs/ACTOR_BOUNDARY_CHECK_V1.md) and says which rules it went through.
//
//   node tests/actor_boundary_v1.mjs --compiler PATH [--emit MODE] [--sanitize 1] [--carriers 1,2,8]
import assert from 'node:assert/strict';
import { existsSync, readFileSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { change, image, option, program, root, Running, sanitize, work } from './general_actor_harness_v1.mjs';

const v1 = readFileSync(join(root, 'tests/fixtures/actor-boundary-v1/guest.atto'), 'utf8');
const v2 = change(v1, [' v1 ', ' v2 ']);
// Loads the new version. What it returns makes the guest take it up.
const load = async (app, images) => {
  const id = await app.load(images.v2), { id: guest } = await app.actor('Guest');
  return () => app.done(`publish ${guest} ${id} 1`, 'ok generation=2');
};
const scenarios = {
  async 'a receive fails while new code waits for it'(app, images) {
    const publish = await load(app, images);
    app.send('one'); await app.line('guest v1 one 1');
    app.send('wait and fail'); await app.line('guest waits');
    await publish();
    app.send('two'); await app.line('guest v2 two 2'); // the restart keeps the state
    await app.finish();
    return ['child live.upgrading.draining.turn panic -', 'slot present.running.upgrading failed budget'];
  },
  async 'one receive fails while another one waits'(app) {
    app.send('wait'); await app.line('guest waits');
    app.send('fail'); app.send('one'); await app.line('guest v1 one 1');
    await app.finish();
    assert(!app.lines.includes('guest wakes'), app.lines.join('\n'));
    return ['child live.serving.suspended mail admit', 'child live.serving.turn panic -'];
  },
  async 'a stop while new code waits for a receive'(app, images) {
    const publish = await load(app, images);
    app.send('wait'); await app.line('guest waits');
    await publish();
    app.send('one'); app.send('stop');
    await app.line('guest ends');
    assert(app.lines.includes('guest wakes') && app.lines.some((line) => /^guest v[12] one 1$/.test(line)), app.lines.join('\n'));
    await app.finish();
    return ['child live.upgrading.draining.suspended stop -'];
  },
  async 'new code gives up waiting for a turn that takes long'(app, images) {
    const publish = await load(app, images);
    app.send('busy'); await app.line('guest is busy');
    await publish();
    await app.until('the wait was not given up', () => app.errors.includes('keeps its old code'));
    app.send('one'); await app.line('guest v1 one 1');
    await app.finish();
    return ['child live.upgrading.draining.turn drain_timeout -'];
  },
  async 'mail fails after a stop, and the rest is still handled'(app) {
    app.send('other'); await app.line('other v1 still here 1'); await app.line('other ends');
    await app.finish();
    return ['child stopping.settling panic -', 'child stopping.starting init_ok -'];
  },
  async 'a stop while it starts'(app) {
    app.send('slow other'); await app.line('other v1 still here 1'); await app.line('other ends');
    await app.finish();
    return ['child starting stop -', 'child stopping.starting init_ok -'];
  },
  async 'a start fails after a stop'(app) {
    app.send('bad other'); await app.line('other starts');
    await app.until('the failure is not reported', () => app.errors.includes('failed to start'));
    app.send('end');
    assert.notEqual(await app.exit, 0);
    assert(!app.lines.some((line) => line.startsWith('other v1') || line === 'other ends'), app.lines.join('\n'));
    return ['child stopping.starting init_fail -'];
  },
  async 'the last cleanup fails while the program ends'(app) {
    app.send('give up');
    assert.notEqual(await app.exit, 0);
    assert(app.lines.includes('bad ends') && app.lines.includes('guest ends'), app.lines.join('\n'));
    return ['child stopping.settling panic -', 'slot present.stopping failed -'];
  },
};
// A busy machine can take longer than the wait in the program. Then the life was another
// one, which the program has checked too, and the scenario runs again.
const attempts = 5;
const launch = { 'new code gives up waiting for a turn that takes long': ['--actor-drain-ms', '50'] };

try {
  const binary = await program('guest', v1), images = { v2: await image('v2', v2) };
  const carriers = option('carriers', '1,2,8').split(','), only = option('only', '');
  const names = Object.keys(scenarios).filter((name) => name.includes(only));
  const cases = carriers.flatMap((each) => names.map((name) => [name, each])), total = cases.length, failures = [];
  let again = 0;
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let each; (each = cases.shift());) {
      const [name, lanes, attempt = 1] = each, seen = join(work, `rules-${names.indexOf(name)}-${lanes}-${attempt}`);
      process.env.ATTO_BOUNDARY_RULES = seen; // the program gets it before anything else runs here
      const app = new Running(binary, lanes, launch[name]);
      try {
        await app.line('ready');
        const wanted = await scenarios[name](app, images);
        const rules = existsSync(seen) ? readFileSync(seen, 'utf8').split('\n') : [];
        const missed = wanted.find((rule) => !rules.includes(rule));
        if (missed && attempt < attempts) { ++again; cases.push([name, lanes, attempt + 1]); continue; }
        assert(!missed, `it did not go through "${missed}" in ${attempts} runs`);
      } catch (error) {
        app.child.kill('SIGKILL');
        failures.push(`${name} on ${lanes} carriers: ${error.message}\n${app.lines.join('\n')}\n${app.errors}`);
      }
    }
  }));
  if (failures.length) throw new Error(`${failures.length} of ${total} runs failed\n\n${failures.join('\n\n')}`);
  console.log(`ATTO_ACTOR_BOUNDARY_SCENARIOS_V1_PASS runs=${total} scenarios=${names.length} carriers=${carriers} again=${again} sanitized=${sanitize}`);
} catch (error) {
  console.error(error.stderr?.toString() || error.stack);
  process.exitCode = 1;
} finally {
  rmSync(work, { recursive: true });
}
process.exit();
