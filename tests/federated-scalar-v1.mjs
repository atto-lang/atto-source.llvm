import assert from "node:assert/strict";
import {spawnSync} from "node:child_process";
import {mkdtempSync,writeFileSync,rmSync} from "node:fs";
import {tmpdir} from "node:os";
import {join} from "node:path";
const compiler=process.env.ORESLANG_LLVMC;
assert.ok(compiler);
const work=mkdtempSync(join(tmpdir(),"fed-llvm-"));
function run(p,args){const r=spawnSync(p,args,{encoding:"utf8",timeout:40000,maxBuffer:16777216});assert.ifError(r.error);assert.equal(r.signal,null);assert.equal(r.status,0,r.stderr);return r.stdout;}
try{
 const cases=[["1 * 4 + 3 * -4 + 2 * 2","-4"],["2 * 2 + 1 * 4 + 3 * -4","-4"],["16 * 32767 + 16 * 32767 + 16 * 32767","1572816"],["16 * -32767 + 16 * -32767 + 16 * -32767","-1572816"],["1 + 3 + 2","6"]];
 writeFileSync(join(work,"observer.c"),'#include <stdint.h>\n#include <inttypes.h>\n#include <stdio.h>\nextern int64_t __oreslang_guest_main(void);\nint main(void){printf("%" PRId64 "\\n",__oreslang_guest_main());return 0;}\n');
 let count=0;
 for(const [expression,expected] of cases){
  const src=join(work,"main.atto");
  writeFileSync(src,"pub fnc main(): int { return "+expression+"; }\n");
  const ir=run(compiler,["--target=host",src]);
  const wrapper=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
  assert.equal([...ir.matchAll(wrapper)].length,1);
  assert.match(ir,/^define\s+i64\s+@__oreslang_guest_main\(\)/m);
  const ll=join(work,"guest.ll");
  writeFileSync(ll,ir.replace(wrapper,"define i32 @__atto_host_main_unused()$1{"));
  for(const opt of ["-O0","-O2"]){
   const obj=join(work,"guest.o"),bin=join(work,"guest");
   run("clang",[opt,"-c","-x","ir",ll,"-o",obj]);
   run("clang",[opt,join(work,"observer.c"),obj,"-o",bin]);
   assert.equal(run(bin,[]),expected+"\n");count++;
  }
 }
 assert.equal(count,10);console.log("FEDERATED_SCALAR_LLVM_EXECUTED="+count);
}finally{rmSync(work,{recursive:true,force:true});}
