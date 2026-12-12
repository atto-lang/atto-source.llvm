import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync,realpathSync} from 'node:fs';
import {join} from 'node:path';
import {tmpdir} from 'node:os';
import {spawnSync} from 'node:child_process';
const compiler=realpathSync(process.env.ORESLANG_LLVMC??'build/oreslang-llvmc');
const work=mkdtempSync(join(tmpdir(),'atto-parallel-native-'));
function run(cmd,args){const r=spawnSync(cmd,args,{encoding:'utf8',timeout:60000,maxBuffer:16*1024*1024});assert.ifError(r.error);assert.equal(r.signal,null);assert.equal(r.status,0,cmd+' '+r.stderr);return r.stdout;}
let cases=0;
try {
 writeFileSync(join(work,'observer.c'),'#include <stdint.h>\n#include <inttypes.h>\n#include <stdio.h>\nextern int64_t __oreslang_guest_main(void);\nint main(void){printf("%" PRId64 "\\n",__oreslang_guest_main());return 0;}\n');
 // All arities 1..2 plus selected three/six destination chains, fanout and cycles.
 const maps=[[0],[1],[0,0],[0,1],[0,2],[1,0],[1,1],[1,2],[2,0],[2,1],[2,2],[1,2,0],[1,0,1],[1,2,3],[1,0,3,2,5,4],[1,2,3,4,5,0],[1,1,1,6,0,4]];
 for(const refs of maps)for(const rounds of [1,3]){
  const n=refs.length, names=Array.from({length:n},(_,i)=>'a'+i), init=names.map((_,i)=>i+1);
  let expected=init.slice();
  for(let k=0;k<rounds;k++)expected=refs.map(r=>r===n?7:expected[r]);
  const packed=names.map((v,i)=>v+'*'+10**i).join('+');
  const source='pub fnc main():int {return loop (val i:int=0,'+names.map((v,i)=>'val '+v+':int='+init[i]).join(',')+') {if i >= '+rounds+' {break '+packed+';} recur(i+1,'+refs.map(r=>r===n?'7':names[r]).join(',')+');};}';
  const p=join(work,'guest.atto');writeFileSync(p,source);
  const ir=run(compiler,['--target=host',p]);
  assert.match(ir,/^define\s+i64\s+@__oreslang_guest_main\(\)/m);
  const wrapper=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
  assert.equal([...ir.matchAll(wrapper)].length,1);
  const ll=join(work,'guest.ll');writeFileSync(ll,ir.replace(wrapper,'define i32 @__atto_host_main_unused()$1{'));
  for(const opt of ['-O0','-O2']){
   const exe=join(work,'guest');run(process.env.CLANG??'clang',[opt,ll,join(work,'observer.c'),'-o',exe]);
   assert.equal(run(exe,[]),expected.reduce((s,v,i)=>s+v*10**i,0)+'\n',source+' '+opt);cases++;
  }
 }
 assert.equal(cases,68);console.log('NATIVE_RECUR_PARALLEL_COPY_PASS executions='+cases);
}finally{rmSync(work,{recursive:true,force:true});}
