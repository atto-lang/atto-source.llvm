// node tests/virtual_named_corpus.mjs <owner attachment, empty shape, named, option or generic overload JSON>
// atto-lang/atto-platform-conformance@27fec7d868c5b43983606018a852c84f04c9c2b1
// Optionally set ATTO_STRUCT_CC=gcc for native execution and call-order traces.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { lstatSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { basename, join } from 'node:path';
import { runInNewContext } from 'node:vm';

const file = process.argv[2];
assert.ok(file && process.argv.length === 3 && lstatSync(file).isFile(), 'expected overload corpus');
const raw = readFileSync(file);
const hash = createHash('sha256').update(raw).digest('hex');
const pins = new Map([
    ['0fa040f4dd8ef00b28292557a0313c773bcf7b66d77e1eb2546f4987ff64ebb9', ['struct-owner-attachments-v1',9,6]],
    ['1b50aa41d42b6918147d11c55dd2ccb123725a8e02cd733dfaaa1ac581c81d35', ['struct-empty-shapes-v1',8,9]],
    ['c9f64440298c42154bc3e0ed5a88e01b589abfa898658b167f32b1c9b7e74ac9', ['struct-generic-overloads-v1',7,6]],
    ['6c4fb9f00e52b7322347efbadab8e489c51938b5957e0065bffa341a137def38', ['struct-named-overloads-v1',26,20]],
    ['90b92b44b17f5f00af1b1f35134c09004c5c25fb9ccf62ef2dac68cf90e0809e', ['struct-option-overloads-v1',17,7]],
]);
assert.ok(pins.has(hash), 'unexpected corpus digest');
const [name, positives, negatives] = pins.get(hash);
const {cases, profile} = JSON.parse(raw);
assert.equal(profile, name);
assert.equal(cases.length, positives+negatives);
assert.equal(new Set(cases.map(t => t.id)).size, cases.length);
const attoc = process.env.ATTOC || './target/debug/attoc';
const cc = process.env.ATTO_STRUCT_CC;
const reasons = new Map([
    ['field count', ['E_ARITY', /positional field count mismatch/]],
    ['field owner', ['E_TYPE', /positional field requires exact nominal owner/]],
    ['duplicate initialization', ['E_STRUCT_INIT', /duplicate whole-field initialization/]],
    ['missing initialization', ['E_STRUCT_INIT', /missing whole-field initialization|constructor leaves required fields uninitialized/]],
    ['unknown member owner', ['E_TYPE', /unknown attached struct owner/]],
    ['named omission payload', ['E_ARGUMENT_LABEL', /named omission payload/]],
    ['overlapping generic signature', ['E_DUPLICATE', /duplicate attached method signature/]],
    ['duplicate constructor', ['E_DUPLICATE', /duplicate struct constructor signature/]],
    ['binding nominal identity', ['E_TYPE', /exact nominal owner/]],
    ['uninferable type parameter', ['E_TYPE', /uninferable type parameter/]],
    ['argument type', ['E_TYPE', /argument type mismatch/]],
    ['missing argument', ['E_ARITY', /missing argument/]],
    ['duplicate argument', ['E_DUPLICATE', /duplicate argument/]],
    ['unknown label', ['E_ARGUMENT_LABEL', /unknown label/]],
    ['positional after named', ['E_SYNTAX', /positional after named/]],
    ['ambiguous overload', ['E_AMBIGUOUS', /ambiguous/]],
    ['inconsistent labels', ['E_ARGUMENT_LABEL', /inconsistent labels/]],
]);

function run(program, args, status = 0) {
    const r = spawnSync(program, args, {encoding:'utf8', timeout:30000, killSignal:'SIGKILL'});
    assert.ifError(r.error);
    assert.equal(r.signal, null, r.stderr);
    assert.equal(r.status, status, args.join(' ') + ': ' + r.stderr);
    assert.equal(r.stdout, '');
    return r.stderr.trimEnd();
}

const work = mkdtempSync(join(tmpdir(), 'atto-named-'));
function wasm({id, source, expect, result, reason}) {
    assert.match(id, /^[a-z-]+$/);
    const input = join(work, id + '.atto');
    const output = join(work, id + '.wasm');
    writeFileSync(input, source, {flag:'wx'});
    const stderr = run(attoc, [input, '-o', output], expect === 'reject' ? 1 : 0);
    if (expect === 'reject') {
        assert.throws(() => lstatSync(output), {code:'ENOENT'}, id);
        assert.ok(stderr.startsWith(input + ':'), stderr);
        const d = stderr.slice(input.length + 1).match(/^\d+:\d+: (E_[A-Z_]+): (.+)$/);
        const [code, message] = reasons.get(reason);
        assert.equal(d?.[1], code, id + ': ' + stderr);
        assert.match(d[2], message, id);
        return;
    }
    const module = new WebAssembly.Module(readFileSync(output));
    assert.deepEqual(WebAssembly.Module.imports(module), [], id);
    const {main, panic_code} = new WebAssembly.Instance(module).exports;
    const execute = () => runInNewContext('main()', {main}, {timeout:5000});
    if (expect === 'overflow') {
        assert.throws(execute, e => e.name === 'RuntimeError', id);
        assert.equal(panic_code.value, 1, id);
    } else {
        assert.equal(expect, 'return');
        assert.equal(execute(), BigInt(result), id);
        assert.equal(panic_code.value, 0, id);
    }
    return input;
}

