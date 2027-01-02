#!/usr/bin/env node
// `atto-deploy release` with a real program: a new version of two actor types that
// talk to each other goes to running processes while they work.
//
//   node tests/atto_deploy_release_v1.mjs --deploy PATH --compiler PATH [--emit MODE]
//        [--carriers 1,4] [--only TEXT]
// The compiler must print who sends what (`takes`, `sends`), as `atto-deploy plan` needs it.
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';
import { change, clang, forProgram, option, program, run, Running, work } from './general_actor_harness_v1.mjs';

const client = resolve(option('deploy'));
Object.assign(process.env, { CLANG: clang, ATTO_LLVM: forProgram.compiler, ATTO_CRANELIFT: forProgram.compiler });
const pause = (ms) => new Promise((next) => setTimeout(next, ms));

// Each sale is one payment. 1000 and more keep the bank busy for so many milliseconds.
const v1 = `define enum Order { Pay { amount: int } }
define actor Bank as
  state { let int seen = 0; }
  susp receive(ActorMail<Order> mail): void using state.write {
    self.handle_state(critical-write |s| -> { set s.seen <- s.seen + 1; });
    do match mail.value over
      on Pay { amount } -> {
        if amount >= 1000 do await process.sleep_async(amount); fi
        stdio.println("bank1 pay " + to_string(amount));
      }
    end
  }
end
define actor Till as
  state { let ActorRef<Bank> bank; }
  init(ActorRef<Bank> bank): void using state.write {
    self.handle_state(critical-write |s| -> { set s.bank <- bank; });
  }
  receive(ActorMail<int> mail): void using state.read {
    val bank = self.handle_state(critical-read |s| -> s.bank);
    do match bank.send(Order.Pay { amount: mail.value }) over
      on Ok(_) -> { }
      on Err(why) -> { stdio.println("till1 LOST " + why.message); }
    end
  }
end
pub susp fnc main(): int {
  val bank = await spawn Bank();
  val till = await spawn Till(bank);
  val other_bank = await spawn Bank();
  val other_till = await spawn Till(other_bank);
  stdio.println("ready");
  let int n = 0;
  loop {
    val next = readch stdio.in;
    if next.is_err() do return 3; fi
    val line = next.unwrap();
    if line.is_none() do return 4; fi
    val text = line.unwrap();
    if text eq "end" do break; fi
    if text eq "long" do other_till.send(4000); fi
    if text eq "sell" do
      set n <- n + 1;
      if n >= 900 do set n <- 1; fi
      till.send(n);
    fi
    if text eq "sell there" do other_till.send(1); fi
  }
  return 0;
}
`;
const v2 = change(v1,
  ['enum Order { Pay { amount: int } }', 'enum Order { Refund { amount: int }, Pay { amount: int } }'],
  ['    end\n  }\nend\ndefine actor Till', '      on Refund { amount } -> { stdio.println("bank2 refund " + to_string(amount)); }\n    end\n  }\nend\ndefine actor Till'],
  ['"bank1 ', '"bank2 '], ['"till1 ', '"till2 '],
  ['    do match bank.send(Order.Pay', '    do match bank.send(Order.Refund { amount: mail.value }) over\n      on Ok(_) -> { }\n      on Err(why) -> { stdio.println("till2 LOST " + why.message); }\n    end\n    do match bank.send(Order.Pay']);
// Its bank has a helper of a type that the running program does not have.
const helper = change(v1, ['define actor Bank as', 'define actor Clerk as\n  receive(ActorMail<int> mail): void { stdio.println("clerk " + to_string(mail.value)); }\nend\ndefine actor Bank as'],
  ['        stdio.println("bank1 pay " + to_string(amount));', '        val clerk = spawn Clerk();\n        clerk.send(amount);']);
// Its till fails on every sale.
const broken = change(v2, ['    do match bank.send(Order.Refund', '    if mail.value > 0 do panic! new Error("no change left"); fi\n    do match bank.send(Order.Refund']);
const canary = ['--steps', '10,50,100', '--samples', '20', '--step-timeout', '20'];
const source = (name) => join(work, `${name}.atto`);
const compiler = ['--compiler', forProgram.emit ? 'atto-cranelift' : 'atto-llvm'];

