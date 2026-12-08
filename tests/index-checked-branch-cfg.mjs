import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';

const [llvm, clang, rust] = process.argv.slice(2);
assert.ok(llvm && clang, 'usage: node index-checked-branch-cfg.mjs LLVM_COMPILER CLANG [RUST_COMPILER]');
const dir = mkdtempSync(join(tmpdir(), 'atto-checked-branch-'));

function run(command, ...args) {
  const result = spawnSync(command, args, { encoding: 'utf8', timeout: 30_000 });
  if (result.error) throw result.error;
  return result;
}

function capture(compiler, file, unit) {
  const result = run(compiler, '--index-cfg-v1', file, unit);
  assert.equal(result.status, 0, result.stderr);
  assert.equal(result.stderr, '');
  assert.equal(result.stdout, run(compiler, '--index-cfg-v1', file, unit).stdout);
  const cfg = JSON.parse(result.stdout);
  assert.equal(cfg.schema, 'atto-index-scalar-cfg-v1');
  assert.equal(cfg.scope, 'normal-flow-scalar-ssa');
  assert.equal(cfg.unit, unit);
  assert.equal(cfg.source_sha256, createHash('sha256').update(readFileSync(file)).digest('hex'));
  return cfg;
}

function checkBranches(cfg, order) {
  const fn = cfg.functions.find(({ name }) => name === 'difference');
  assert.deepEqual(fn.params, ['int', 'int']);
  assert.equal(fn.blocks.length, 5);
  const blocks = new Map(fn.blocks.map(block => [block.id, block]));
  const operations = fn.blocks.flatMap(block => block.ops);
  const defs = new Map(operations.map(op => [op.id, op]));
  assert.equal(defs.size, operations.length);
  const entry = blocks.get(fn.entry);
  const [a, b] = entry.ops.filter(op => op.op === 'Argument');
  assert.deepEqual([a.integer, b.integer], ['0', '1']);
  const guard = defs.get(entry.term.condition);
  assert.ok(entry.ops.includes(guard));
  assert.equal(guard.op, 'GreaterThanOrEqualI64');
  assert.equal(guard.left, b.id);
  assert.equal(defs.get(guard.right).integer, '0');

  const ordered = blocks.get(entry.term.yes.target);
  const orderGuard = defs.get(ordered.term.condition);
  assert.ok(ordered.ops.includes(orderGuard));
  if (order === 'a >= b') {
    assert.deepEqual([orderGuard.op, orderGuard.left, orderGuard.right], ['GreaterThanOrEqualI64', a.id, b.id]);
  } else {
    assert.deepEqual([orderGuard.op, orderGuard.left, orderGuard.right], ['LessThanOrEqualI64', b.id, a.id]);
  }
  assert.equal(ordered.term.op, 'branch');
  assert.equal(entry.term.op, 'branch');
  assert.notEqual(ordered.term.yes.target, ordered.term.no.target);
  for (const edge of [entry.term.yes, entry.term.no, ordered.term.yes, ordered.term.no]) {
    assert.deepEqual(edge.args, []);
  }
  for (const edge of [ordered.term.yes, ordered.term.no]) {
    const block = blocks.get(edge.target);
    assert.equal(block.term.op, 'return');
    const subtract = defs.get(block.term.value);
    assert.ok(block.ops.includes(subtract));
    assert.deepEqual([subtract.op, subtract.left, subtract.right], ['CheckedSubtract', a.id, b.id]);
  }
  const unordered = blocks.get(entry.term.no.target);
  assert.equal(unordered.term.op, 'return');
  assert.equal(defs.get(unordered.term.value).integer, '0');
  assert.equal(operations.filter(op => op.op.startsWith('Checked')).length, 2);
}

try {
  const unit = 'difference.atto';
  const file = join(dir, unit);
  const ll = join(dir, 'difference.ll');
  const wasm = join(dir, 'difference.wasm');
  for (const order of ['a >= b', 'b <= a']) {
    for (const [args, expected] of [['43, 1', 42], ['(0 - 9223372036854775807 - 1), 1', null]]) {
      writeFileSync(file, `pub fnc difference(int a, int b): int {
                    if (b >= 0) {
                        if (${order}) { return a - b; }
                        else { return a - b; }
                    } else { return 0; }
                }
                pub fnc main(): int { return difference(${args}); }`);
      const cfg = capture(llvm, file, unit);
      assert.equal(cfg.producer, 'atto-source.llvm');
      checkBranches(cfg, order);
      const ir = run(llvm, file);
      assert.equal(ir.status, 0, ir.stderr);
      assert.ok(ir.stdout.length > 0);
      writeFileSync(ll, ir.stdout);
      for (const opt of ['-O0', '-O2']) {
        const exe = join(dir, 'guest' + opt);
        const link = run(clang, opt, ll, '-o', exe);
        assert.equal(link.status, 0, link.stderr);
        const guest = run(exe);
        assert.equal(guest.status, expected);
        assert.equal(guest.stdout, '');
        assert.equal(guest.stderr, '');
        if (expected === null) assert.ok(['SIGTRAP', 'SIGILL'].includes(guest.signal), guest.signal);
        else assert.equal(guest.signal, null);
      }
      if (rust) {
        const rustCfg = capture(rust, file, unit);
        assert.equal(rustCfg.producer, 'atto-source.rs');
        assert.equal(rustCfg.source_sha256, cfg.source_sha256);
        checkBranches(rustCfg, order);
        const compiled = run(rust, file, '-o', wasm);
        assert.equal(compiled.status, 0, compiled.stderr);
        const { exports: guest } = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(wasm)), {});
        if (expected === null) {
          assert.throws(() => guest.main(), WebAssembly.RuntimeError);
          assert.equal(guest.panic_code.value, 1);
        } else {
          assert.equal(guest.main(), BigInt(expected));
          assert.equal(guest.panic_code.value, 0);
        }
      }
      console.log(JSON.stringify({ order, expected, sourceSha256: cfg.source_sha256, llvmExecutions: 2, wasmExecutions: rust ? 1 : 0 }));
    }
  }

  writeFileSync(file, `fnc noop(): int { return 1; }
pub fnc choose(int a, int b): int {
    if (a >= b) { noop(); } else { noop(); }
    return a - b;
}
pub fnc main(): int { return choose(43, 1); }`);
  assert.equal(run(llvm, file).status, 0);
  const rejected = run(llvm, '--index-cfg-v1', file, unit);
  assert.equal(rejected.status, 1);
  assert.equal(rejected.stdout, '');
} finally {
  rmSync(dir, { recursive: true });
}
