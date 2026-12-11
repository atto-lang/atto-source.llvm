// Native execution counterpart to checked_i32_production_admission.cpp.
// Independent BigInt concrete oracle; no JIT, no i64 guest substitution.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {createHash} from 'node:crypto';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const compiler=resolve(process.argv[2]??'build/oreslang-llvmc');
const clang=process.argv[3]??'clang';
const raw=readFileSync(new URL('./fixtures/checked-i32-guard-boundary-matrix-v1.json',import.meta.url));
assert.equal(createHash('sha1').update('blob '+raw.length+'\0').update(raw).digest('hex'),'55976da3e81412321747a07e8318585d3fa3c340');
const m=JSON.parse(raw);
assert.equal(m.cases.length,12);assert.equal(m.vectors.length,15);
const inputs=m.vectors.map(BigInt);
const cases=m.cases;
const dir=mkdtempSync(join(tmpdir(),'atto-i32-guard-'));
function run(exe,args){const r=spawnSync(exe,args,{encoding:'utf8',timeout:30000});assert.ifError(r.error);return r;}
function ok(r,label){assert.equal(r.signal,null,label);assert.equal(r.status,0,label+' '+r.stderr);return r;}
const observer=join(dir,'observer.c');
writeFileSync(observer,`#include <stdint.h>
#include <inttypes.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
extern int32_t atto_guard_guest(int32_t);
int main(int argc,char**argv){
  if(argc!=2)return 65;
  char* end;errno=0;intmax_t n=strtoimax(argv[1],&end,10);
  if(errno||*end||n<INT32_MIN||n>INT32_MAX)return 65;
  printf("%" PRId32 "\\n",atto_guard_guest((int32_t)n));return 0;
}
`);
let values=0,traps=0,denials=0,modules=0;
try{
 for(const c of cases){
  const id=c.id,staticSafe=c.staticAdmission==='ADMIT';
  assert.equal(c.expected.length,inputs.length);
  assert.match(id,/^[a-z0-9-]+$/);
  const src=join(dir,id+'.atto');writeFileSync(src,c.source);
  for(const [mode,flag] of [['runtime','--experimental-checked-i32-v1'],['static','--experimental-static-checked-i32-v1']]){
   const r=run(compiler,[flag,src]),label=id+' '+mode;
   if(mode==='static'&&!staticSafe){
    assert.equal(r.signal,null,label);assert.equal(r.status,1,label);
    assert.equal(r.stdout,'',label);assert.match(r.stderr,/E_CHECKED_I32_UNPROVEN/,label);denials++;continue;
   }
   const ir=ok(r,label).stdout;
   assert.match(ir,/^define\s+[^\n@]*\bi32\s+@main\(i32\b/m,label);
   const file=join(dir,id+mode+'.ll');writeFileSync(file,ir);modules++;
   for(const opt of ['-O0','-O2']){
    const obj=join(dir,'guest.o'),renamed=join(dir,'renamed.o'),exe=join(dir,'guest');
    ok(run(clang,[opt,'-Wno-override-module','-x','ir','-c',file,'-o',obj]),label+' compile');
    ok(run('objcopy',['--redefine-sym','main=atto_guard_guest',obj,renamed]),label+' rename');
    ok(run(clang,['-std=c11','-Wall','-Wextra','-Werror',observer,renamed,'-o',exe]),label+' link');
    for(const [i,x] of inputs.entries()){
     const expected=c.expected[i]==='CHECKED_OVERFLOW'?null:BigInt(c.expected[i]),actual=run(exe,[String(x)]),at=label+' '+opt+' '+x;
     if(expected===null){assert.equal(mode,'runtime',at);assert.equal(actual.signal,'SIGILL',at);assert.equal(actual.stdout,'',at);traps++;}
     else {ok(actual,at);assert.equal(actual.stderr,'',at);assert.equal(actual.stdout,String(expected)+'\n',at);values++;}
    }
   }
  }
 }
 assert.equal(modules,22);assert.equal(denials,2);assert.equal(traps,6);assert.equal(values,654);
 console.log('LLVM_I32_NATIVE_GUARDS_PASS modules='+modules+' values='+values+' traps='+traps+' static_denials='+denials);
}finally{rmSync(dir,{recursive:true,force:true});}