// With instrumentation, the compiler records entry into each arithmetic
// helper. Distinct add/sub marker expressions expose duplicate, elided or
// reordered evaluations even when a callee ignores its second parameter.
function native(input, expected, trace = false) {
    const source = input + '.c';
    run(attoc, ['--emit=struct-native-c', input, '-o', source]);
    const harness = input + '-host.c';
    writeFileSync(harness, `#include <stdlib.h>
#include "${basename(input)}.c"
_Noreturn void atto_panic(int32_t code) { (void)code; abort(); }
static unsigned calls = 0;
${trace ? `__attribute__((no_instrument_function))
void __cyg_profile_func_enter(void *f, void *caller) {
    (void)caller;
    if (f == (void*)add64 || f == (void*)sub64) {
        if (calls >= 2 || f != (calls ? (void*)sub64 : (void*)add64)) abort();
        ++calls;
    }
}
__attribute__((no_instrument_function))
void __cyg_profile_func_exit(void *f, void *caller) { (void)f; (void)caller; }` : ''}
int main(void) { return atto_guest_main() == ${expected}LL && calls == ${trace ? 2 : 0} ? 0 : 1; }
`, {flag:'wx'});
    for (const opt of trace ? ['-O0','-O2'] : ['-O2']) {
        const binary = input + opt;
        run(cc, ['-std=gnu11', opt, ...(trace ? ['-finstrument-functions','-fno-inline'] : []),
            harness, '-o', binary]);
        run(binary, []);
    }
}

