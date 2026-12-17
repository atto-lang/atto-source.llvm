// Explicit guarded-i32 profiles only; default frontend parity is a separate gate.
import assert from "node:assert/strict";
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from "node:fs";
import {createHash} from "node:crypto";
import {spawnSync} from "node:child_process";
import {tmpdir} from "node:os";
import {join,resolve} from "node:path";
const compiler=resolve(process.argv[2]??"build/oreslang-llvmc"),clang=process.argv[3]??"clang";
const raw=readFileSync(new URL("./fixtures/checked-i32-guarded-guest-v1.json",import.meta.url));
const blob=createHash("sha1").update("blob "+raw.length+"\0").update(raw).digest("hex");
assert.equal(blob,"feb5b7b3ddeb226af4a96005c87be33821390470");
const corpus=JSON.parse(raw);
assert.deepEqual([corpus.positive.length,corpus.negative.length,corpus.vectors.length],[10,8,9]);
const dir=mkdtempSync(join(tmpdir(),"atto-explicit-i32-"));
const observer=join(dir,"observer.c");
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
function run(exe,args){const r=spawnSync(exe,args,{encoding:"utf8",timeout:30000,maxBuffer:2*1024*1024});assert.ifError(r.error);return r}
function success(r,label){assert.equal(r.signal,null,label);assert.equal(r.status,0,label+" "+r.stderr);return r}
let values=0,traps=0,denials=0,modules=0;
try{
  for(const [group,cases] of [["positive",corpus.positive],["negative",corpus.negative]])for(const c of cases){
    assert.match(c.id,/^[a-z0-9-]+$/);
    const src=join(dir,c.id+".atto");writeFileSync(src,c.source);
    for(const [mode,flag] of [["runtime","--experimental-checked-i32-v1"],["static","--experimental-static-checked-i32-v1"]]){
      const r=run(compiler,[flag,src]),label=c.id+" "+mode;
      if(group==="negative"&&mode==="static"){
        assert.equal(r.signal,null,label);assert.equal(r.status,1,label);assert.equal(r.stdout,"",label);
        assert.match(r.stderr,/E_CHECKED_I32_UNPROVEN/,label);denials++;continue;
      }
      const ir=success(r,label).stdout;assert.match(ir,/^define\s+[^\n@]*\bi32\s+@main\(i32\b/m,label);
      const file=join(dir,c.id+"-"+mode+".ll");writeFileSync(file,ir);modules++;
      for(const opt of ["-O0","-O2"]){
        const obj=join(dir,"guest.o"),renamed=join(dir,"renamed.o"),exe=join(dir,"guest");
        success(run(clang,[opt,"-Wno-override-module","-x","ir","-c",file,"-o",obj]),label+" compile");
        success(run("objcopy",["--redefine-sym","main=atto_guard_guest",obj,renamed]),label+" rename");
        success(run(clang,["-std=c11","-Wall","-Wextra","-Werror",observer,renamed,"-o",exe]),label+" link");
        if(group==="positive"){
          assert.equal(c.expected.length,corpus.vectors.length);
          for(let i=0;i<corpus.vectors.length;i++){
            const observed=success(run(exe,[String(corpus.vectors[i])]),label+" "+opt);
            assert.equal(observed.stdout,String(c.expected[i])+"\n");assert.equal(observed.stderr,"");values++;
          }
        }else{
          const observed=run(exe,[String(c.overflowWitness)]);
          assert.equal(observed.signal,"SIGILL",label);assert.equal(observed.stdout,"");traps++;
        }
      }
    }
  }
  assert.deepEqual([values,traps,denials,modules],[360,16,8,28]);
  console.log("LLVM_EXPLICIT_SHARED_I32_PASS values=360 traps=16 static_denials=8 modules=28 fixture="+blob);
}finally{rmSync(dir,{recursive:true,force:true})}
