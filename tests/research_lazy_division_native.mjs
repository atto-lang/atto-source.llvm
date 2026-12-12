// Candidate native guest test. Requires actual LLVM compiler and Clang.
// Full-width signed output; only observed traps count, never compile failures.
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {mkdtempSync,readFileSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
const [compilerArg,clangArg]=process.argv.slice(2);
assert.ok(compilerArg&&clangArg,'usage: node tests/research_lazy_division_native.mjs COMPILER CLANG');
const bytes=readFileSync(new URL('./fixtures/research-lazy-division-corpus-v1.json',import.meta.url));
assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),'327ce5e87e0dfee41702c7595cf422ecccd1ba40');
const corpus=JSON.parse(bytes);
const dir=mkdtempSync(join(tmpdir(),'atto-research-lazy-div-'));
function run(cmd,args){
 const r=spawnSync(cmd,args,{cwd:dir,encoding:'utf8',timeout:30000,maxBuffer:8*1024*1024});
 assert.ifError(r.error);return r;
}
try {
 const src=join(dir,'guest.atto'),ir=join(dir,'guest.ll'),driver=join(dir,'observer.c');
 writeFileSync(src,corpus.source);
 const compiled=run(resolve(compilerArg),['--target=host',src]);
 assert.equal(compiled.signal,null);assert.equal(compiled.status,0,compiled.stderr);
 assert.match(compiled.stdout,/define\s+i64\s+@choose\(/);
 const wrapper=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
 assert.equal([...compiled.stdout.matchAll(wrapper)].length,1);
 writeFileSync(ir,compiled.stdout.replace(wrapper,'define i32 @__atto_unused_main()$1{'));
 writeFileSync(driver,`#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
extern int64_t choose(int64_t,int64_t,int64_t);
int main(int argc,char **argv) {
 if(argc!=4)return 65;
 printf("%" PRId64 "\\n",choose(strtoimax(argv[1],0,10),strtoimax(argv[2],0,10),strtoimax(argv[3],0,10)));
 return 0;
}
`);
 for(const opt of ['-O0','-O2']){
  const exe=join(dir,'guest'+opt);
  const linked=run(resolve(clangArg),[opt,ir,driver,'-o',exe]);
  assert.equal(linked.signal,null);assert.equal(linked.status,0,linked.stderr);
  let values=0,traps=0;
  for(const c of corpus.cases){
   const guest=run(exe,[c.flag,c.a,c.b]);
   if(c.fault!==null){
    assert.ok(['SIGILL','SIGTRAP'].includes(guest.signal),JSON.stringify({c,status:guest.status,signal:guest.signal,stderr:guest.stderr}));
    assert.equal(guest.stdout,'');traps++;
   }else{
    assert.equal(guest.signal,null,JSON.stringify(c));
    assert.equal(guest.status,0,guest.stderr);
    assert.equal(guest.stdout,c.expected+'\n',JSON.stringify(c));
    assert.equal(guest.stderr,'');values++;
   }
  }
  assert.equal(values,65);assert.equal(traps,7);
  console.log(JSON.stringify({scope:'native observed value or trap, not typed fault code',opt,values,traps}));
 }
}finally{rmSync(dir,{recursive:true,force:true});}