try {
    // An explicit hole consumes its source position but supplies no value.
    const ctor = 'constructor(int x? ??= 40,int y){self.n=x+y;}';
    const method = 'mtd pick(int x? ??= 40,int y):int{return x+y;}';
    const guest = (members, args, result='a.n', prelude='') =>
        'define struct A {int n;} with {' + members + '} fnc main():int{' +
        prelude + 'const A a=A::make(' + args + ');return ' + result + ';}';
    const successes = [
        ['ctor', guest(ctor, 'omit,2')],
        ['underscore', guest(ctor, '_,y:2')],
        ['method', guest(ctor+method, '0,0', 'a.pick(_,2)')],
        ['generic', guest(ctor+'mtd pick<T>(int x? ??= 40,T y):int{return x+2;}', '0,0', 'a.pick(omit,true)')],
        ['delegate', guest(ctor+'constructor(){constructor(_,2);}', '')],
        ['formal', guest(ctor+'constructor(int omit){constructor(omit,1);}', '41')],
        ['local', guest(ctor, 'omit,1', 'a.n', 'const int omit=41;')],
        ['trailing', guest('constructor(int x){self.n=0;}constructor(int x,int y? ??= 2){self.n=x+y;}', '40,_')],
        ['method-trailing', guest(ctor+'mtd f(int x):int{return 0;}mtd f(int x,int y? ??= 2):int{return x+y;}', '1,1', 'a.f(40,omit)')],
    ];
    for (const [id,source] of successes) {
        const input = wasm({id:'hole-'+id, source, expect:'return', result:42});
        if (cc) native(input, 42);
    }
    const rejections = [
        ['required', guest(ctor,'40,_'), 'missing argument'],
        ['too-wide', guest(ctor,'40,2,_'), 'missing argument'],
        ['duplicate', guest(ctor,'_,x:4,y:2'), 'duplicate argument'],
        ['named', guest(ctor,'x:omit,y:2'), 'named omission payload'],
        ['ambiguous', guest(ctor+'constructor(bool x? ??= true,int y){self.n=y;}','_,2'), 'ambiguous overload'],
        ['method-required', guest(ctor+method,'1,1','a.pick(40,omit)'), 'missing argument'],
    ];
    for (const [id,source,reason] of rejections)
        wasm({id:'hole-'+id, source, expect:'reject', reason});
    wasm({id:'hole-unused-trap', source:guest('constructor(int x? ??= 1, int y){self.n=x;}', '_,9223372036854775807+1'), expect:'overflow'});
    console.log('PASS explicit omissions', successes.length, 'results,', rejections.length, 'diagnostics and one trap');
    if (profile === 'struct-option-overloads-v1') {
        const mixed = 'constructor(int x){self.n=3;} constructor(int? x){self.n=39;}';
        const pair = 'constructor() {self.n=0;} mtd check(int? x? ?= 7 ??= None, bool? y):bool{' +
            'return (x == Some(7)) && (y == Some(false));}';
        const mutate = args => `define struct A {int n;} with {
            constructor(){self.n=40;}
            mut mtd set(int? x? ?= 7 ??= None, bool? y):void{
                self.n=0;
                self.n=((x is omitted) && (x==None) && (y==Some(false))) ? 42 :
                    (((x==Some(7)) && (y==Some(true))) ? 42 :
                    (((x==Some(40)) && (y==None)) ? 42 : 0));
            }
            mut mtd set(int x, bool y):void{self.n=y ? x : 0;}
        } fnc main():int{val A a=A::make();a.set(${args});return a.n;}`;
        const nested = args => `define struct P {int left; int right;}
            define struct A {P p;int n;} with {
                constructor(P p, int? x? ?= 7 ??= None){
                    self.p=p;
                    self.n=(x is omitted) ? 2 : ((x==Some(7)) ? 3 : 4);
                }
            } fnc main():int{const P p=P::make{20,20};const A a=A::make(${args});
                return a.p.left+a.p.right+a.n;}`;
        const delegate = (args, check) => guest(
            'constructor(){constructor(40);} constructor(int x){constructor('+args+');}' +
            'constructor(int? x? ?= 7 ??= None,int y){self.n=('+check+') ? y+2 : 0;}','');
        const probes = [
            ['delegate-some',delegate('y:x,x:Some(x)','x==Some(40)')],
            ['delegate-none',delegate('None,x','(x==Some(7)) && !(x is omitted)')],
            ['delegate-hole',delegate('_,x','(x==None) && (x is omitted)')],
            ['delegate-named',delegate('y:x','x is omitted')],
            ['mut-snapshot',mutate('y:None,x:Some(a.n)')],
            ['mut-absent',mutate('_,Some(false)')],
            ['mut-default',mutate('None,Some(true)')],
            ['mut-scalar',mutate('42,true')],
            ['nested-absent',nested('p')],
            ['nested-none',nested('x:None,p:P::make{20,19}')],
            ['nested-some',nested('P::make{20,18},Some(9)')],
            ['mixed',guest(mixed,'Some(0)','a.n+3')],
            ['plain',guest(mixed,'0','a.n+39')],
            ['signed',guest('constructor(int? x? ??= -9223372036854775808){if(x==Some(-9223372036854775808)){self.n=42;}else{self.n=0;}}','')],
            ['required',guest('constructor(int? x ?= 42){if(x==Some(42)){self.n=42;}else{self.n=0;}}','None')],
            ['method',guest(pair,'','a.check(y:Some(false),x:None) ? 42 : 0')],
            ['absent',guest(pair,'','a.check(y:Some(false)) ? 0 : 42')],
            ['priority',guest('constructor(int? x){self.n=42;}constructor(bool? x,int y? ??= 0){self.n=0;}','None')],
        ];
        for (const [id,source] of probes) {
            const input = wasm({id:'option-extra-'+id, source,expect:'return',result:42});
            if (cc) native(input,42);
        }
        wasm({id:'option-mut-trap',source:mutate('Some(9223372036854775807+1),None'),expect:'overflow'});
        wasm({id:'option-payload-trap',source:guest(mixed,'Some(9223372036854775807+1)'),expect:'overflow'});
        console.log('PASS additional Option cases', probes.length, 'results and two traps');
    }
    let returned = 0, rejected = 0;
    for (const test of cases) {
        const input = wasm(test);
        if (test.expect === 'reject') rejected++;
        else {
            returned++;
            if (cc) native(input, test.result);
        }
    }
    assert.deepEqual([returned, rejected], [positives, negatives]);
    for (const method of [false, true]) {
        const base = method ? 'method' : 'ctor';
        const make = first => {
            const args = 'y: ' + first + ', x: 43 - 1';
            const body = method
                ? 'constructor() { self.n = 0; } mtd pick(int x, int y): int { return x; }'
                : 'constructor(int x, int y) { self.n = x; }';
            const call = method ? 'A::make(); return a.pick(' + args + ')' : 'A::make(' + args + '); return a.n';
            return 'define struct A { int n; } with { ' + body + ' } fnc main(): int { const A a = ' + call + '; }';
        };
        wasm({id:base+'-unused-trap', source:make('9223372036854775807 + 1'), expect:'overflow'});
        const input = wasm({id:base+'-order', source:make('4 + 9'), expect:'return', result:42});
        if (cc) native(input, 42, true);
    }
    console.log('PASS', profile, returned, 'Wasm results,', rejected, 'diagnostic checks, 4 evaluation probes');
    if (cc) console.log('PASS', returned, 'native results and 4 lexical order traces');
} finally {
    rmSync(work, {recursive:true, force:true});
}
