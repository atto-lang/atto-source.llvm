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
  let int seen = 0;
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
  val ActorRef<Bank> bank;
  init(ActorRef<Bank> bank): void using state.write {
    self.handle_state(critical-write |s| -> { set s.bank <- bank; });
  }
  receive(ActorMail<int> mail): void using state.read {
    val bank = self.handle_state(critical-read |s| -> s.bank);
    val paid = bank.send(Order.Pay { amount: mail.value });
    if paid.is_err() do stdio.println("till1 LOST"); fi
  }
end
pub susp fnc main(): int {
  val bank = await spawn Bank();
  val till = await spawn Till(bank);
  stdio.println("ready");
  let int n = 0;
  loop {
    val next = readch stdio.in;
    if next.is_err() do return 3; fi
    val line = next.unwrap();
    if line.is_none() do return 4; fi
    val text = line.unwrap();
    if text eq "end" do break; fi
    if text eq "long" do till.send(4000); fi
    if text eq "sell" do
      set n <- n + 1;
      if n >= 900 do set n <- 1; fi
      till.send(n);
    fi
  }
  return 0;
}
`;
const v2 = change(v1,
  ['enum Order { Pay { amount: int } }', 'enum Order { Refund { amount: int }, Pay { amount: int } }'],
  ['    end\n  }\nend\ndefine actor Till', '      on Refund { amount } -> { stdio.println("bank2 refund " + to_string(amount)); }\n    end\n  }\nend\ndefine actor Till'],
  ['"bank1 ', '"bank2 '], ['"till1 ', '"till2 '],
  ['    if paid.is_err()', '    val back = bank.send(Order.Refund { amount: mail.value });\n    if back.is_err() do stdio.println("till2 LOST"); fi\n    if paid.is_err()']);
// Its bank has a helper of a type that the running program does not have.
const helper = change(v1, ['define actor Bank as', 'define actor Clerk as\n  receive(ActorMail<int> mail): void { stdio.println("clerk " + to_string(mail.value)); }\nend\ndefine actor Bank as'],
  ['        stdio.println("bank1 pay " + to_string(amount));', '        val clerk = spawn Clerk();\n        clerk.send(amount);']);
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
  sell() { this.send('sell'); ++this.sold; }
  count(pattern) { return this.lines.filter((line) => pattern.test(line)).length; }
  // Every sale was paid once, and no message was refused.
  async settled() { await this.until(`not all of ${this.sold} payments arrived`, () => this.count(/ pay /) === this.sold); assert.equal(this.count(/LOST/), 0); }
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
// Sells all the time while `task` runs.
async function busy(shops, task) {
  let over = false;
  const ended = task.finally(() => { over = true; });
  ended.catch(() => {});
  while (!over) { for (const shop of shops) shop.sell(); await pause(2); }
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
    await shop.line('till2 LOST');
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
  writeFileSync(source('v2'), v2); writeFileSync(source('helper'), helper);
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
