// Execute the shared, source-only checked-i32 matrix with the actual LLVM compiler.
// A host oracle or a synthetic compiler is not an Atto guest receipt.
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {fileURLToPath} from 'node:url';
export const manifestBlob='55976da3e81412321747a07e8318585d3fa3c340';
const lo=-2147483648,hi=2147483647;
const isI32=x=>Number.isInteger(x)&&x>=lo&&x<=hi;
export function loadMatrix(bytes){
 const blob=createHash('sha1').update(`blob ${bytes.length}\0`).update(bytes).digest('hex');
 assert.equal(blob,manifestBlob,'shared fixture blob mismatch');
 const m=JSON.parse(bytes.toString('utf8'));
 assert.equal(m.schema,'atto.checked-i32.guard-boundary-matrix.v1');
 assert.equal(m.status,'SOURCE_ONLY_UNATTESTED');
 assert.equal(m.vectors.length,15);
 assert.equal(new Set(m.vectors).size,15);
 assert.ok(m.vectors.every(isI32));
 assert.equal(m.cases.length,12);
 assert.equal(new Set(m.cases.map(c=>c.id)).size,12);
 let runtimeValues=0,runtimeTraps=0,staticValues=0,staticDenials=0;
 for(const c of m.cases){
  assert.match(c.id,/^[a-z][a-z0-9-]+$/);
  assert.equal(typeof c.source,'string');
  assert.equal(c.expected.length,m.vectors.length);
  assert.ok(c.expected.every(x=>isI32(x)||x==='CHECKED_OVERFLOW'));
  const traps=c.expected.filter(x=>x==='CHECKED_OVERFLOW').length;
  runtimeTraps+=traps;runtimeValues+=c.expected.length-traps;
  if(c.staticAdmission==='ADMIT') {assert.equal(traps,0);staticValues+=c.expected.length;}
  else {assert.equal(c.staticAdmission,'E_CHECKED_I32_UNPROVEN');assert.ok(traps>0);staticDenials++;}
 }
 assert.deepEqual([runtimeValues,runtimeTraps,staticValues,staticDenials],[177,3,150,2]);
 return m;
}
const manifestPath=fileURLToPath(new URL('./fixtures/checked-i32-guard-boundary-matrix-v1.json',import.meta.url));
function run(exe,args){const r=spawnSync(exe,args,{encoding:'utf8',timeout:30000,maxBuffer:4*1024*1024});assert.ifError(r.error);return r;}
function ok(r,label){assert.equal(r.signal,null,label);assert.equal(r.status,0,label+' '+r.stderr);return r;}
export function executeMatrix(compiler,clang){
 const matrix=loadMatrix(readFileSync(manifestPath));
 const dir=mkdtempSync(join(tmpdir(),'atto-shared-i32-'));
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
 if(errno||end==argv[1]||*end||n<INT32_MIN||n>INT32_MAX)return 65;
 printf("%" PRId32 "\\n",atto_guard_guest((int32_t)n));return 0;
}
`);
 let values=0,traps=0,denials=0,modules=0;
 try{
  for(const c of matrix.cases){
   const src=join(dir,c.id+'.atto');writeFileSync(src,c.source);
   for(const [mode,flag] of [['runtime','--experimental-checked-i32-v1'],['static','--experimental-static-checked-i32-v1']]){
    const label=c.id+' '+mode;
    const r=run(compiler,[flag,src]);
    if(mode==='static'&&c.staticAdmission!=='ADMIT'){
     assert.equal(r.signal,null,label);assert.equal(r.status,1,label);assert.equal(r.stdout,'',label);
     assert.match(r.stderr,/E_CHECKED_I32_UNPROVEN/,label);denials++;continue;
    }
    const ir=ok(r,label).stdout;
    assert.match(ir,/^define\s+[^\n@]*\bi32\s+@main\(i32\b/m,label);
    const ll=join(dir,c.id+mode+'.ll');writeFileSync(ll,ir);modules++;
    for(const opt of ['-O0','-O2']){
     const obj=join(dir,'guest.o'),renamed=join(dir,'renamed.o'),exe=join(dir,'guest');
     ok(run(clang,[opt,'-Wno-override-module','-x','ir','-c',ll,'-o',obj]),label+' compile');
     ok(run('objcopy',['--redefine-sym','main=atto_guard_guest',obj,renamed]),label+' rename');
     ok(run(clang,['-std=c11','-Wall','-Wextra','-Werror',observer,renamed,'-o',exe]),label+' link');
     for(let i=0;i<matrix.vectors.length;i++){
      const x=matrix.vectors[i], expected=c.expected[i], at=label+' '+opt+' '+x;
      const actual=run(exe,[String(x)]);
      if(expected==='CHECKED_OVERFLOW'){
       assert.equal(mode,'runtime',at);assert.equal(actual.status,null,at);assert.equal(actual.signal,'SIGILL',at);assert.equal(actual.stdout,'',at);traps++;
      }else{ok(actual,at);assert.equal(actual.stderr,'',at);assert.equal(actual.stdout,String(expected)+'\n',at);values++;}
     }
    }
   }
  }
  assert.deepEqual([modules,values,traps,denials],[22,654,6,2]);
  console.log(`LLVM_SHARED_I32_MATRIX_PASS blob=${manifestBlob} modules=${modules} values=${values} traps=${traps} static_denials=${denials}`);
 }finally{rmSync(dir,{recursive:true,force:true});}
}
if(process.argv[1]&&fileURLToPath(import.meta.url)===resolve(process.argv[1])){
 executeMatrix(resolve(process.argv[2]??'build/oreslang-llvmc'),process.argv[3]??'clang');
}
