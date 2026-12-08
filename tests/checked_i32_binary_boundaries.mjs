import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
const compiler=resolve(process.argv[2]??'INVALID_MISSING_COMPILER');
const cc=process.argv[3]??'clang';
const min=-2147483648n,max=2147483647n;
const operands=[min,min+1n,-65536n,-1n,0n,1n,2n,65535n,max-1n,max];
const ops=[['+', (a,b)=>a+b],['-', (a,b)=>a-b],['*',(a,b)=>a*b]];
const fit=v=>min<=v&&v<=max;
const dir=mkdtempSync(join(tmpdir(),'atto-binary-i32-'));
const src=join(dir,'guest.atto'),exe=join(dir,'guest'),driver=join(dir,'driver.c');
function run(bin,args){const r=spawnSync(bin,args,{encoding:'utf8',timeout:30000,maxBuffer:1024*1024});assert.ifError(r.error);return r;}
function ok(r,label){assert.equal(r.signal,null,label);assert.equal(r.status,0,label+' '+r.stderr);return r;}
writeFileSync(driver,`#include <stdint.h>
#include <inttypes.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
extern int32_t atto_i32_entry(int32_t);
int main(int argc,char**argv){
 if(argc!=2)return 65;
 char* end;errno=0;intmax_t x=strtoimax(argv[1],&end,10);
 if(errno||*end||x<INT32_MIN||x>INT32_MAX)return 65;
 printf("%" PRId32 "\\n",atto_i32_entry((int32_t)x));return 0;
}
`);
function emit(source,staticMode){
 writeFileSync(src,source);
 return run(compiler,[staticMode?'--experimental-static-checked-i32-v1':'--experimental-checked-i32-v1',src]);
}
function link(r){
 assert.match(r.stdout,/^define\s+[^\n@]*\bi32\s+@main\(i32\b/m);
 const ir=join(dir,'guest.ll'),obj=join(dir,'guest.o'),renamed=join(dir,'renamed.o');
 writeFileSync(ir,r.stdout);
 ok(run(cc,['-O2','-Wno-override-module','-x','ir','-c',ir,'-o',obj]),'compile emitted LLVM IR');
 ok(run('objcopy',['--redefine-sym','main=atto_i32_entry',obj,renamed]),'rename guest entry');
 ok(run(cc,['-std=c11','-Wall','-Wextra','-Werror',driver,renamed,'-o',exe]),'link native LLVM guest');
}
try{
 let values=0,traps=0,admitted=0,denied=0,staticValues=0;
 for(const [symbol,oracle] of ops)for(const b of operands){
  const source=`pub fnc main(i32 x): i32 { return x ${symbol} (${b}); }`;
  link(ok(emit(source,false),'runtime emission'));
  for(const a of operands){
   const expected=oracle(a,b),actual=run(exe,[String(a)]),label=`${a} ${symbol} ${b}`;
   if(fit(expected)){ok(actual,label);assert.equal(actual.stdout,String(expected)+'\n',label);values++;}
   else {assert.equal(actual.signal,'SIGILL',label);assert.equal(actual.stdout,'',label);traps++;}
  }
  const checked=emit(source,true);
  if(fit(oracle(min,b))&&fit(oracle(max,b))){
   link(ok(checked,'static emission'));admitted++;
   for(const a of operands){const actual=ok(run(exe,[String(a)]),'static execution');assert.equal(actual.stdout,String(oracle(a,b))+'\n');staticValues++;}
  }else{
   assert.equal(checked.status,1);assert.equal(checked.signal,null);assert.equal(checked.stdout,'');assert.match(checked.stderr,/E_CHECKED_I32_UNPROVEN/);denied++;
  }
 }
 assert.deepEqual([values,traps,admitted,denied,staticValues],[205,95,4,26,40]);
 console.log(JSON.stringify({values,traps,admitted,denied,staticValues,division_and_remainder:'NOT_IN_PROFILE'}));
}finally{rmSync(dir,{recursive:true,force:true});}