const sockets = mkdtempSync('/tmp/atto-till.');
let binary, carriers;
class Shop extends Running {
  constructor() {
    const socket = join(mkdtempSync(join(sockets, 'p')), 'ctl');
    super(binary, carriers, [], ['--actor-control-socket', socket]);
    Object.assign(this, { socket, sold: 0 });
  }
  sell(where = 'sell') { this.send(where); ++this.sold; }
  count(pattern) { return this.lines.filter((line) => pattern.test(line)).length; }
  // Every sale was paid once, and no message was refused.
  async settled() { await this.until(`not all of ${this.sold} payments arrived`, () => this.count(/ pay /) === this.sold); this.nothingLost(); }
  nothingLost() { assert.deepEqual(this.lines.filter((line) => /LOST/.test(line)).slice(0, 3), []); }
}
const start = async () => { const shop = new Shop(); await shop.line('ready'); return shop; };
const command = (verb, ...args) => run(client, [verb, ...args], { encoding: 'utf8' }).then((ok) => ({ ...ok, code: 0 }), (error) => error);
async function release(code, shops, from, to, ...more) {
  const found = await command('release', '--from', source(from), '--source', source(to), ...compiler, ...shops.flatMap((shop) => ['--socket', shop.socket]), ...more);
  const text = `${found.stdout}${found.stderr}`;
  assert.equal(found.code, code, `${text}\n${shops.map((shop) => shop.errors).join('\n')}`);
  return text;
}
const runs = async (shop, to) => (await command('changed', '--socket', shop.socket, '--source', source(to), ...compiler)).stdout;
const same = 'status\tOK\nunchanged\tBank\nunchanged\tTill\nmain\tunchanged\n';
// Sells all the time at both tills while `task` runs. A canary may choose either.
async function busy(shops, task, every = 2) {
  let over = false;
  const ended = task.finally(() => { over = true; });
  ended.catch(() => {});
  while (!over) { for (const shop of shops) { shop.sell(); shop.sell('sell there'); } await pause(every); }
  return ended;
}

