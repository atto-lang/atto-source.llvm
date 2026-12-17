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
const counted = readFileSync(new URL('./fixtures/gradual-bounds/copy-prefix-counted.atto', import.meta.url), 'utf8');
const borrowed = readFileSync(new URL('./fixtures/gradual-bounds/copy-prefix-borrowed.atto', import.meta.url), 'utf8');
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

function report(text, expectedSites = 6, scope = 'copy_prefix') {
  const value = JSON.parse(successful(bounds('report', scope)));
  assert.equal(value.source_sha256, createHash('sha256').update(text).digest('hex'));
  assert.equal(value.producer, 'atto-source.llvm');
  assert.equal(value.callable, scope);
  assert.equal(value.schema, 'atto-gradual-bounds-v1');
  assert.equal(value.obligations.length, expectedSites);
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

  for (const [count, expected] of [[0, 0], [1, 19], [2, 42], [3, 99], [-1, 99]]) {
    const text = counted.replace('return copy_prefix(2);', 'return copy_prefix(' + count + ');');
    writeFileSync(source, text);
    const sites = report(text, 4);
    assert.ok(sites.every(site => site.result === 'proved'));
    const loopLine = text.split('\n').findIndex(line => line.includes('destination.set')) + 1;
    assert.deepEqual(sites.filter(site => site.line === loopLine).map(site =>
      [site.index_min, site.index_max, site.length]), [['0', '1', 2], ['0', '1', 2]]);
    const required = successful(bounds('require'));
    assert.deepEqual(required, successful(run(compiler, source)));
    for (const opt of ['-O0', '-O2']) assert.equal(guest(required, opt).status, expected);
  }

  for (const mutation of ['destination.set(i, source.get(i + 1))', 'destination.set(i + 1, source.get(i))']) {
    const text = counted.replace('destination.set(i, source.get(i))', mutation);
    writeFileSync(source, text);
    assert.deepEqual(report(text, 4).filter(site => site.result === 'unresolved').map(site =>
      [site.index_min, site.index_max, site.length]), [['1', '2', 2]]);
    const refused = bounds('require');
    assert.match(refused.stderr.toString(), /E_VERIFY_BOUNDS_UNPROVEN/);
    assert.equal(refused.status, 1);
    assert.equal(refused.stdout.length, 0);
    for (const opt of ['-O0', '-O2']) {
      assert.equal(guest(successful(run(compiler, source)), opt).signal, 'SIGABRT');
    }
  }

  for (const [from, to, expected] of [
    ['i < count', 'i <= count', /strict upper guard/],
    ['i = i + 1', 'i = i + 2', /unit increment/],
    ['destination.set(i, source.get(i))', 'destination.add(source.get(i))', /cannot change receiver length/],
  ]) {
    writeFileSync(source, counted.replace(from, to));
    successful(run(compiler, source));
    const refused = bounds('require');
    assert.equal(refused.status, 1);
    assert.equal(refused.stdout.length, 0);
    assert.match(refused.stderr.toString(), expected);
  }

  const zeroTrip = counted.replace('i < count', 'i < 0')
    .replace('source.get(i)', 'source.get(i + 5)');
  writeFileSync(source, zeroTrip);
  assert.ok(report(zeroTrip, 2).every(site => site.result === 'proved'));
  assert.equal(guest(successful(bounds('require')), '-O2').status, 0);

  const receiverBound = counted.replace('i < count', 'i < source.size');
  writeFileSync(source, receiverBound);
  assert.ok(report(receiverBound, 4).every(site => site.result === 'proved'));
  assert.equal(guest(successful(bounds('require')), '-O2').status, 42);
  const longerSource = receiverBound.replace('source.add(23);', 'source.add(23);\n    source.add(7);');
  writeFileSync(source, longerSource);
  assert.deepEqual(report(longerSource, 4).filter(site => site.result === 'unresolved').map(site =>
    [site.index_min, site.index_max, site.length]), [['0', '2', 2]]);
  assert.match(bounds('require').stderr.toString(), /E_VERIFY_BOUNDS_UNPROVEN/);
  assert.equal(guest(successful(run(compiler, source)), '-O2').signal, 'SIGABRT');
  console.log('LLVM counted copy_prefix: twelve required-build guests, five native bounds traps, three unsupported-loop controls');

  for (const [count, shortInput, shortOutput, expected] of [
    [0, false, false, 0], [1, false, false, 19], [2, false, false, 42],
    [-1, false, false, 99], [3, false, false, 99], [2, true, false, 99],
    [2, false, true, 99], [0, true, true, 0],
  ]) {
    let text = borrowed.replace('rt mut borrow output, 2);', 'rt mut borrow output, ' + count + ');');
    if (shortInput) text = text.replace('    input_values.add(19);\n    input_values.add(23);\n', '');
    if (shortOutput) text = text.replace('    output_values.add(0);\n    output_values.add(0);\n', '    output_values.add(0);\n')
      .replace('output.values.get(0) + output.values.get(1);', 'output.values.get(0);');
    writeFileSync(source, text);
    assert.deepEqual(report(text, 2).map(site => [site.receiver, site.access, site.length, site.length_guard, site.result]),
      [['input.values', 'get', null, true, 'proved'], ['output.values', 'set', null, true, 'proved']]);
    const required = successful(bounds('require'));
    assert.deepEqual(required, successful(run(compiler, source)));
    for (const opt of ['-O0', '-O2']) assert.equal(guest(required, opt).status, expected);
  }

  const wrongBorrowedGuard = borrowed.replace('count > output.values.size', 'count > input.values.size')
    .replace('    output_values.add(0);\n    output_values.add(0);\n', '    output_values.add(0);\n');
  writeFileSync(source, wrongBorrowedGuard);
  assert.deepEqual(report(wrongBorrowedGuard, 2).filter(site => site.result === 'unresolved')
    .map(site => [site.receiver, site.access, site.length]), [['output.values', 'set', null]]);
  const rejectedBorrowed = bounds('require');
  assert.equal(rejectedBorrowed.status, 1);
  assert.equal(rejectedBorrowed.stdout.length, 0);
  assert.match(rejectedBorrowed.stderr.toString(), /output\.values.*0 <= index < output\.values\.size/);
  for (const opt of ['-O0', '-O2']) {
    assert.equal(guest(successful(run(compiler, source)), opt).signal, 'SIGABRT');
  }

  const alias = borrowed.replace('rt borrow input, rt mut borrow output', 'rt borrow input, rt mut borrow input');
  writeFileSync(source, alias);
  for (const result of [run(compiler, source), bounds('require')]) {
    assert.equal(result.status, 1);
    assert.equal(result.stdout.length, 0);
    assert.match(result.stderr.toString(), /loan|borrow|alias/i);
  }
  console.log('LLVM borrowed copy_prefix: sixteen required-build guests, two wrong-guard traps, exclusive-loan control');

  const read = (index) => borrowed.replace(
    '    return copied == 99 ? 99 : output.values.get(0) + output.values.get(1);',
    '    return read_one(rt borrow input, ' + index + ');');
  for (const [index, status] of [[-1, 99], [1, 23], [2, 99]]) {
    const text = read(index);
    writeFileSync(source, text);
    const [site] = report(text, 1, 'read_one');
    assert.equal(site.receiver, 'input.values');
    assert.equal(site.length_guard, true);
    assert.equal(site.result, 'proved');
    assert.equal(guest(successful(bounds('require', 'read_one')), '-O2').status, status);
  }
  const inclusiveRead = read(2).replace('index < input.values.size', 'index <= input.values.size');
  writeFileSync(source, inclusiveRead);
  assert.equal(report(inclusiveRead, 1, 'read_one')[0].result, 'unresolved');
  const refusedRead = bounds('require', 'read_one');
  assert.equal(refusedRead.status, 1);
  assert.equal(refusedRead.stdout.length, 0);
  assert.equal(guest(successful(run(compiler, source)), '-O2').signal, 'SIGABRT');
  console.log('LLVM borrowed read_one: three required-build guests, one inclusive-bound trap');
} finally {
  rmSync(dir, { recursive: true });
}
