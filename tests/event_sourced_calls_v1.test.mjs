// Sends requests as std.distributed.transaction writes them to event-sourced actors.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_calls_v1.test.mjs
import {after, describe, test} from 'node:test';
import assert from 'node:assert/strict';
import {account, clean, close, count, deposit, done, fresh, item, list, named, open, sql, start, withdraw} from './event_sourced_calls_v1_driver.mjs';

describe('requests to event-sourced actors', {concurrency: 4, timeout: 120_000}, () => {
  after(clean);

  test('one command, a repeat, a refusal and another command with the same ID', async () => {
    const bank = await start();
    assert.equal(await bank.submit('open', account('ada', ...open('Zoë'))), done);
    assert.equal(await bank.submit('first', account('ada', ...deposit(5))), done);
    assert.equal(await bank.submit('first', account('ada', ...deposit(5))), done);
    assert.equal(count(bank.db, 'events'), 3); // The event type is the first one.
    assert.equal(await bank.submit('much', account('ada', ...withdraw(6))), list('refused', '', 0, 'insufficient funds'));
    assert.equal(await bank.submit('first', account('ada', ...deposit(6))), list('conflict', ''));
    assert.equal(await bank.close(), 0);
  });

  test('a transfer between two accounts is done once, or not at all', async () => {
    const bank = await start();
    await bank.submit('open', account('ada', ...open('Ada')));
    await bank.submit('open', account('bob', ...open('Bob')));
    await bank.submit('first', account('ada', ...deposit(100)));
    const transfer = [account('ada', ...withdraw(70)), account('bob', ...deposit(70))];
    assert.equal(await bank.commit('t1', ...transfer), done);
    assert.equal(await bank.commit('t1', ...transfer.toReversed()), done);
    const before = count(bank.db, 'events');
    assert.equal(await bank.commit('t2', ...transfer), list('refused', '', 0, 'insufficient funds'));
    assert.equal(await bank.commit('t3', account('bob', ...deposit(0)), account('ada', ...withdraw(-1)), account('cy', ...close)),
      list('refused', '', 0, 'the amount must be positive', 1, 'the amount must be positive'));
    assert.equal(count(bank.db, 'events'), before);
    assert.equal(await bank.submit('all', account('ada', ...withdraw(30))), done);
    assert.equal(await bank.submit('more', account('ada', ...withdraw(1))), list('refused', '', 0, 'insufficient funds'));
    assert.equal(await bank.close(), 0);
  });

  test('every field type, also over different actor types', async () => {
    const owner = await start();
    const change = (...fields) => list('demo.mixed', 'Mixed.seen', 'x', 1, ...fields); // by, note, open
    const add = amount => list('demo.count', 'Counter.total', 'x', amount);
    assert.equal(await owner.commit('all', change(-9223372036854775808n, '3:é\n', 'true'), add(7), account('x', ...open('X'))), done);
    const payloads = sql(owner.db, "SELECT hex(payload) AS p FROM events WHERE kind > 0 ORDER BY length(payload)").map(row => row.p);
    assert.deepEqual(payloads, ['0000000158', '0000000000000007', '800000000000000000000005333AC3A90A01']);
    // A refusal without a reason is still one.
    const silent = list('demo.mixed', 'Mixed.seen', 'x', 2);
    assert.equal(await owner.submit('no', silent), list('refused', '', 0, ''));
    assert.equal(await owner.commit('no2', account('x', ...withdraw(1)), silent), list('refused', '', 0, 'insufficient funds', 1, ''));
    assert.equal(await owner.submit('much', add('9223372036854775807')), list('fault', 'ArithmeticOverflowError'));
    assert.equal(await owner.close(), 0);
  });

  describe('reading actors', {concurrency: 4}, () => {
    const states = (...all) => list('read', '', ...all);
    const person = (balance, closed, owner) => list(balance, closed, owner); // in stored order
    const several = () => [1, 2, 3].map(() => fresh('.db')).join(',');

    test('every kind of state, in the order of the questions', async () => {
      for (const db of [fresh('.db'), several()]) {
        const owner = await start(db);
        const mixed = list('demo.mixed', 'Mixed.seen', 'x'), total = list('demo.count', 'Counter.total', 'x'), gate = list('demo.door', 'Gate.door', 'x');
        assert.equal(await owner.read(named('new'), gate, total, mixed), states(person(0, 'false', ''), list(1), list(0), list(0, '', 'false')));
        await owner.commit('all', mixed + [1, '-9223372036854775808', '3:é\n', 'true'].map(item).join(''), total + item(7), gate + item(9),
          account('ada', ...open('Zoë')));
        assert.equal(await owner.read(mixed, mixed, gate, named('ada'), total),
          states(list('-9223372036854775808', '3:é\n', 'true'), list('-9223372036854775808', '3:é\n', 'true'), list(2, 'é:', 9), person(0, 'false', 'Zoë'), list(7)));
        assert.equal(await owner.close(), 0);
      }
    });

    test('a wrong question', async () => {
      const bank = await start();
      for (const request of [list('read', 'ada'), list('read', ''), list('read', account('ada', 4)), list('read', named('ada'), 'x')])
        assert.equal(await bank.raw(request), list('fault', 'INVALID_REQUEST'), request);
      assert.equal(await bank.read(list('demo.bank', 'Other.account', 'a')), list('fault', 'UNKNOWN_ACTOR_TYPE'));
      assert.match(await bank.read(named('')), /^5:fault/);
      assert.equal(await bank.read(), list('fault', 'INVALID_READ'));
      assert.equal(await bank.read(...Array.from({length: 65}, (_, i) => named(`k${i}`))), list('fault', 'INVALID_READ'));
      assert.equal(await bank.read(...Array.from({length: 64}, (_, i) => named(`k${i}`))), states(...Array(64).fill(person(0, 'false', ''))));
      assert.equal(count(bank.db, 'operations'), 0);
      assert.equal(await bank.close(), 0);
    });

    // The first program still has an old state of these actors in its memory.
    test('it never gives a state that another program has changed', async () => {
      for (const db of [fresh('.db'), several()]) {
        const [one, two] = [await start(db), await start(db)];
        const keys = ['ada', 'bob', 'cy', 'dan'], balances = [0, 0, 0, 0];
        for (let i = 0; i < 12; ++i) {
          // Sometimes all of them, and sometimes only some. Then the others are still open in `one`.
          const [from, to] = [i % 4, (i + 1 + i % 3) % 4];
          balances[from] += 5;
          balances[to] += 7;
          let answer;
          do answer = await two.commit(`t${i}`, account(keys[from], ...deposit(5)), account(keys[to], ...deposit(7)));
          while (answer === list('unavailable', 'STALE_EPOCH'));
          assert.equal(answer, done);
          const some = i % 2 ? [0, 1, 2, 3] : [from];
          const ask = () => one.read(...some.map(at => named(keys[at])));
          let seen = await ask();
          if (seen === list('unavailable', 'STALE_EPOCH')) seen = await ask();
          assert.equal(seen, states(...some.map(at => person(balances[at], 'false', ''))));
        }
        assert.equal(await one.close(), 0);
        assert.equal(await two.close(), 0);
      }
    });

    test('a transfer that is half done is finished or cancelled first', async () => {
      const results = new Set();
      for (const when of ['before-prepare', 'after-prepare', 'before-decision', 'after-decision', 'after-follow']) {
        const db = several(), keys = ['ada', 'bob', 'cy', 'dan', 'eve'];
        const bank = await start(db);
        for (const key of keys) await bank.submit('first', account(key, ...deposit(10)));
        bank.stop(when);
        assert.equal(await bank.commit('t', account('ada', ...withdraw(4)), ...keys.slice(1).map(key => account(key, ...deposit(1)))), undefined);
        const next = await start(db);
        const seen = await next.read(...keys.map(named));
        const [before, after] = [[10, 10, 10, 10, 10], [6, 11, 11, 11, 11]].map(all => states(...all.map(one => person(one, 'false', ''))));
        assert([before, after].includes(seen), `${when}: ${seen}`);
        assert.equal(seen === after, ['after-decision', 'after-follow'].includes(when), when);
        results.add(seen);
        assert.equal(await next.read(...keys.map(named)), seen);
        assert.equal(await next.close(), 0);
      }
      assert.equal(results.size, 2);
    });

    test('questions and commands in one call are done in their order', async () => {
      const bank = await start(several());
      const pay = i => list('commit', `t${i}`, account('ada', ...deposit(1)), account('bob', ...deposit(1)));
      const ask = list('read', named('ada'), named('bob'));
      const both = amount => states(person(amount, 'false', ''), person(amount, 'false', ''));
      assert.deepEqual(await bank.together([ask, pay(1), ask, ask, pay(2), pay(3), ask]), [both(0), done, both(1), both(1), done, done, both(3)]);
      assert.equal(await bank.close(), 0);
    });
  });

  test('a wrong request changes nothing', async () => {
    const bank = await start();
    const good = account('ada', ...open('Ada'));
    const wrong = ['', 'x', '5:comm', ':', '-1:', '99999999999999999999999:', '3', list('commit'), list('delete', 'id', good), list('submit', 'id'),
      list('submit', 'id', good, good), list('submit', 'id', ''), list('submit', 'id', account('ada')), list('submit', 'id', account('ada', 0)),
      list('submit', 'id', account('ada', 5)), list('submit', 'id', account('ada', 1)), list('submit', 'id', account('ada', 4, 1)),
      list('submit', 'id', account('ada', 2, '1x')), list('submit', 'id', account('ada', 2, '')), list('submit', 'id', account('ada', 2, '9223372036854775808')),
      list('submit', 'id', list('demo.mixed', 'Mixed.seen', 'x', 1, 1, '', 'yes')), list('submit', 'id', good + 'x')];
    for (const request of wrong) assert.equal(await bank.raw(request), list('fault', 'INVALID_REQUEST'), request);
    assert.equal(await bank.submit('id', list('demo.bank', 'Other.account', 'a', 4)), list('fault', 'UNKNOWN_ACTOR_TYPE'));
    assert.match(await bank.submit('id', account('', ...close)), /^5:fault/);
    assert.match(await bank.submit('', good), /^5:fault/);
    assert.equal(await bank.commit('id'), list('fault', 'INVALID_TRANSACTION'));
    assert.equal(await bank.commit('id', ...Array.from({length: 65}, (_, i) => account(`k${i}`, ...open('K')))), list('fault', 'INVALID_TRANSACTION'));
    assert.equal(await bank.commit('id', good, good), list('fault', 'command 1: SAME_ACTOR_TWICE'));
    assert.deepEqual([count(bank.db, 'events'), count(bank.db, 'operations')], [0, 0]);
    assert.equal(await bank.submit('id', good), done);
    assert.equal(await bank.close(), 0);
  });

  test('the same ID settles an unknown outcome', async () => {
    const bank = await start();
    await bank.submit('open', account('ada', ...open('Ada')));
    await bank.submit('open', account('bob', ...open('Bob')));
    await bank.submit('first', account('ada', ...deposit(10)));
    const transfer = [account('ada', ...withdraw(10)), account('bob', ...deposit(10))];
    bank.fail();
    assert.equal(await bank.commit('t', ...transfer), list('unknown', 'COMMIT_FAILED'));
    assert.equal(await bank.commit('t', ...transfer), done);
    assert.equal(await bank.submit('rest', account('ada', ...withdraw(1))), list('refused', '', 0, 'insufficient funds'));
    assert.equal(await bank.submit('back', account('bob', ...withdraw(10))), done);
    assert.equal(await bank.close(), 0);
  });

  test('requests that come together are answered as if they came one by one', async () => {
    const keys = ['ada', 'bob', 'cy', 'dee', 'eve', 'flo'];
    const any = list => list[Math.floor(Math.random() * list.length)];
    const change = key => account(key, ...any([deposit(1 + Math.floor(Math.random() * 9)), withdraw(1 + Math.floor(Math.random() * 20)), deposit(0)]));
    const requests = keys.map(key => list('submit', 'open', account(key, ...open(key))));
    requests.push(list('submit', 'open', account('ada', ...open('bob')))); // The random ones have a conflict only most of the time.
    for (let i = 0; i < 300; ++i) {
      const kind = Math.random();
      if (kind < 0.1) requests.push(any(requests)); // a repeat
      else if (kind < 0.15) requests.push(list('submit', `${Math.floor(Math.random() * i)}`, change(any(keys)))); // often a conflict
      else if (kind < 0.2) requests.push(any(['x', list('commit', `${i}`), list('submit', `${i}`, list('demo.bank', 'No', 'a', '1'))]));
      else if (kind < 0.5) requests.push(list('submit', `${i}`, change(any(keys))));
      else requests.push(list('commit', `${i}`, ...Array.from({length: 1 + Math.floor(Math.random() * 3)}, () => change(any(keys)))));
    }
    const [single, grouped] = [await start(), await start()];
    const expected = [], answers = [];
    for (const request of requests) expected.push(await single.raw(request));
    for (let at = 0; at < requests.length;) {
      const size = 1 + Math.floor(Math.random() * 30);
      answers.push(...await grouped.together(requests.slice(at, at + size)));
      at += size;
    }
    assert.deepEqual(answers, expected);
    for (const word of ['committed', 'refused', 'conflict', 'fault']) assert(expected.some(answer => answer.startsWith(item(word))), word);
    assert(await grouped.commits() < await single.commits(), 'they share disk writes');
    assert.deepEqual([await single.close(), await grouped.close()], [0, 0]);
    for (const text of ['SELECT * FROM events ORDER BY stream, sequence', 'SELECT stream, operation, request, head, reply FROM operations ORDER BY stream, operation'])
      assert.deepEqual(sql(grouped.db, text), sql(single.db, text));
  });

  test('a shared disk write that fails leaves nobody with a wrong answer', async () => {
    const keys = Array.from({length: 6}, (_, i) => `k${i}`);
    // The error comes after everything is stored, or SQLite undoes everything in the middle.
    for (const [fault, unknown] of [[bank => bank.fail(1), 0], [bank => bank.fail(4), 1], [bank => bank.lose(1), 0], [bank => bank.lose(4), 0], [bank => bank.lose(6), 0]]) {
      const bank = await start();
      await bank.together(keys.map(key => list('submit', 'open', account(key, ...open(key)))));
      const requests = keys.map(key => list('submit', 'pay', account(key, ...deposit(10))));
      fault(bank);
      const answers = await bank.together(requests);
      assert.deepEqual(answers, keys.map((_, i) => i < unknown ? list('unknown', 'COMMIT_FAILED') : done));
      assert.deepEqual(await bank.together(requests), keys.map(() => done));
      // Nobody has it twice, in the file or in memory.
      assert.deepEqual(await bank.together(keys.map(key => list('submit', 'more', account(key, ...withdraw(11))))), keys.map(() => list('refused', '', 0, 'insufficient funds')));
      const before = await bank.commits();
      assert.deepEqual(await bank.together(keys.map(key => list('submit', 'all', account(key, ...withdraw(10))))), keys.map(() => done));
      assert.equal(await bank.commits() - before, 1);
      // Three commands, and the marker that comes before the first one.
      assert.equal(count(bank.db, 'events'), 4 * keys.length);
      assert.equal(await bank.close(), 0);
    }
  });

  test('actors open together, also when that disk write fails', async () => {
    const keys = Array.from({length: 6}, (_, i) => `k${i}`);
    for (const fault of [() => {}, bank => bank.fail(1), bank => bank.lose(1), bank => bank.lose(4)]) {
      const bank = await start();
      const before = await bank.commits();
      fault(bank);
      assert.deepEqual(await bank.together(keys.map(key => list('submit', 'open', account(key, ...open(key))))), keys.map(() => done));
      if (fault.length === 0) assert.equal(await bank.commits() - before, 2);
      assert.deepEqual(await bank.together(keys.map(key => list('submit', 'pay', account(key, ...deposit(1))))), keys.map(() => done));
      assert.equal(count(bank.db, 'events'), 3 * keys.length);
      assert.equal(await bank.close(), 0);
    }
  });

  test('another program takes the actors, and they come back', async () => {
    const first = await start();
    await first.submit('open', account('ada', ...open('Ada')));
    const second = await start(first.db);
    assert.equal(await second.submit('a', account('ada', ...deposit(1))), done);
    assert.equal(await first.submit('b', account('ada', ...deposit(1))), list('unavailable', 'STALE_EPOCH'));
    assert.equal(await first.submit('b', account('ada', ...deposit(1))), done);
    assert.equal(await first.submit('c', account('ada', ...withdraw(3))), list('refused', '', 0, 'insufficient funds'));
    assert.deepEqual([await first.close(), await second.close()], [0, 0]);
  });

  test('more actors than stay open', async () => {
    const bank = await start(undefined, 3);
    for (let round = 0; round < 3; ++round)
      for (let i = 0; i < 10; ++i) assert.equal(await bank.submit(`r${round}`, account(`k${i}`, ...(round ? deposit(1) : open('K')))), done);
    for (let i = 0; i < 10; ++i) assert.equal(await bank.submit('end', account(`k${i}`, ...withdraw(3))), list('refused', '', 0, 'insufficient funds'));
    assert.equal(await bank.commit('all', ...Array.from({length: 10}, (_, i) => account(`k${i}`, ...withdraw(2)))), done);
    assert.equal(await bank.close(), 0);
  });
});
