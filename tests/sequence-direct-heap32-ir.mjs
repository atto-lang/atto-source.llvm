// Explicit compiler-owned closed-profile IR mode. No test rewriting.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
import {createHash} from 'node:crypto';
const [compilerArg,fixturesArg,carrierArg,includeArg]=process.argv.slice(2);
assert.ok(compilerArg&&fixturesArg&&carrierArg&&includeArg);
const compiler=resolve(compilerArg),root=resolve(fixturesArg),carrier=resolve(carrierArg),include=resolve(includeArg);
const manifest=JSON.parse(readFileSync(join(root,'manifest.json'),'utf8'));
assert.equal(manifest.cases.length,12);
const dir=mkdtempSync(join(tmpdir(),'atto-guest-heap32-'));
const run=(cmd,args)=>{const r=spawnSync(cmd,args,{encoding:'utf8',timeout:60000,maxBuffer:1048576});assert.ifError(r.error);assert.equal(r.signal,null);return r;};
const ok=(cmd,args)=>{const r=run(cmd,args);assert.equal(r.status,0,cmd+': '+r.stderr);return r;};
const sha=b=>createHash('sha256').update(b).digest('hex');
const inputs=[...Array.from({length:41},(_,i)=>BigInt(i-20)),-9223372036854775808n,-4294967296n,-2147483649n,-256n,255n,256n,2147483648n,4294967296n,9223372036854775807n];
function expected(id,i){
 if(id==='array-write-frame'&&i>=0n&&i<3n){const a=[11,22,33];a[Number(i)]=42;return {status:0,stdout:[a[0],42,a[2]].join('\n')+'\n'};}
 if(id==='tuple-dynamic-read'&&i>=0n&&i<2n)return {status:0,stdout:[11,42][Number(i)]+'\n'};
 return {status:10,stdout:''};
}
let closed=0,external=0,exhaustion=0,admission=0;
try{
 for(const c of manifest.cases){
  assert.match(c.id,/^[a-z0-9-]+$/);assert.equal(c.path,c.id+'.atto');
  const file=join(root,c.path),bytes=readFileSync(file);
  assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),c.blob);
  const src=join(dir,c.id+'.ll'),hs=join(dir,c.id+'-heap.ll');
  ok(compiler,[file,'-o',src,'--emit-llvm']);
  ok(compiler,[file,'-o',hs,'--emit-llvm','--sequence-heap32-ir-v1']);
  const original=readFileSync(src,'utf8'),heap=readFileSync(hs,'utf8');
  assert.ok(original.includes('alloca i64')&&!original.includes('atto_sequence_heap32'));
  assert.ok(!heap.includes('alloca i64')&&heap.includes('@atto_sequence_heap32_acquire'));
  assert.equal(heap.split('call void @atto_sequence_heap32_release').length,3);
  if(c.id==='array-write-frame'){
   for(const flags of [['--sequence-heap32-ir-v1'],['--emit-llvm','--sequence-heap32-ir-v1','--freestanding-core'],['--emit-llvm','--sequence-heap32-ir-v1','--effect-check=no-alloc'],['--emit-llvm','--sequence-heap32-ir-v1','--sequence-heap32-ir-v1']]){
    const denied=join(dir,'denied.ll');writeFileSync(denied,'preserve');
    const g=run(compiler,[file,'-o',denied,...flags]);assert.notEqual(g.status,0);assert.equal(readFileSync(denied,'utf8'),'preserve');admission++;
   }
  }
  // Closed guest tests call the original selector value from the verified
  // emitted selector, not a reimplementation of the source parser.
  const sel=original.match(/define internal i64 @seq_selector\(\) \{\nentry:\n  ret i64 (-?\d+)\n\}/);assert.ok(sel);
  for(const opt of ['-O0','-O2']){
   for(const [mode,ir] of [['stack',original],['heap32',heap]]){
    const p=join(dir,c.id+'-'+mode+opt),ll=p+'.ll',obj=p+'.o',exe=p+'.elf';writeFileSync(ll,ir);
    ok('clang',['-x','ir',opt,'-c',ll,'-o',obj]);
    ok('objcopy',['--redefine-sym','main=atto_fixture_closed_main',obj]);
    ok('clang++',['-std=c++17',opt,'-I'+include,carrier,obj,'-o',exe]);
    assert.equal(readFileSync(exe).subarray(0,4).toString('hex'),'7f454c46');
    const g=run(exe,[sel[1]]);assert.equal(g.stderr,'');
    if(c.expected.kind==='stdout'){assert.equal(g.status,0);assert.equal(g.stdout,c.expected.value);}
    else{assert.equal(g.status,10);assert.equal(g.stdout,c.expected.stdoutBeforeFailure);}
    closed++;
    if(mode==='heap32'){const e=run(exe,[sel[1],'exhausted']);assert.equal(e.status,12);assert.equal(e.stdout,'');assert.equal(e.stderr,'');exhaustion++;}
    if(c.expected.kind==='stdout')for(const i of inputs){const g=run(exe,[String(i)]),want=expected(c.id,i);assert.equal(g.stderr,'');assert.deepEqual({status:g.status,stdout:g.stdout},want);external++;}
    console.log(JSON.stringify({id:c.id,mode,opt,elf_sha256:sha(readFileSync(exe)),status:g.status}));
   }
  }
 }
 const ordinary=join(dir,'ordinary.atto');writeFileSync(ordinary,'pub fnc main(): int { return 0; }');
 const denied=join(dir,'unsupported.ll');writeFileSync(denied,'preserve');
 assert.notEqual(run(compiler,[ordinary,'-o',denied,'--emit-llvm','--sequence-heap32-ir-v1']).status,0);
 assert.equal(readFileSync(denied,'utf8'),'preserve');admission++;
 assert.deepEqual([closed,external,exhaustion,admission],[48,400,24,5]);
 console.log('SEQUENCE_DIRECT_HEAP32_IR_PASS closed=48 external=400 exhaustion=24 admission=5');
}finally{rmSync(dir,{recursive:true,force:true});}
