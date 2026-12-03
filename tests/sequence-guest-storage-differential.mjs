// Test-only storage substitution, not a production lowering route.
// Accept only the exact bounded scalar emitter's fixed alloca declarations.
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
const once=(s,a,b)=>{assert.equal(s.split(a).length,2,'anchor '+a);return s.replace(a,b);};
function heapLower(ir){
 const entry='define hidden i32 @atto_sequence_run(i64 %selected) {\nentry:\n';
 const [prefix,rest]=ir.split(entry);assert.ok(prefix&&rest);assert.equal(ir.split(entry).length,2);
 const match=rest.match(/^(?:  %cell\d+ = alloca i64, align 8\n  store i64 -?\d+, ptr %cell\d+, align 8\n)+/);
 assert.ok(match);
 const cells=[...match[0].matchAll(/  %cell(\d+) = alloca i64, align 8\n  store i64 (-?\d+), ptr %cell(\d+), align 8\n/g)];
 assert.ok(cells.length>=1&&cells.length<=16);
 let init='';
 cells.forEach((m,i)=>{assert.equal(Number(m[1]),i);assert.equal(m[1],m[3]);init+='  %cell'+i+' = getelementptr i8, ptr %heap, i64 '+(i*8)+'\n  store i64 '+m[2]+', ptr %cell'+i+', align 8\n';});
 let tail=rest.slice(match[0].length);
 assert.ok(!tail.includes('alloca'));
 tail=once(tail,'  ret i32 0\nindex_denied:\n  ret i32 10\n}', '  call void @atto_test_heap32_release(ptr %heap)\n  ret i32 0\nindex_denied:\n  call void @atto_test_heap32_release(ptr %heap)\n  ret i32 10\n}');
 return prefix+'declare ptr @atto_test_heap32_acquire(i64)\ndeclare void @atto_test_heap32_release(ptr)\n'+entry+'  %heap = call ptr @atto_test_heap32_acquire(i64 '+(cells.length*8)+')\n  %missing = icmp eq ptr %heap, null\n  br i1 %missing, label %heap_denied, label %heap_init\nheap_denied:\n  ret i32 12\nheap_init:\n'+init+tail;
}
const inputs=[...Array.from({length:41},(_,i)=>BigInt(i-20)),-9223372036854775808n,-4294967296n,-2147483649n,-256n,255n,256n,2147483648n,4294967296n,9223372036854775807n];
function expected(id,i){
 if(id==='array-write-frame'&&i>=0n&&i<3n){const a=[11,22,33];a[Number(i)]=42;return {status:0,stdout:[a[0],42,a[2]].join('\n')+'\n'};}
 if(id==='tuple-dynamic-read'&&i>=0n&&i<2n)return {status:0,stdout:[11,42][Number(i)]+'\n'};
 return {status:10,stdout:''};
}
let closed=0,external=0;
try{
 for(const c of manifest.cases){
  assert.match(c.id,/^[a-z0-9-]+$/);assert.equal(c.path,c.id+'.atto');
  const file=join(root,c.path),bytes=readFileSync(file);
  assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),c.blob);
  const src=join(dir,c.id+'.ll');ok(compiler,[file,'-o',src,'--emit-llvm']);const original=readFileSync(src,'utf8'),heap=heapLower(original);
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
    if(c.expected.kind==='stdout')for(const i of inputs){const g=run(exe,[String(i)]),want=expected(c.id,i);assert.equal(g.stderr,'');assert.deepEqual({status:g.status,stdout:g.stdout},want);external++;}
    console.log(JSON.stringify({id:c.id,mode,opt,elf_sha256:sha(readFileSync(exe)),status:g.status}));
   }
  }
 }
 assert.deepEqual([closed,external],[48,400]);
 console.log('SEQUENCE_GUEST_STORAGE_DIFFERENTIAL_PASS closed=48 external=400 production_lowering=false');
}finally{rmSync(dir,{recursive:true,force:true});}
