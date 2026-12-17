import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import {spawnSync} from "node:child_process";
const compiler=process.env.ORESLANG_LLVMC;
assert.ok(compiler&&path.isAbsolute(compiler));
const tmp=fs.mkdtempSync(path.join(os.tmpdir(),"native-sigil-"));
function run(command,args){const r=spawnSync(command,args,{encoding:"utf8",timeout:60000,maxBuffer:8*1024*1024});if(r.error)throw r.error;assert.equal(r.signal,null);return r;}
try{
 const observer=path.join(tmp,"observer.c");
 fs.writeFileSync(observer,'#include <stdint.h>\nextern int64_t __oreslang_guest_main(void);\nint main(void){return __oreslang_guest_main()==42?0:1;}\n');
 const cases=["@x=42;","@ x:int=42;","@ int x=42;","int @x=42;","@mut x=42;","@ mut x:int=42;","int @ mut x=42;","val mut x=42;"];
 for(const [i,d] of cases.entries()){
   const src=path.join(tmp,"guest.atto");fs.writeFileSync(src,"pub fnc main(): int { "+d+" return x; }");
   const r=run(compiler,["--target=host",src]);assert.equal(r.status,0,d+" "+r.stderr);
   assert.equal((r.stderr.match(/warning\[redundant_mut\]/g)||[]).length,Number(d.startsWith("val mut")),d);
   const pattern=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
   assert.equal([...r.stdout.matchAll(pattern)].length,1);
   const ir=path.join(tmp,"guest.ll");fs.writeFileSync(ir,r.stdout.replace(pattern,(_,suffix)=>"define i32 @unused_main()"+suffix+"{"));
   for(const opt of ["0","2"]){const bin=path.join(tmp,"guest");const b=run("clang",["-O"+opt,observer,ir,"-o",bin]);assert.equal(b.status,0,b.stderr);assert.equal(run(bin,[]).status,0,d);}
   console.log("NATIVE_ALIAS_PASS "+i);
 }
 for(const d of ["@x=1;set x <- 42;return x;","val mut x=1;set x <- 42;return x;","int @ bool x=true;return 42;","@x=42;return @x;","@x=1;@x=42;return x;"]){
   const src=path.join(tmp,"bad.atto");fs.writeFileSync(src,"pub fnc main():int{"+d+"}");
   const r=run(compiler,["--target=host",src]);assert.notEqual(r.status,0,d);assert.equal(r.stdout,"",d);
 }
 console.log("NATIVE_LLVM_LOCAL_SIGIL_PASS");
}finally{fs.rmSync(tmp,{recursive:true,force:true});}
