import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { tmpdir } from 'node:os';

const [compiler, clang] = process.argv.slice(2);
assert.ok(compiler && clang, 'usage: node gradual-array-bounds.mjs LLVM_COMPILER CLANG');
const fixture = readFileSync(new URL('./fixtures/gradual-bounds/copy-prefix.atto', import.meta.url), 'utf8');
const cpp = fileURLToPath(new URL('../src/main/cpp/', import.meta.url));
const runtime = join(cpp, 'oreslang/runtime/NativeIntArrayRegion.c');
const dir = mkdtempSync(join(tmpdir(), 'atto-bounds-native-'));
const source = join(dir, 'copy-prefix.atto');

function run(command, ...args) {
  const result = spawnSync(command, args, { timeout: 20_000, cwd: dir });
  if (result.error) throw result.error;
  return result;
}

function successful(result) {
  assert.equal(result.status, 0, result.stderr.toString());
  return result.stdout;
}

function bounds(mode, scope = 'copy_prefix') {
  return run(compiler, '--verify-bounds-v1', mode, source, scope);
}

function guest(ir, opt) {
  const ll = join(dir, 'guest.ll');
  const bin = join(dir, 'guest');
  writeFileSync(ll, ir);
  successful(run(clang, opt, '-I', cpp, ll, runtime, '-o', bin));
  // Keep any host-generated crash artifact inside this temporary directory.
  return run(bin);
}

function report(text) {
  const value = JSON.parse(successful(bounds('report')));
  assert.equal(value.source_sha256, createHash('sha256').update(text).digest('hex'));
  assert.equal(value.producer, 'atto-source.llvm');
  assert.equal(value.callable, 'copy_prefix');
  assert.equal(value.schema, 'atto-gradual-bounds-v1');
  assert.equal(value.obligations.length, 6);
  assert.ok(value.obligations.every(site => site.runtime_check === 'retained'));
  return value.obligations;
}

try {
  for (const [count, expected] of [[0, 0], [1, 19], [2, 42], [3, 99], [-1, 99]]) {
    const text = fixture.replace('checked_copy(2);', 'checked_copy(' + count + ');');
    writeFileSync(source, text);
    assert.ok(report(text).every(site => site.result === 'proved'));
    const checked = successful(run(compiler, source));
    const required = successful(bounds('require'));
    assert.deepEqual(checked, required);
    for (const opt of ['-O0', '-O2']) {
      const result = guest(required, opt);
      assert.equal(result.status, expected, result.stderr.toString());
      assert.equal(result.signal, null);
    }
  }

  const unsafe = fixture.replace('source.get(count - 1)', 'source.get(count)');
  writeFileSync(source, unsafe);
  const obligations = report(unsafe);
  assert.deepEqual(obligations.filter(site => site.result === 'unresolved').map(site =>
    [site.index_min, site.index_max, site.length]), [['2', '2', 2]]);
  const rejected = bounds('require');
  assert.equal(rejected.status, 1);
  assert.equal(rejected.stdout.length, 0);
  assert.match(rejected.stderr.toString(), /E_VERIFY_BOUNDS_UNPROVEN/);
  const checked = successful(run(compiler, source));
  for (const opt of ['-O0', '-O2']) {
    assert.equal(guest(checked, opt).signal, 'SIGABRT');
  }

  writeFileSync(source, fixture);
  assert.match(bounds('require', 'unrelated').stderr.toString(), /E_VERIFY_BOUNDS_UNPROVEN/);
  assert.match(bounds('report', 'missing').stderr.toString(), /E_VERIFY_BOUNDS_SCOPE/);
  const wrongOwner = fixture.replace('destination.add(source.get(0));', 'destination.add(destination.get(0));');
  writeFileSync(source, wrongOwner);
  assert.ok(report(wrongOwner).some(site => site.result === 'unresolved' && site.length === 0));
  assert.match(bounds('require').stderr.toString(), /E_VERIFY_BOUNDS_UNPROVEN/);
  console.log('LLVM copy_prefix: ten required-build guests, two native bounds traps, scope and receiver controls');
} finally {
  rmSync(dir, { recursive: true });
}
