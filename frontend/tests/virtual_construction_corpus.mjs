// From frontend: node tests/virtual_construction_corpus.mjs <fixtures/virtual-construction-v1>
// Source: atto-platform-conformance 513e108b7c240b048d551d3e36360cab2769bc78.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { lstatSync, mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { runInNewContext } from 'node:vm';

const root = process.argv[2];
assert.ok(root && process.argv.length === 3, 'expected the virtual-construction-v1 fixture directory');
const attoc = process.env.ATTOC || './target/debug/attoc';
const suites = [
    ['', 20, 'ff263e9e7930f4140fea26d2a78810e983414023a82fd254671e1bd30d9908c9'],
    ['positional', 6, '253f11378b5b2531de6a7b7a52ef2b3f82f04e3aa15c0d9e4d9f548dc447076a'],
    ['overloads', 13, '5bb0dff63e164d6faffd94474046f5e0b21f8c293fd0b560cc1aa74f8124e336'],
];

// Never accept unsupported syntax or an unrelated diagnostic as overload evidence.
const reject = new Map([
    ['class-kind', 'E_TYPE'], ['class-arity', 'E_ARITY'], ['class-unknown', 'E_UNBOUND'],
    ['class-split', 'E_SEMICOLON'], ['class-bare', 'E_SYNTAX'], ['class-doubled', 'E_SYNTAX'],
    ['struct-kind', 'E_TYPE'], ['struct-arity', 'E_ARITY'], ['struct-type', 'E_TYPE'],
    ['struct-unknown', 'E_TYPE'], ['struct-split', 'E_SEMICOLON'], ['struct-bare', 'E_SYNTAX'],
    ['struct-doubled', 'E_SEMICOLON'], ['struct-incomplete', 'E_STRUCT_INIT'],
    ['missing', 'E_ARITY'], ['extra', 'E_ARITY'], ['types', 'E_TYPE'], ['no-fallback', 'E_ARITY'],
    ['tie', 'E_AMBIGUOUS'], ['method-tie', 'E_AMBIGUOUS'], ['duplicate', 'E_DUPLICATE'],
    ['delegate-tie', 'E_AMBIGUOUS'], ['delegate-cycle', 'E_STRUCT_INIT'],
]);

function readSuite([profile, count, pin]) {
    const dir = join(root, profile);
    assert.ok(lstatSync(dir).isDirectory(), dir);
    function read(name) {
        const file = join(dir, name);
        assert.ok(lstatSync(file).isFile(), file);
        return readFileSync(file);
    }
    const manifest = read('manifest.tsv');
    const digest = createHash('sha256').update(manifest);
    const cases = manifest.toString().trimEnd().split('\n').map(line => {
        const [name, expected, ...rest] = line.split('\t');
        assert.equal(rest.length, 0);
        assert.match(name, /^[a-z-]+\.atto$/);
        assert.match(expected, /^(?:reject|[0-9]+)$/);
        const source = read(name);
        digest.update(source);
        const id = name.slice(0, -5);
        assert.equal(reject.has(id), expected === 'reject', name);
        return { name, id, expected, source };
    });
    assert.equal(cases.length, count);
    assert.deepEqual(cases.map(c => c.name).sort(), readdirSync(dir).filter(n => n.endsWith('.atto')).sort());
    assert.equal(digest.digest('hex'), pin, dir);
    return cases;
}

// Compile only the in-memory snapshot that passed all three pins.
const cases = suites.flatMap(readSuite);
assert.equal(new Set(cases.map(c => c.id)).size, 39);
const work = mkdtempSync(join(tmpdir(), 'atto-construction-'));
const artifacts = new Map();
// Set ATTO_STRUCT_CC=gcc or clang to exercise the actual generated scalar C.
// This profile intentionally has no identity-class ABI.
const cc = process.env.ATTO_STRUCT_CC;
let nativeRuns = 0;
function checked(command, args) {
    const r = spawnSync(command, args, { timeout: 30000, killSignal: 'SIGKILL', encoding: 'utf8' });
    assert.ifError(r.error);
    assert.equal(r.signal, null, r.stderr);
    assert.equal(r.status, 0, command + ': ' + r.stderr);
    assert.equal(r.stdout, '');
}
function exerciseNative(input, id, expected) {
    const source = join(work, id + '.c');
    checked(attoc, ['--emit=struct-native-c', input, '-o', source]);
    const harness = join(work, id + '-main.c');
    writeFileSync(harness, `#include <stdint.h>
#include <stdlib.h>
extern int64_t atto_guest_main(void);
_Noreturn void atto_panic(int32_t code) { (void)code; abort(); }
int main(void) { return atto_guest_main() == ${expected}LL ? 0 : 1; }
`, {flag:'wx'});
    for (const level of ['-O1', '-O2']) {
        const exe = join(work, id + level);
        checked(cc, ['-std=gnu11', level, '-fsanitize=address,undefined',
            '-fno-sanitize-recover=all', '-no-pie', source, harness, '-o', exe]);
        checked(exe, []);
        nativeRuns++;
    }
}
try {
    for (const { name, id, expected, source } of cases) {
        const input = join(work, name);
        const output = join(work, id + '.wasm');
        writeFileSync(input, source, { flag: 'wx' });
        const result = spawnSync(attoc, [input, '-o', output], { timeout: 10000, killSignal: 'SIGKILL' });
        assert.ifError(result.error);
        assert.equal(result.signal, null, name);
        assert.equal(result.stdout.length, 0, name);
        const stderr = result.stderr.toString().trimEnd();
        if (expected === 'reject') {
            assert.equal(result.status, 1, name + ': ' + stderr);
            assert.throws(() => lstatSync(output), { code: 'ENOENT' }, name);
            assert.ok(stderr.startsWith(input + ':'), stderr);
            const diagnostic = stderr.slice(input.length + 1).match(/^\d+:\d+: (E_[A-Z_]+): (.+)$/);
            assert.equal(diagnostic?.[1], reject.get(id), name + ': ' + stderr);
            if (id === 'delegate-cycle') assert.match(diagnostic[2], /cycl/i);
            if (id === 'duplicate') assert.match(diagnostic[2], /constructor/i);
            continue;
        }
        assert.equal(result.status, 0, name + ': ' + stderr);
        const bytes = readFileSync(output);
        const module = new WebAssembly.Module(bytes);
        assert.deepEqual(WebAssembly.Module.imports(module), [], name);
        const { main, panic_code } = new WebAssembly.Instance(module).exports;
        assert.equal(runInNewContext('main()', { main }, { timeout: 5000 }), BigInt(expected), name);
        assert.equal(panic_code.value, 0, name);
        artifacts.set(id, bytes);
        if (cc && !id.startsWith('class-')) exerciseNative(input, id, expected);
    }
    assert.equal(artifacts.size, 16);
    assert.equal(reject.size, 23);
    assert.deepEqual(artifacts.get('class-zero'), artifacts.get('class-prefix'));
    assert.deepEqual(artifacts.get('struct-pair'), artifacts.get('struct-prefix'));
    if (cc) {
        assert.equal(nativeRuns, 28);
        console.log('PASS 14 scalar struct guests at O1 and O2 with ASan and UBSan');
    }
    console.log('PASS virtual construction: 16 Wasm executions, 23 diagnostic checks, 2 byte-identical prefix pairs');
} finally {
    rmSync(work, { recursive: true, force: true });
}
