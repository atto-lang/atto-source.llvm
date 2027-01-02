// Linux trusted-host test. No database credentials are passed as arguments.
import { strict as assert } from 'node:assert';
import { spawn, spawnSync } from 'node:child_process';
import { existsSync, writeFileSync } from 'node:fs';
import { setTimeout as delay } from 'node:timers/promises';
import { once } from 'node:events';
import { createInterface } from 'node:readline';

const [, , mode, binary, incompatible] = process.argv;
const children = new Set();
function start(op) {
    const child = spawn(binary, [op, '7', '5'], { stdio: ['pipe', 'pipe', 'inherit'] });
    children.add(child);
    const exited = once(child, 'exit');
    child.once('exit', () => children.delete(child));
    const lines = createInterface({input: child.stdout})[Symbol.asyncIterator]();
    return { child, exited, async next(command) {
        if (command) child.stdin.write(command + '\n');
        const row = await lines.next();
        assert(!row.done, 'controller exited before receipt');
        return row.value;
    }};
}
function invoke(program, args, ok) {
    const result = spawnSync(program, args, {input: '', timeout: 10000, encoding:'utf8'});
    assert.ifError(result.error);
    assert.equal(result.signal, null);
    assert.equal(result.status, ok ? 0 : 1, result.stderr);
    return result;
}
async function worker(owner) {
    const pid = Number(await owner.next('pid'));
    assert(Number.isSafeInteger(pid) && pid > 1);
    return pid;
}
try {
    if (mode === 'stale') {
        // Keep the old connection across shutdown. The shell controls only
        // its own throwaway pair of PostgreSQL clusters.
        invoke(binary,['init','7','5','701','counter.main'],true);
        const old = start('start');
        assert.equal(await old.next(),'ready 2 processed 0 blocked 0');
        assert.match(await old.next('admit counter.main 1 17'),/^admitted /);
        writeFileSync('primary-ready','ready',{flag:'wx'});
        while (!existsSync('promoted')) await delay(50);
        process.env.PGPORT = '54982';
        const replacement = start('start');
        assert.equal(await replacement.next(),'ready 3 processed 1 blocked 0');
        old.child.stdin.end('admit counter.main 2 12\n');
        assert.deepEqual(await old.exited,[1,null]);
        assert.equal(await replacement.next('state counter.main'),'state 17');
        assert.match(await replacement.next('send counter.main 2 12'),/^admitted /);
        assert.equal(await replacement.next(),'ready 3 processed 1 blocked 0');
        assert.equal(await replacement.next('state counter.main'),'state 29');
        replacement.child.stdin.end();
        assert.deepEqual(await replacement.exited,[0,null]);
        console.log('PASS former primary controller rejected after promotion');
    } else if (mode === 'seed') {
        const init = ['init','7','5','701','counter.main','counter.alias',
                      '--actor','702','counter.spare'];
        invoke(binary,[...init,'bad..name'],false);
        invoke(binary,init,true); // invalid provisioning rolled back, including DDL
        invoke(binary,init,false);
        const owner = start('start');
        assert.equal(await owner.next(),'ready 2 processed 0 blocked 0');
        invoke(binary,['start','7','5'],false); // live owner keeps exclusivity
        assert.equal(await owner.next('admit counter.main 501 19'),'admitted 4');
        assert.equal(await owner.next('admit counter.alias 502 23'),'admitted 5');
        owner.child.kill('SIGKILL');
        assert.deepEqual(await owner.exited,[null,'SIGKILL']);
        console.log('PASS owner killed after two durable admissions');
    } else if (mode === 'resume') {
        invoke(binary,['start','7','6'],false);
        if (incompatible) {
            const denied = invoke(incompatible,['start','7','5'],false);
            assert.match(denied.stderr,/incompatible image/);
        }
        const owner = start('supervise');
        assert.equal(await owner.next(),'ready 3 processed 2 blocked 0');
        assert.equal(await owner.next('state counter.alias'),'state 42');
        assert.equal(await owner.next('admit counter.main 501 19'),'admitted 4');
        assert.equal(await owner.next('resolve counter.spare'),'binding counter.spare 702 3');
        assert.equal(await owner.next('unbind counter.spare 702 3'),'unbound');
        assert.equal(await owner.next('addresses 702'),'addresses 0');
        const receipt = await owner.next('admit_id 702 505 5');
        assert.match(receipt,/^admitted [1-9][0-9]*$/);
        const bound = await owner.next('bind counter.queue 701');
        assert.match(bound,/^binding counter.queue 701 [1-9][0-9]*$/);
        const revision = bound.split(' ')[3];
        assert.match(await owner.next('admit counter.queue 503 8'),/^admitted /);
        const moved = await owner.next('transfer_address counter.queue 701 ' + revision + ' 702');
        assert.match(moved,/^binding counter.queue 702 [1-9][0-9]*$/);
        assert.notEqual(moved.split(' ')[3],revision);
        assert.match(await owner.next('admit counter.queue 506 7'),/^admitted /);
        const pid = await worker(owner);
        process.kill(pid,'SIGKILL');
        assert.equal(await owner.next(),'ready 4 processed 3 blocked 0');
        assert.notEqual(await worker(owner),pid);
        assert.equal(await owner.next('state counter.main'),'state 50');
        assert.equal(await owner.next('state counter.alias'),'state 50');
        assert.equal(await owner.next('state_id 702'),'state 12');
        assert.equal(await owner.next('addresses 702'),moved);
        assert.equal(await owner.next(),'addresses 1');
        assert.equal(await owner.next('admit_id 702 505 5'),receipt);
        assert.equal(await owner.next('drain'),'ready 4 processed 0 blocked 0');
        owner.child.stdin.end();
        assert.deepEqual(await owner.exited,[0,null]);
        console.log('PASS supervised physical replacement, alias continuity, no duplicate replay');
    } else if (mode === 'verify') {
        const owner = start('start');
        assert.equal(await owner.next(),'ready 5 processed 0 blocked 0');
        assert.equal(await owner.next('state counter.main'),'state 50');
        assert.equal(await owner.next('state counter.queue'),'state 12');
        assert.match(await owner.next('send_id 702 507 4'),/^admitted /);
        assert.equal(await owner.next(),'ready 5 processed 1 blocked 0');
        assert.equal(await owner.next('state counter.queue'),'state 16');
        assert.match(await owner.next('send counter.main 504 9'),/^admitted /);
        assert.equal(await owner.next(),'ready 5 processed 1 blocked 0');
        assert.equal(await owner.next('state counter.alias'),'state 59');
        owner.child.stdin.end();
        assert.deepEqual(await owner.exited,[0,null]);
        for (const command of ['unbind counter.queue 702 3','admit_id 999 508 4',
                               'admit counter.queue 505 5']) {
            const denied = start('supervise');
            assert.match(await denied.next(),/^ready /);
            denied.child.stdin.end(command + '\n');
            assert.deepEqual(await denied.exited,[1,null]);
        }
        const replay = start('start');
        assert.match(await replay.next(),/processed 0 blocked 0/);
        assert.equal(await replay.next('state counter.queue'),'state 16');
        replay.child.stdin.end();
        assert.deepEqual(await replay.exited,[0,null]);
        console.log('PASS stable ID with no aliases, transfer across crash and stale route rejection');
        console.log('PASS checkpoint restored with empty FIFO');
    } else throw Error('unknown mode');
} finally {
    for (const child of children) child.stdin.end();
}
