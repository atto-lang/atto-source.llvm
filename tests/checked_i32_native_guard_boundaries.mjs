// Native execution counterpart to checked_i32_production_admission.cpp.
// Independent BigInt concrete oracle; no JIT, no i64 guest substitution.
import assert from 'node:assert/strict';
import {writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const compiler=resolve(process.argv[2]??'build/oreslang-llvmc');
const clang=process.argv[3]??'clang';
const min=-2147483648n,max=2147483647n;
const inputs=[min,min+1n,-65536n,-46341n,-46340n,-2n,-1n,0n,1n,2n,46340n,46341n,65536n,max-1n,max];
const fit=v=>v>=min&&v<=max;
const mul=(a,b)=>{const v=a*b;return fit(v)?v:null;};
const cases=[
 ['square-safe','x >= -46340 && x <= 46340','x * x','0',true,x=>x>=-46340n&&x<=46340n?mul(x,x):0n],
 ['square-overflow','x >= -46341 && x <= 46341','x * x','0',false,x=>x>=-46341n&&x<=46341n?mul(x,x):0n],
 ['dead-and','x < -2147483648 && x * x > 0','1','0',true,x=>0n],
 ['dead-or','x >= -2147483648 || x * x > 0','1','0',true,x=>1n],
 ['contradiction','x < 0 && x >= 0 && x * x > 0','1','0',true,x=>0n],
 ['mixed-or-and','x eq -2147483648 || -x >= 0 && x < 0','1','0',true,x=>x<0n?1n:0n],
 ['mixed-and-or','x neq -2147483648 && -x > 0 || x eq -2147483648','1','0',true,x=>x<0n?1n:0n],
 ['positive-max-factor','x >= 0 && x <= 1','x * 2147483647','0',true,x=>x>=0n&&x<=1n?mul(x,max):0n],
 ['negative-min-factor-overflow','x >= -1 && x <= 1','x * -2147483648','0',false,x=>x>=-1n&&x<=1n?mul(x,min):0n],
 ['nonnegative-min-factor','x >= 0 && x <= 1','x * -2147483648','0',true,x=>x>=0n&&x<=1n?mul(x,min):0n],
 ['split-zero-factor','x < 0 || x > 0','x * 0','0',true,x=>0n],
 ['interior-exclusion-square','x >= -1 && x <= 1 && x neq 0','x * x','0',true,x=>x===-1n||x===1n?1n:0n],
];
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
 for(const [id,guard,yes,no,staticSafe,oracle] of cases){
  const src=join(dir,id+'.atto');writeFileSync(src,'pub fnc main(i32 x): i32 { do if '+guard+' then return '+yes+'; else return '+no+'; fi }');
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
    for(const x of inputs){
     const expected=oracle(x),actual=run(exe,[String(x)]),at=label+' '+opt+' '+x;
     if(expected===null){assert.equal(mode,'runtime',at);assert.equal(actual.signal,'SIGILL',at);assert.equal(actual.stdout,'',at);traps++;}
     else {ok(actual,at);assert.equal(actual.stderr,'',at);assert.equal(actual.stdout,String(expected)+'\n',at);values++;}
    }
   }
  }
 }
 assert.equal(modules,22);assert.equal(denials,2);assert.equal(traps,6);assert.equal(values,654);
 console.log('LLVM_I32_NATIVE_GUARDS_PASS modules='+modules+' values='+values+' traps='+traps+' static_denials='+denials);
}finally{rmSync(dir,{recursive:true,force:true});}
