// Actual native LLVM source compiler; inspect the original IR before
// renaming only the process wrapper for full-width result observation.
import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {pathToFileURL} from 'node:url';
const [compilerArg,clang,corpus,profile,...extra]=process.argv.slice(2);
assert.ok(compilerArg&&clang&&corpus&&['direct-angle','direct-bullet'].includes(profile)&&!extra.length);
const compiler=resolve(compilerArg),{nestedCases,sourceFor}=await import(pathToFileURL(resolve(corpus)));
const work=mkdtempSync(join(tmpdir(),'atto-ssa-'));
const source=join(work,'guest.atto'),ir=join(work,'guest.ll'),exe=join(work,'guest'),driver=join(work,'driver.cpp'),obj=join(work,'driver.o');
function invoke(cmd,args){
 const r=spawnSync(cmd,args,{encoding:'utf8',timeout:30000,maxBuffer:8*1024*1024});
 assert.ifError(r.error);return r;
}
function ok(cmd,args){const r=invoke(cmd,args);assert.equal(r.signal,null);assert.equal(r.status,0,r.stderr);return r.stdout;}
try{
 writeFileSync(driver,`#include <cstdint>
#include <cinttypes>
#include <cstdio>
#include <sys/prctl.h>
extern "C" std::int64_t atto_test_entry();
int main(){if(prctl(PR_SET_DUMPABLE,0,0,0,0)!=0)return 2;std::printf("%" PRId64 "\\n",atto_test_entry());return 0;}
`);
 ok('g++',['-std=c++20','-O2','-c',driver,'-o',obj]);
 let cases=0,values=0,traps=0,invocations=0,ssaFunctions=0;
 for(const row of nestedCases()){
  try{
   writeFileSync(source,sourceFor(row,profile));
   const generated=ok(compiler,['--target=host',source]);
   assert.equal(ok(compiler,['--target=host',source]),generated);
   assert.equal([...generated.matchAll(/^define i32 @main\(\)/gm)].length,1);
   for(const name of ['__oreslang_guest_main','"\\$atto_leading_scalar\\$0"']){
    const re=new RegExp('^define [^\\n]*@'+name+'\\([^\\n]*\\)[^\\n]*\\{\\n([\\s\\S]*?)^}', 'gm');
    const matches=[...generated.matchAll(re)];assert.equal(matches.length,1,name);
    assert.doesNotMatch(matches[0][1],/\b(?:alloca|load|store)\b|@llvm\.lifetime\./);
    ssaFunctions++;
   }
   assert.doesNotMatch(generated,/@(?:malloc|calloc|realloc|GC_malloc|llvm\.gcroot)\b/);
   writeFileSync(ir,generated.replace(/^define i32 @main\(\)/m,'define i32 @atto_original_process_main()')+'\ndefine i64 @atto_test_entry() {\nentry:\n %result = call i64 @__oreslang_guest_main()\n ret i64 %result\n}\n');
   for(const opt of ['-O0','-O2']){
    ok(clang,[opt,ir,obj,'-o',exe]);
    for(let i=0;i<2;i++){
     const actual=invoke(exe,[]);
     assert.equal(actual.stderr,'');
     if(row.expected.outcome==='trap'){assert.equal(actual.signal,'SIGILL');assert.equal(actual.status,null);assert.equal(actual.stdout,'');}
     else{assert.equal(actual.signal,null);assert.equal(actual.status,0);assert.equal(actual.stdout,row.expected.value+'\n');}
     invocations++;
    }
   }
   cases++;if(row.expected.outcome==='trap')traps++;else values++;
  }catch(e){throw Error('SSA case '+row.id+' '+profile,{cause:e});}
 }
 assert.deepEqual({cases,values,traps,invocations,ssaFunctions},{cases:1452,values:811,traps:641,invocations:5808,ssaFunctions:2904});
 console.log(JSON.stringify({profile,cases,values,traps,invocations,ssaFunctions}));
}finally{rmSync(work,{recursive:true,force:true});}
