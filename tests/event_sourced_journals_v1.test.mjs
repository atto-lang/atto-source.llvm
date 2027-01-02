// Transfers between event-sourced actors that live in different journals.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_journals_v1.test.mjs
// ES_HOST=c does them through the C interface. With ES_NODES=1 too, it opens the files as if
// they were groups of computers.
import {after, describe, test} from 'node:test';
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {account, clean, deposit, done, fresh, item, list, open, sql, start, withdraw} from './event_sourced_calls_v1_driver.mjs';

const three = () => [1, 2, 3].map(() => fresh('.db'));
const u64 = n => { const out = Buffer.alloc(8); out.writeBigUInt64BE(BigInt(n)); return out; };
const digest = (name, ...parts) => createHash('sha256').update(Buffer.concat([Buffer.from(name + '\0'), ...parts.flatMap(part => [u64(part.length), Buffer.from(part)])])).digest();
const place = (key, of = 3) => Number(digest('atto-journal-place-v1', 'demo.bank', 'BankAccount.account', key).readBigUInt64BE(0) % BigInt(of));
/// The first names that live in this journal.
const names = (journal, count) => Array.from({length: 1000}, (_, i) => `k${i}`).filter(key => place(key) === journal).slice(0, count);
const [[a, a2], [b, b2], [c]] = [names(0, 2), names(1, 2), names(2, 1)];
const poor = list('refused', '', 0, 'insufficient funds');
const pause = () => new Promise(done => setTimeout(done, Math.random() * 20));
/// As the runtime of an Atto program does it, when another program has an actor.
async function patient(send) {
  for (let i = 0; ; ++i) {
    const answer = await send();
    if (!answer || i === 500 || !/^11:unavailable(4:HELD|11:STALE_EPOCH|15:STREAM_RESERVED)$/.test(answer)) return answer;
    await pause();
  }
}

/// The balance of each account, added up from the events alone.
function balances(files) {
  const out = {};
  for (const file of files)
    for (const {stream, kind, payload} of sql(file, 'SELECT stream, kind, payload FROM events ORDER BY stream, sequence')) {
      const key = /k\d+$/.exec(Buffer.from(stream).toString('latin1'))[0];
      const amount = kind === 2 || kind === 3 ? Number(Buffer.from(payload).readBigInt64BE(0)) : 0;
      out[key] = (out[key] ?? 0) + (kind === 2 ? amount : -amount);
      assert(out[key] >= 0, 'an account was below zero');
      assert.equal(files.length === 1 ? 0 : place(key, files.length), files.indexOf(file), 'it lives in its own journal');
    }
  return out;
}
const waiting = files => files.flatMap(file => sql(file, 'SELECT * FROM prepared'));

/// A bank with 100 in each of these accounts.
async function opened(files, ...keys) {
  const bank = await start(files.join());
  for (const key of keys) {
    assert.equal(await bank.submit('open', account(key, ...open(key))), done);
    assert.equal(await bank.submit('first', account(key, ...deposit(100))), done);
  }
  return bank;
}

