// Runs event-sourced actors on the actor runtime, and kills the process at random times.
//   ATTO_LLVM=path/to/atto-llvm node --test tests/event_sourced_service_v1.test.mjs
// ES_SERVICE_HOST tests a host in another language: see event_sourced_service_v1_driver.mjs.
// ES_SANITIZE picks the checks: address,undefined (default), thread, or empty for none.
import {after, before, describe, test} from 'node:test';
import assert from 'node:assert/strict';
import {execFile} from 'node:child_process';
import {mkdirSync, mkdtempSync, rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {promisify} from 'node:util';
import {Accounts, build} from './event_sourced_service_v1_driver.mjs';

const dir = mkdtempSync(join(tmpdir(), 'atto-event-sourced-service-'));
after(() => rmSync(dir, {recursive: true, force: true}));

describe('event-sourced actors on the actor runtime', {concurrency: 2}, () => {
  let host;
  before(async () => { host = await build(dir, process.env.ES_SANITIZE ?? 'address,undefined'); });

  test('order, queues, owners, stops and shutdown', async () => {
    const files = join(dir, 'checks');
    mkdirSync(files);
    const {stdout} = await promisify(execFile)(host, ['check', files]);
    console.log(stdout.trim());
    // A host in another language has its own checks. It fails if one of them does.
    const passed = stdout.match(/^ok /gm)?.length ?? 0;
    assert(process.env.ES_SERVICE_HOST ? passed > 0 : passed === 11);
  });

  test('random kills lose and repeat no acknowledged command and no effect', async () => {
    const accounts = new Accounts(host, join(dir, 'kills.db'), 8);
    for (let kills = 0; kills < 20; kills++) await accounts.round(child => child.kill('SIGKILL'));
    await accounts.check_file();
    console.log(`20 kills, ${accounts.acknowledged} acknowledged commands, ${accounts.stored_only} stored without a reply, ${accounts.effects} effects`);
    assert(accounts.acknowledged >= 20 && accounts.effects >= 8);
  });
});
