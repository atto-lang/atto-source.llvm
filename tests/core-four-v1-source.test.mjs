// Source-level shape checks and signed-i64 BigInt algorithm oracle.
// NOT compiled AttoLang guest, parser, borrow-checker, or CI evidence.
import test from 'node:test';
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
const read=path=>readFileSync(new URL(path,import.meta.url),'utf8');
const MIN=-(1n<<63n), MAX=(1n<<63n)-1n;
const MASK=(1n<<64n)-1n, wrap=n=>BigInt.asIntN(64,n);
const range=read('../core/range.atto');
const cell=read('../stdlib/core/cell.atto');
const num=read('../stdlib/core/num.atto');
const contracts=read('../stdlib/alloc/contracts.atto');
const manifest=JSON.parse(read('../contracts/core-four-v1.json'));
function add(a,b) {
  if(b>0n && a>MAX-b) return MIN+(a-(MAX-b)-1n);
  if(b<0n && a<MIN-b) return MAX+b-(MIN-a)+1n;
  return a+b;
}
function sub(a,b) {
  if(b<0n && a>MAX+b) return MIN+a-(MAX+b)-1n;
  if(b>0n && a<MIN+b) return MAX+a-(MIN+b)+1n;
  return a-b;
}
function mul(a,b) {
  if(b===MIN) return (a%2n)!==0n?MIN:0n;
  let factor=b, negative=false;
  if(factor<0n) {factor=-factor;negative=true;}
  let product=0n,term=a;
  for(let i=0;i<63;i++) {
    if(factor%2n!==0n) product=add(product,term);
    factor=factor/2n;term=add(term,term);
  }
  if(negative) return sub(0n,product);
  return product;
}
function canMul(a,b) {
  if(a===0n||b===0n) return true;
  if(a>0n) return b>0n ? a<=MAX/b : b>=MIN/a;
  return b>0n ? a>=MIN/b : a>=MAX/b;
}
test('four Atto module sources exist, without host language fallback',()=>{
  assert.equal(manifest.schema,'attolang.core-four.v1');
  assert.match(manifest.status,/NOT_GUEST_VERIFIED/);
  for(const [name,source] of Object.entries({range,cell,num,contracts})) {
    assert.match(source,new RegExp('define module '+name+' as'));
    assert.doesNotMatch(source,/\b(?:import java|extern "C"|unsafe_host|native_binding)\b/i);
  }
  assert.match(read('../tests/fixtures/core-four-v1/smoke.atto'),/return 42;/);
  assert.match(read('../tests/fixtures/core-four-v1/contract-failure.atto'),/contracts\.requires\(false,/);
});
test('borrow admission saturates and never claims compiler-enforced Cell',()=>{
  assert.match(cell,/state >= 0 && state < 9223372036854775807/);
  assert.match(cell,/state == 0/);
  assert.match(cell,/state != -1/);
  assert.match(cell,/Result<int, String>/);
  assert.match(manifest.cell.scope,/POLICY_ONLY/);
  for (const name of [
    'is_valid_state', 'may_owner_read', 'may_owner_write',
    'may_move_owner', 'may_suspend_unpinned'
  ]) assert.match(cell, new RegExp('pub fnc '+name+'\\(int state\\): bool'));
  assert.match(cell,/return state >= -1/);
  assert.match(cell,/return state >= 0/);
  assert.ok((cell.match(/return state == 0;/g) || []).length >= 4);
  assert.match(read('../tests/fixtures/core-four-v1/smoke.atto'),/cell\.may_suspend_unpinned\(1\)/);
  for (const name of ['borrow-use-after-take','borrow-escape']) {
    const source=read('../tests/fixtures/core-four-v1/'+name+'.atto');
    assert.match(source,/import module cell from "core\/cell"/);
    assert.match(source,name==='borrow-escape'?/borrow!|rt borrow/:/take!|rt take/);
  }
});
test('contract failure and range endpoint guards have required source shape',()=>{
  for(const f of ['requires','ensures','invariant'])
    assert.match(contracts,new RegExp('pub fnc '+f+'\\(bool condition, String message\\): void'));
  assert.equal((contracts.match(/throw! new Error\(message\);/g) || []).length,4);
  assert.doesNotMatch(contracts,/\brt\s+fail\b/);
  assert.match(range,/current > 9223372036854775807 - step/);
  assert.match(range,/current < -9223372036854775808 \+ step/);
  assert.match(range,/start <= value && value < limit/);
  assert.match(range,/start <= value && value <= limit/);
  assert.match(num,/pub fnc checked_add/);
  assert.match(num,/pub fnc checked_div_trunc/);
  assert.match(num,/pub fnc wrapping_mul/);
});
test('source-modeled i64 operations agree with independent exact BigInt oracle',()=>{
  const boundary=[MIN,MIN+1n,-(1n<<62n),-3n,-1n,0n,1n,3n,1n<<62n,MAX-1n,MAX];
  const pairs=boundary.flatMap(a=>boundary.map(b=>[a,b]));
  let state=0x61fd9c871aba013dn;
  const next=()=>{
    state^=(state<<13n)&MASK;
    state^=state>>7n;
    state^=(state<<17n)&MASK;
    state&=MASK;
    return wrap(state);
  };
  for(let k=0;k<10000;k++)pairs.push([next(),next()]);
  for(const [a,b] of pairs) {
    assert.equal(add(a,b),wrap(a+b),'wrapping_add '+a+','+b);
    assert.equal(sub(a,b),wrap(a-b),'wrapping_sub '+a+','+b);
    assert.equal(mul(a,b),wrap(a*b),'wrapping_mul '+a+','+b);
    assert.equal(canMul(a,b),a*b>=MIN&&a*b<=MAX,'can_mul '+a+','+b);
    const mayAdd=!(b>0n&&a>MAX-b)&&!(b<0n&&a<MIN-b);
    const maySub=!(b<0n&&a>MAX+b)&&!(b>0n&&a<MIN+b);
    assert.equal(mayAdd,a+b>=MIN&&a+b<=MAX);
    assert.equal(maySub,a-b>=MIN&&a-b<=MAX);
  }
});
test('guest runner fails closed without configured real compiler',()=>{
  const env={...process.env,ATTO_CORE_FOUR_LANE:'llvm-native'};
  for(const key of Object.keys(env))
    if(key.startsWith('ATTO_CORE_FOUR_') && key!=='ATTO_CORE_FOUR_LANE')delete env[key];
  const r=spawnSync(process.execPath,
    [new URL('../scripts/run-core-four-guest.mjs',import.meta.url).pathname],
    {env,encoding:'utf8',timeout:10000});
  assert.equal(r.status,1);
  const report=JSON.parse(r.stdout);
  assert.equal(report.certified_guest_passes,0);
  assert.equal(report.passed,0);
  assert.ok(report.failed>0);
});

test('the four modules are registered library units',()=>{
  const libraries=read('../stdlib/LIBRARIES.txt');
  assert.match(libraries,/^core\s+range\s+core\/range\.atto\s+any$/m);
  assert.match(libraries,/^core\s+cell\s+stdlib\/core\/cell\.atto\s+any$/m);
  assert.match(libraries,/^core\s+num\s+stdlib\/core\/num\.atto\s+any$/m);
  assert.match(libraries,/^alloc\s+contracts\s+stdlib\/alloc\/contracts\.atto\s+any$/m);
  assert.doesNotMatch(libraries,/ores\./);
  for(const fixture of ['smoke.atto','contract-failure.atto']) {
    const src=read('../tests/fixtures/core-four-v1/'+fixture);
    assert.doesNotMatch(src,/"std\/core\//);
  }
});

test('the failing guest must print its message and may end only by a status or a trap',()=>{
  const message='echo "uncaught Error: core-four-v1: precondition failed" >&2';
  const run=(smoke,failure)=>{
    const env={...process.env,ATTO_CORE_FOUR_LANE:'stand-in',
      ATTO_CORE_FOUR_COMPILE_ARGV_JSON:'["cp","{source}","{artifact}"]',
      ATTO_CORE_FOUR_RUN_ARGV_JSON:JSON.stringify(['sh','-c',
        'case $0 in *smoke*) '+smoke+';; *) '+failure+';; esac','{artifact}'])};
    const r=spawnSync(process.execPath,
      [new URL('../scripts/run-core-four-guest.mjs',import.meta.url).pathname],
      {env,encoding:'utf8',timeout:20000});
    return JSON.parse(r.stdout).passed;
  };
  for(const end of ['exit 1','kill -ILL $$','kill -TRAP $$'])
    assert.equal(run('exit 42',message+'; '+end),2,end);
  for(const failure of [message+'; exit 0',message+'; exit 42',message+'; kill -SEGV $$',message+'; kill -KILL $$','kill -ILL $$','exit 1'])
    assert.equal(run('exit 42',failure),1,failure);
  assert.equal(run('kill -TRAP $$',message+'; exit 1'),1,'the smoke guest must not trap');
});
