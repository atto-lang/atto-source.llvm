// node initialized_reads.mjs <initialized-reads-v1.json> <attoc> <atto-llvm>
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {spawnSync} from 'node:child_process';
import {existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const [, , fixture, wasm, native] = process.argv;
assert.equal(process.argv.length, 5);
const bytes = readFileSync(fixture);
assert.equal(createHash('sha256').update(bytes).digest('hex'),
  'c02e5183b4b03c44a67f97f73d475f906fdc1ed8e227ecfb7a8cfe20349b6da5');
const dir = mkdtempSync(join(tmpdir(), 'atto-reads-'));
const run = (bin, args) => {
  const r = spawnSync(bin, args, {encoding:'utf8', timeout:15000});
  assert.ifError(r.error);
  assert.equal(r.signal, null, r.stderr);
  assert.ok(Number.isInteger(r.status));
  return r;
};
try {
  for (const {id, source, expect} of JSON.parse(bytes)) {
    const input = join(dir, id + '.atto');
    writeFileSync(input, source);
    for (const browser of [true, false]) {
      const out = join(dir, id + (browser ? '.wasm' : '.ll'));
      const r = run(browser ? wasm : native, [input, '-o', out, ...(browser ? [] : ['--emit-llvm'])]);
      if (expect === 'reject') {
        assert.notEqual(r.status, 0, id);
        assert.equal(existsSync(out), false, id);
        assert.match(r.stderr, browser ? /E_FIELD_INIT:/ : id === "escape" ? /E_BORROW:/ : /E_NATIVE_READONLY:/, id + r.stderr);
      } else {
        assert.equal(r.status, 0, id + r.stderr);
        if (browser) {
          const {instance} = await WebAssembly.instantiate(readFileSync(out), {});
          assert.equal(instance.exports.main(), BigInt(expect), id);
        } else {
          for (const opt of ['-O0', '-O2']) {
            const exe = out + opt;
            const compiled = run('clang', [opt, out, '-o', exe]);
            assert.equal(compiled.status, 0, compiled.stderr);
            assert.equal(run(exe, []).status, expect, id);
          }
        }
      }
    }
    console.log('PASS', id);
  }
} finally {
  rmSync(dir, {recursive:true, force:true});
}
