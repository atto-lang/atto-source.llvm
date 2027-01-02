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
        const init = ['init','7','5','701','counter.main','counter.alias'];
        invoke(binary,[...init,'bad..name'],false);
        invoke(binary,init,true); // invalid provisioning rolled back, including DDL
        invoke(binary,init,false);
        const owner = start('start');
        assert.equal(await owner.next(),'ready 2 processed 0 blocked 0');
        invoke(binary,['start','7','5'],false); // live owner keeps exclusivity
        assert.equal(await owner.next('admit counter.main 501 19'),'admitted 3');
        assert.equal(await owner.next('admit counter.alias 502 23'),'admitted 4');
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
        assert.equal(await owner.next('admit counter.main 501 19'),'admitted 3');
        assert.match(await owner.next('admit counter.alias 503 8'),/^admitted [1-9][0-9]*$/);
        const pid = await worker(owner);
        process.kill(pid,'SIGKILL');
        assert.equal(await owner.next(),'ready 4 processed 1 blocked 0');
        assert.notEqual(await worker(owner),pid);
        assert.equal(await owner.next('state counter.main'),'state 50');
        assert.equal(await owner.next('state counter.alias'),'state 50');
        assert.equal(await owner.next('drain'),'ready 4 processed 0 blocked 0');
        owner.child.stdin.end();
        assert.deepEqual(await owner.exited,[0,null]);
        console.log('PASS supervised physical replacement, alias continuity, no duplicate replay');
    } else if (mode === 'verify') {
        const owner = start('start');
        assert.equal(await owner.next(),'ready 5 processed 0 blocked 0');
        assert.equal(await owner.next('state counter.main'),'state 50');
        assert.match(await owner.next('send counter.main 504 9'),/^admitted /);
        assert.equal(await owner.next(),'ready 5 processed 1 blocked 0');
        assert.equal(await owner.next('state counter.alias'),'state 59');
        owner.child.stdin.end();
        assert.deepEqual(await owner.exited,[0,null]);
        console.log('PASS checkpoint restored with empty FIFO');
    } else throw Error('unknown mode');
} finally {
    for (const child of children) child.stdin.end();
}
