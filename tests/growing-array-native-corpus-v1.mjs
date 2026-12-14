import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,writeFileSync,readFileSync,rmSync,existsSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {budgets,indices,histories,source,oracle,selfTest} from './growing-array-corpus-v1.mjs';
selfTest();
const cli=resolve(process.argv[2]),root=mkdtempSync(join(tmpdir(),'atto-array-v1-'));
const run=(cmd,args)=>{const r=spawnSync(cmd,args,{encoding:'utf8',timeout:30000});assert.ifError(r.error);assert.equal(r.signal,null);return r;};
const ok=(cmd,args)=>{const r=run(cmd,args);assert.equal(r.status,0,r.stderr);return r;};
const check=(r,e)=>{assert.equal(r.status,e.status,r.stderr);assert.equal(r.stdout,e.stdout);};
let direct=0,calls=0,rejected=0;
try{
 const src=join(root,'main.atto'),ir=join(root,'guest.ll'),obj=join(root,'guest.o'),bin=join(root,'guest'),driver=join(root,'driver.c');
 writeFileSync(driver,'#include <stdint.h>\n#include <stdlib.h>\nextern int atto_growing_array_run(int64_t,int);\nint main(int argc,char**argv){if(argc!=3)return 99;int64_t i=strtoll(argv[1],0,10);int b=atoi(argv[2]);int first=atto_growing_array_run(i,b);int second=atto_growing_array_run(i,b);return first==second?first:98;}\n');
 for(const fixture of histories()){
  writeFileSync(src,source(fixture));ok(cli,[src,'-o',ir,'--emit-llvm']);
  assert.match(readFileSync(ir,'utf8'),/define hidden i32 @atto_growing_array_run/);
  for(const opt of ['-O0','-O2']){
   ok('clang',[opt,ir,'-o',bin]);check(run(bin,[]),oracle(fixture.ops,fixture.selected,248));direct++;
   ok('clang',[opt,'-c',ir,'-o',obj]);ok('objcopy',['--redefine-sym','main=atto_unused_main',obj]);
   ok('clang',[opt,driver,obj,'-o',bin]);
   for(const b of budgets)for(const i of indices){
    const e=oracle(fixture.ops,i,b);check(run(bin,[String(i),String(b)]),{status:e.status,stdout:e.stdout.repeat(2)});calls+=2;
   }
  }
 }
 for(const op of ['v.add(true);','let mut Array<int> alias=v;','v.set(0,true);','v.add(9223372036854775808);','v.add(-9223372036854775809);']){
  const s=source({selected:0n,ops:[['size']]}).replace('stdio.println(v.size);',op);
  rmSync(ir,{force:true});writeFileSync(src,s);assert.equal(run(cli,[src,'-o',ir,'--emit-llvm']).status,1);assert.ok(!existsSync(ir));rejected++;
 }
 assert.equal(direct,32);assert.equal(calls,4224);assert.equal(rejected,5);
 console.log('LLVM_ARRAY_CORPUS_PASS direct='+direct+' repeated_calls='+calls+' rejects='+rejected);
}finally{rmSync(root,{recursive:true,force:true});}