describe('transactions between journals', {concurrency: 4, timeout: 300_000}, () => {
  after(clean);

  test('a transfer is done once, or not at all', async () => {
    const files = three(), bank = await opened(files, a, b, c);
    const transfer = [account(a, ...withdraw(70)), account(b, ...deposit(30)), account(c, ...deposit(40))];
    assert.equal(await bank.commit('t1', ...transfer), done);
    assert.equal(await bank.commit('t1', ...transfer.toReversed()), done);
    assert.deepEqual(balances(files), {[a]: 30, [b]: 130, [c]: 140});
    // The first actor that is asked is not always the home.
    const refused = [list('refused', '', 0, 'insufficient funds', 2, 'the amount must be positive'), list('refused', '', 0, 'the amount must be positive', 2, 'insufficient funds')];
    const wrong = [account(c, ...withdraw(141)), account(a, ...deposit(1)), account(b, ...deposit(0))];
    for (let i = 0; i < 2; ++i) assert.equal(await bank.commit('t2', ...wrong), refused[0]);
    assert.equal(await bank.commit('t2', ...wrong.toReversed()), refused[1]);
    // That answer is for good, also when the money is there later.
    assert.equal(await bank.submit('more', account(c, ...deposit(1))), done);
    assert.equal(await bank.commit('t2', ...wrong), refused[0]);
    assert.deepEqual(balances(files), {[a]: 30, [b]: 130, [c]: 141});
    assert.deepEqual(waiting(files), []);
    assert.equal(await bank.close(), 0);
    // A new program knows all of it.
    const next = await start(files.join());
    assert.equal(await next.commit('t1', ...transfer), done);
    assert.equal(await next.commit('t2', ...wrong), refused[0]);
    assert.equal(await next.submit('all', account(b, ...withdraw(130))), done);
    assert.equal(await next.submit('one', account(b, ...withdraw(1))), poor);
    assert.equal(await next.close(), 0);
  });

  test('an operation ID is for one request, in every actor', async () => {
    const files = three(), bank = await opened(files, a, b, c);
    const pay = (from, to, amount) => [account(from, ...withdraw(amount)), account(to, ...deposit(amount))];
    const conflict = list('conflict', '');
    assert.equal(await bank.commit('t', ...pay(a, b, 1)), done);
    for (const other of [pay(a, b, 2), pay(b, a, 1), pay(a, c, 1), pay(b, c, 1)]) for (let i = 0; i < 3; ++i) assert.equal(await bank.commit('t', ...other), conflict);
    for (const one of [a, b]) assert.equal(await bank.submit('t', account(one, ...deposit(1))), conflict);
    // Only the second one knows the ID.
    for (const [home, other] of [[a, b], [a, c], [b, c]]) {
      assert.equal(await bank.submit(`s-${home}`, account(other, ...deposit(1))), done);
      for (let i = 0; i < 3; ++i) assert.equal(await bank.commit(`s-${home}`, ...pay(home, other, 1)), conflict);
    }
    // A refusal counts too.
    assert.equal(await bank.commit('r', ...pay(a, b, 1000)), poor);
    for (const one of [a, b]) assert.equal(await bank.submit('r', account(one, ...deposit(1))), conflict);
    assert.deepEqual(balances(files), {[a]: 99, [b]: 102, [c]: 102});
    assert.equal(await bank.commit('same', account(a, ...deposit(1)), account(b, ...deposit(1)), account(a, ...deposit(1))), list('fault', 'command 2: SAME_ACTOR_TWICE'));
    assert.equal(await bank.commit('x'.repeat(129), ...pay(a, b, 1)), list('fault', 'command 0: INVALID_COMMAND: INVALID_NAME'));
    assert.equal(await bank.commit('after', ...pay(a, b, 1)), done);
    assert.equal(await bank.close(), 0);
  });

  test('stopped at every step, and then another actor comes first', async () => {
    const steps = ['before-prepare', 'after-prepare', 'before-decision', 'after-decision', 'after-follow'];
    await Promise.all(steps.flatMap(step => ['repeat', 'home', 'other', 'nobody'].map(async first => {
      for (const amount of [60, 101]) {
        if (amount === 101 && !step.endsWith('decision')) continue; // A refusal has no other steps.
        const files = three(), bank = await opened(files, a, b, c);
        const transfer = [account(b, ...deposit(amount - 1)), account(c, ...deposit(1)), account(a, ...withdraw(amount))];
        bank.stop(step);
        assert.equal(await bank.commit('t', ...transfer), undefined);
        assert.equal(await bank.close(), 9);
        const where = `${step}, ${first}, ${amount}`, decided = step === 'after-decision' || step === 'after-follow';
        const promises = amount === 60 && !['before-prepare', 'after-follow'].includes(step) ? 2 : 0;
        assert.equal(waiting(files).length, promises, where);
        // What the promise says, computed here. The trigger keeps old programs out.
        for (const one of waiting(files)) {
          const parts = [one.stream, one.operation, one.request, u64(one.expected), one.home, one.change];
          assert.deepEqual(Buffer.from(one.digest), digest('atto-journal-promise-v1', ...parts));
          assert.equal(Buffer.from(one.home).readUInt32BE(0), 0);
        }
        const next = await start(files.join()), moved = amount === 60 && decided;
        if (first === 'home') assert.equal(await next.submit('now', account(a, ...withdraw(41))), moved ? poor : done, where);
        if (first === 'other') {
          assert.equal(await next.submit('now', account(b, ...withdraw(101))), moved ? done : poor, where);
          assert.equal(waiting(files).length, promises ? 1 : 0, where);
        }
        const empty = first === 'home' && !decided; // The home paid something else in between.
        const answer = amount === 101 ? list('refused', '', 2, 'insufficient funds') : empty ? list('refused', '', 2, 'insufficient funds') : done;
        if (first !== 'nobody') {
          for (let i = 0; i < 2; ++i) assert.equal(await next.commit('t', ...transfer), answer, where);
          for (const key of [a, b, c]) assert.equal(await next.submit('t', account(key, ...deposit(50))), list('conflict', ''), where);
        }
        else for (const key of [a, b, c]) assert.equal(await next.submit('look', account(key, ...withdraw(1000))), poor, where);
        const all = balances(files), sum = all[a] + all[b] + all[c];
        const spent = first === 'home' && !moved ? 41 : first === 'other' && moved ? 101 : 0;
        assert.equal(sum, 300 - spent, where);
        const yes = first === 'nobody' ? moved : answer === done;
        assert.equal(all[c], yes ? 101 : 100, where);
        if (first !== 'home') assert.equal(all[a], yes ? 40 : 100, where);
        assert.deepEqual(waiting(files), [], where);
        assert.equal(await next.close(), 0);
      }
    })));
  });

  test('a transfer that a program left open ends, although nobody asks for its actors', async () => {
    await Promise.all(['after-prepare', 'before-decision', 'after-decision'].flatMap(step => [false, true].map(async busy => {
      const files = three(), where = `${step}, ${busy}`, moved = step === 'after-decision';
      const transfer = amount => [account(a, ...withdraw(amount + 1)), account(b, ...deposit(amount)), account(c, ...deposit(1))];
      const left = async (operation, amount) => {
        const bank = await start(files.join());
        bank.stop(step);
        assert.equal(await bank.commit(operation, ...transfer(amount)), undefined);
        assert.equal(await bank.close(), 9);
        assert.equal(waiting(files).length, 2, where);
      };
      await (await opened(files, a, b, c)).close();
      await left('t', 60);
      const next = await start(files.join());
      if (busy) assert.equal(await next.submit('now', account(a, ...withdraw(1000))), poor, where); // It has the home open.
      // The first look could have found a transfer that is still going on.
      assert.equal(await next.finish(), 0, where);
      assert.equal(waiting(files).length, 2, where);
      assert.equal(await next.finish(), 2, where);
      assert.deepEqual(waiting(files), [], where);
      assert.deepEqual(balances(files), moved ? {[a]: 39, [b]: 160, [c]: 101} : {[a]: 100, [b]: 100, [c]: 100}, where);
      assert.equal(await next.finish(), 0, where);
      // The same actors wait for something else now, so their time begins again.
      await left('u', 1);
      assert.equal(await next.finish(), 0, where);
      for (const key of [b, c]) assert.equal(await patient(() => next.submit('ask', account(key, ...withdraw(1000)))), poor, where);
      await left('v', 1);
      assert.equal(await next.finish(), 0, where);
      assert.equal(await next.finish(), 2, where);
      // And a repeat gets the answer that holds.
      for (const [operation, amount] of [['t', 60], ['u', 1], ['v', 1]])
        assert.equal(await patient(() => next.commit(operation, ...transfer(amount))), done, where);
      assert.deepEqual(balances(files), {[a]: 35, [b]: 162, [c]: 103}, where);
      assert.equal(await next.close(), 0);
    })));
  });

  test('groups with different tenants are refused', {skip: !process.env.ES_NODES}, async () => {
    const host = await start([fresh('.db'), fresh('.other-tenant')].join());
    assert.notEqual(await host.close(), 0);
  });

  test('the home of an open transfer can be in use at that moment', async () => {
    const files = three(), bank = await opened(files, a, b, c);
    const transfer = [account(a, ...withdraw(60)), account(b, ...deposit(30)), account(c, ...deposit(30))];
    bank.stop('after-prepare');
    assert.equal(await bank.commit('t', ...transfer), undefined);
    await bank.close();
    const next = await start(files.join());
    const owners = () => sql(files[0], 'SELECT id, epoch FROM streams').find(({id}) => Buffer.from(id).toString('latin1').endsWith(a)).epoch;
    assert.equal(await next.submit('one', account(a, ...withdraw(1))), done);
    const before = owners();
    // One actor is opened, and the other one is found. Both need an answer from the home.
    assert.equal(await next.submit('one', account(b, ...deposit(1))), done);
    assert.equal(await next.submit('two', account(a, ...withdraw(1))), done);
    assert.deepEqual([await next.finish(), await next.finish()], [0, 1]);
    assert.equal(await next.submit('three', account(a, ...withdraw(1))), done);
    // The C interface does not take the actor away from its user.
    if (process.env.ES_HOST === 'c') assert.equal(owners(), before);
    assert.deepEqual(waiting(files), []);
    assert.equal(await next.commit('t', ...transfer), done);
    assert.deepEqual(balances(files), {[a]: 37, [b]: 131, [c]: 130});
    assert.equal(await next.close(), 0);
  });

  test('the home of one open transfer waits for another one', async () => {
    await Promise.all([[a, b, c], [c, b, a], [b, c, a], [c, a, b]].map(async order => {
      const files = three();
      await (await opened(files, a, b, c)).close();
      // B decides the first one. Then it promises something to A, which decides the second one.
      const transfers = {t1: [account(b, ...withdraw(10)), account(c, ...deposit(10))], t2: [account(a, ...withdraw(5)), account(b, ...deposit(5))]};
      for (const [name, transfer] of Object.entries(transfers)) {
        const program = await start(files.join());
        program.stop('after-prepare');
        assert.equal(await program.commit(name, ...transfer), undefined);
        await program.close();
      }
      assert.equal(waiting(files).length, 2);
      const next = await start(files.join());
      for (const key of order) assert.equal(await next.submit('one', account(key, ...deposit(1))), done, order.join());
      assert.deepEqual(waiting(files), []);
      assert.deepEqual(balances(files), {[a]: 101, [b]: 101, [c]: 101});
      // All of them are open now. The same IDs still get an answer from the files.
      for (let i = 0; i < 2; ++i) for (const name of ['t2', 't1']) assert.equal(await next.commit(name, ...transfers[name]), done);
      for (const key of [b, c]) assert.equal(await next.submit('t1', account(key, ...deposit(1))), list('conflict', ''));
      assert.deepEqual(balances(files), {[a]: 96, [b]: 96, [c]: 111});
      assert.equal(await next.close(), 0);
    }));
  });

  test('an open transfer that cannot end now does not stop the others', async () => {
    const files = three(), bank = await opened(files, a, b, b2, c);
    await bank.close();
    for (const [operation, key] of [['t', b], ['u', b2]]) {
      const one = await start(files.join());
      one.stop('after-prepare');
      assert.equal(await one.commit(operation, account(a, ...withdraw(1)), account(key, ...deposit(1))), undefined);
      await one.close();
    }
    const next = await start(files.join());
    assert.equal(await next.finish(), 0);
    next.busy(1); // The home of the first one does not answer.
    assert.equal(await next.finish(), 0);
    assert.equal(waiting(files).length, 2);
    for (let i = 0; i < 5; ++i) assert.equal(await next.finish(), 0); // It is left alone for a while.
    assert.equal(await next.finish(), 1); // The one behind it comes first,
    assert.equal(await next.finish(), 1); // and then the first one again.
    assert.deepEqual(waiting(files), []);
    assert.deepEqual(balances(files), {[a]: 100, [b]: 100, [b2]: 100, [c]: 100});
    assert.equal(await next.close(), 0);
  });

  test('many open transfers end, some at a time', async () => {
    const files = three().slice(0, 2), keys = Array.from({length: 320}, (_, i) => `k${i}`);
    const home = keys.find(key => place(key, 2) === 0), others = keys.filter(key => place(key, 2) === 1);
    const bank = await start(files.join());
    await bank.together([home, ...others].map(key => list('submit', 'open', account(key, ...open(key)))));
    await bank.close();
    for (let i = 0; i < others.length; i += 60) {
      const one = await start(files.join());
      one.stop('after-decision');
      assert.equal(await one.commit(`t${i}`, account(home, ...deposit(1)), ...others.slice(i, i + 60).map(key => account(key, ...deposit(1)))), undefined);
      await one.close();
    }
    assert(others.length > 128);
    assert.equal(waiting(files).length, others.length);
    const next = await start(files.join()), ended = [];
    while (waiting(files).length && ended.length < 12) ended.push(await next.finish());
    assert.equal(ended.reduce((sum, n) => sum + n, 0), others.length, String(ended));
    assert(ended.every(n => n <= 64), String(ended));
    for (const key of others) assert.equal(await next.submit('look', account(key, ...withdraw(2))), poor);
    assert.equal(await next.close(), 0);
  });

  test('after a try that was given up, every actor still knows the operation ID', async () => {
    const conflict = list('conflict', ''), unavailable = /^11:unavailable.*NO_MAJORITY$/, id = 't'.repeat(128); // the longest
    const used = async (bank, ...keys) => { for (const key of keys) assert.equal(await bank.submit(id, account(key, ...deposit(50))), conflict, key); };
    await Promise.all([1, 2, 3].map(async step => {
      // One of the others cannot promise. In between, nobody has changed.
      const files = three(), bank = await opened(files, a, b, b2, c);
      const transfer = [account(a, ...withdraw(3)), account(b, ...deposit(1)), account(b2, ...deposit(1)), account(c, ...deposit(1))];
      for (let i = 0; i < 3; ++i) {
        bank.busy(step);
        assert.match(await bank.commit(id, ...transfer), unavailable);
        assert.deepEqual(waiting(files), []);
      }
      for (let i = 0; i < 2; ++i) assert.equal(await bank.commit(id, ...transfer), done);
      await used(bank, a, b, b2, c);
      assert.deepEqual(balances(files), {[a]: 97, [b]: 101, [b2]: 101, [c]: 101});
      // The names of the later tries, computed here.
      const names = [2, 3, 4].map(n => `attempt ${digest('atto-transaction-attempt-v1', id, u64(n)).toString('hex')}`);
      for (const file of files) {
        const later = new Set(sql(file, "SELECT operation FROM operations WHERE operation LIKE 'attempt %'").map(one => one.operation));
        assert(later.size > 0 && [...later].every(name => names.includes(name)), [...later].join());
      }
      assert.equal(await bank.close(), 0);
    }));
    await Promise.all([1, 2, 3, 4].map(async step => {
      // The answer is no, and the home or one of the others cannot store it.
      const files = three(), bank = await opened(files, a, b, b2, c);
      const transfer = [account(a, ...withdraw(101)), account(b, ...deposit(99)), account(b2, ...deposit(1)), account(c, ...deposit(1))];
      bank.busy(step);
      assert.match(await bank.commit(id, ...transfer), unavailable);
      for (let i = 0; i < 2; ++i) assert.equal(await bank.commit(id, ...transfer), poor);
      await used(bank, a, b, b2, c);
      assert.equal(await bank.close(), 0);
    }));
    // An actor that had not heard of it has used the ID. Then that came first.
    for (const amount of [3, 101]) {
      const files = three(), bank = await opened(files, a, b, c);
      const transfer = [account(a, ...withdraw(amount)), account(b, ...deposit(amount - 1)), account(c, ...deposit(1))];
      bank.busy(amount === 3 ? 2 : 3);
      assert.match(await bank.commit(id, ...transfer), unavailable);
      assert.equal(await bank.submit(id, account(c, ...deposit(50))), done);
      for (let i = 0; i < 3; ++i) assert.equal(await bank.commit(id, ...transfer), conflict);
      assert.deepEqual(balances(files), {[a]: 100, [b]: 100, [c]: 150});
      assert.equal(await bank.close(), 0);
    }
  });

  test('a disk write that fails leaves no half transfer and no wrong answer', async () => {
    const words = new Set();
    await Promise.all(Array.from({length: 11}, async (_, skipped) => {
      // Up to three tries hide an error. The last one never ends.
      for (const times of [1, 3, 1000]) {
        const files = three(), bank = await opened(files, a, b, b2, c);
        const transfer = [account(a, ...withdraw(3)), account(b, ...deposit(1)), account(b2, ...deposit(1)), account(c, ...deposit(1))];
        bank.fail(times, skipped);
        const answer = await bank.commit('t', ...transfer);
        bank.fail(0);
        words.add(/^\d+:(\w+)/.exec(answer)[1].replace('unavailable11', 'unavailable').replace(/\d+$/, ''));
        const now = balances(files)[a];
        if (answer === done) assert.equal(now, 97);
        else assert.match(answer, /^(7:unknown|11:unavailable)/);
        if (answer.startsWith('11:unavailable')) assert.equal(now, 100);
        assert.equal(await patient(() => bank.commit('t', ...transfer)), done);
        assert.deepEqual(balances(files), {[a]: 97, [b]: 101, [b2]: 101, [c]: 101});
        assert.deepEqual(waiting(files), []);
        // The memory of the program agrees with the files.
        assert.equal(await bank.submit('rest', account(a, ...withdraw(98))), poor);
        assert.equal(await bank.submit('all', account(c, ...withdraw(101))), done);
        assert.equal(await bank.close(), 0);
      }
    }));
    assert(['committed', 'unknown', 'unavailable'].every(word => [...words].some(one => one.startsWith(word))), [...words].join());
  });

  test('several journals give the answers of one', async () => {
    const keys = [a, a2, b, b2, c];
    const any = list => list[Math.floor(Math.random() * list.length)];
    const change = key => account(key, ...any([deposit(1 + Math.floor(Math.random() * 9)), withdraw(1 + Math.floor(Math.random() * 20)), deposit(0)]));
    const requests = keys.map(key => list('submit', 'open', account(key, ...open(key))));
    for (let i = 0; i < 300; ++i) {
      const kind = Math.random(), some = () => keys.toSorted(() => Math.random() - 0.5).slice(0, 1 + Math.floor(Math.random() * 4));
      if (kind < 0.1) requests.push(any(requests)); // a repeat
      else if (kind < 0.2) requests.push(list('commit', `${Math.floor(Math.random() * i)}`, ...some().map(change))); // often a conflict
      else if (kind < 0.4) requests.push(list('submit', `${i}`, change(any(keys))));
      else requests.push(list('commit', `${i}`, ...some().map(change)));
    }
    const files = three(), one = fresh('.db'), [single, several] = [await start(one), await start(files.join(), 2)];
    const expected = [], answers = [];
    for (const request of requests) expected.push(await single.raw(request));
    for (let at = 0; at < requests.length;) {
      const size = 1 + Math.floor(Math.random() * 12);
      answers.push(...await several.together(requests.slice(at, at + size)));
      at += size;
    }
    assert.deepEqual(answers, expected);
    for (const word of ['committed', 'refused', 'conflict']) assert(expected.some(answer => answer.startsWith(item(word))), word);
    assert.deepEqual(balances(files), balances([one]));
    assert.deepEqual(waiting(files), []);
    assert.deepEqual([await single.close(), await several.close()], [0, 0]);
  });

  test('two programs, killed at random, and nothing is lost or done twice', async () => {
    const files = three(), keys = [a, a2, b, b2, c], bank = await opened(files, ...keys);
    await bank.close();
    const seen = new Map(), moves = [];
    for (let i = 0; i < 60; ++i) {
      const from = keys[i % 5], to = keys[(i + 1 + i % 4) % 5], amount = 1 + i * 7 % 40;
      moves.push([`m${i}`, account(from, ...withdraw(amount)), account(to, ...deposit(amount))]);
    }
    let kills = 0, pauses = 0;
    // Both do all transfers, from both ends, so they always want the same accounts.
    await Promise.all([moves, moves.toReversed()].map(async order => {
      for (let at = 0; at < order.length;) {
        const program = await start(files.join());
        // Between two answers, and never too late on a fast computer.
        const last = at + Math.floor(Math.random() * 15);
        let timer;
        for (; at < order.length; ++at) {
          const [id, ...commands] = order[at];
          const answer = await patient(() => { ++pauses; return program.commit(id, ...commands); });
          if (answer === undefined) break;
          if (at >= last) timer ??= setTimeout(() => { ++kills; program.kill(); }, Math.random() * 3);
          assert(answer === done || answer === poor, answer);
          assert.equal(seen.get(id) ?? answer, answer, 'both get the same answer');
          seen.set(id, answer);
        }
        clearTimeout(timer);
        await program.close();
      }
    }));
    assert.equal(seen.size, 60);
    assert(kills > 2, `${kills} kills`);
    console.log(`${kills} kills, ${pauses} questions for 120 answers`);
    const last = await start(files.join());
    for (const [id, ...commands] of moves) assert.equal(await last.commit(id, ...commands), seen.get(id));
    const expected = Object.fromEntries(keys.map(key => [key, 100]));
    moves.forEach(([id], i) => {
      if (seen.get(id) !== done) return;
      expected[keys[i % 5]] -= 1 + i * 7 % 40;
      expected[keys[(i + 1 + i % 4) % 5]] += 1 + i * 7 % 40;
    });
    assert.deepEqual(balances(files), expected);
    for (const key of keys) assert.equal(await last.submit('look', account(key, ...withdraw(1000))), poor);
    assert.deepEqual(waiting(files), []);
    assert.equal(await last.close(), 0);
  });
});