const scenarios = {
  async 'a release and the way back lose nothing under load'() {
    const shops = [await start(), await start()];
    const there = await busy(shops, release(0, shops, 'v1', 'v2'));
    assert.match(there, /step\tBank\n[^]*step\tTill\n[^]*released\tBank\nreleased\tTill\n/);
    for (const shop of shops) {
      shop.sell();
      await shop.settled();
      assert.equal(await runs(shop, 'v2'), same);
      await shop.until('no refund', () => shop.count(/^bank2 refund /) > 0);
    }
    assert.match(await release(0, shops, 'v1', 'v2'), /nothing to do/);
    await busy(shops, release(0, shops, 'v2', 'v1'));
    for (const shop of shops) {
      const refunds = shop.count(/refund/);
      shop.sell();
      await shop.settled();
      assert.equal(await runs(shop, 'v1'), same);
      assert.equal(shop.count(/refund/), refunds);
      assert.match(shop.lines.at(-1), /^bank1 pay/);
      await shop.finish();
    }
  },
  async 'each type goes through a canary under load'() {
    const shops = [await start(), await start()];
    const there = await busy(shops, release(0, shops, 'v1', 'v2', ...canary));
    assert.match(there, /step\tBank\n[^]*outcome\tpromoted\n[^]*step\tTill\n[^]*outcome\tpromoted\n[^]*released\tBank\nreleased\tTill\n/);
    for (const shop of shops) {
      await shop.settled();
      assert.equal(await runs(shop, 'v2'), same);
      await shop.finish();
    }
  },
  async 'a type that fails in its canary ends the release'() {
    const shops = [await start(), await start()];
    const text = await busy(shops, release(4, shops, 'v1', 'broken', ...canary));
    assert.match(text, /the canary of Till did not pass[^]*Till kept the old version[^]*Bank have the new version/);
    for (const shop of shops) {
      assert.match(await runs(shop, 'broken'), /unchanged\tBank\n/);
      assert.match(await runs(shop, 'v1'), /unchanged\tTill\n/);
      // The old till works on with the new bank.
      const paid = shop.count(/ pay /);
      shop.sell();
      await shop.until('the old till does not sell', () => shop.count(/ pay /) > paid);
      shop.nothingLost();
    }
    await busy(shops, release(0, shops, 'v1', 'v2', ...canary));
    for (const shop of shops) {
      assert.equal(await runs(shop, 'v2'), same);
      await shop.finish();
    }
  },
  // One bank handles enough sales for the canary while the other one is busy. Its mail waits for up to
  // four seconds, so the sales come slowly enough to fit in a mailbox.
  async 'a canary is not over while an actor has old work'() {
    const shop = await start(), all = ['--steps', '100', '--samples', '5', '--step-timeout'];
    shop.send('long');
    await pause(300);
    const text = await busy([shop], release(1, [shop], 'v1', 'v2', ...all, '1'));
    assert.match(text, /waiting: [^\n]*1 still finish old work[^]*the canary of Bank did not pass[^]*Bank, Till kept the old version/);
    assert.equal(await runs(shop, 'v1'), same);
    assert.equal(shop.count(/ 4000$/), 0);
    await busy([shop], release(0, [shop], 'v1', 'v2', ...all, '20'));
    assert.equal(shop.count(/^bank1 pay 4000$/), 1);
    assert.equal(await runs(shop, 'v2'), same);
    // More is sent than the mailbox of a waiting bank can hold. No other send may be refused.
    assert.equal(shop.count(/LOST/), shop.count(/LOST FULL: mailbox of actor Bank is full/));
    await shop.finish();
  },
  // Without this the first scenario would prove little.
  async 'the other order loses messages'() {
    const shop = await start();
    const { stdout } = await run(client, ['build', '--source', source('v2'), '--out', work, ...compiler], { encoding: 'utf8' });
    const [image, sha256] = ['image', 'sha256'].map((key) => stdout.match(new RegExp(`^${key}\t(.*)$`, 'm'))[1]);
    for (const args of [['stage', '--image', image, '--sha256', sha256], ['traffic', '--percent', '100']]) {
      const done = await command(args[0], '--cohort', 'Till', '--socket', shop.socket, ...args.slice(1));
      assert.equal(done.code, 0, done.stderr);
    }
    shop.sell();
    await shop.line('till2 LOST CLOSED: actor Bank does not take this version of the message');
    await shop.finish();
  },
  async 'a step that takes too long is taken back'() {
    const shop = await start();
    shop.send('long');
    await pause(300);
    const text = await release(1, [shop], 'v1', 'v2', '--step-timeout', '1');
    assert.match(text, /not over after 1 seconds[^]*Bank, Till kept the old version/);
    await shop.line('bank1 pay 4000');
    assert.equal(await runs(shop, 'v1'), same);
    await release(0, [shop], 'v1', 'v2');
    assert.equal(await runs(shop, 'v2'), same);
    await shop.finish();
  },
  async 'a new type comes with the one that starts it'() {
    const shop = await start();
    await release(0, [shop], 'v1', 'helper');
    shop.sell();
    await shop.line('clerk 1');
    await shop.finish();
  },
};

try {
  writeFileSync(source('v2'), v2); writeFileSync(source('helper'), helper); writeFileSync(source('broken'), broken);
  binary = await program('v1', v1);
  const plan = await command('plan', '--from', source('v1'), '--source', source('v2'), ...compiler);
  assert.match(plan.stdout, /^status\tOK\nstep\tBank\nstep\tTill\nbecause\tBank before Till: /, plan.stderr);
  const failed = [], only = option('only', '');
  let total = 0;
  for (carriers of option('carriers', '1,4').split(',')) {
    for (const [name, scenario] of Object.entries(scenarios).filter(([each]) => each.includes(only))) {
      ++total;
      await scenario().catch((error) => failed.push(`${name} on ${carriers} carriers: ${error.stack}`));
    }
  }
  if (failed.length) throw new Error(failed.join('\n\n'));
  console.log(`ATTO_DEPLOY_RELEASE_PASS runs=${total}`);
} catch (error) {
  console.error(error.message);
  process.exitCode = 1;
} finally {
  rmSync(work, { recursive: true, force: true });
  rmSync(sockets, { recursive: true, force: true });
  setTimeout(() => process.exit(), 500).unref();
}
