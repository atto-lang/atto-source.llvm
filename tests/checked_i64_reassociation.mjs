import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {spawnSync} from 'node:child_process';
const compiler=process.env.ORESLANG_LLVMC;
const mode=process.argv[2]??'guest';
assert(['guest','reference'].includes(mode),'explicit execution mode');
if(mode==='guest')assert(compiler,'real Atto compiler required');
const dir=mkdtempSync(join(tmpdir(),'atto-llvm-reassoc-'));
const run=(cmd,args)=>{const r=spawnSync(cmd,args,{cwd:dir,encoding:'utf8',timeout:30000});if(r.error)throw r.error;return r;};
const lo=-(1n<<63n),hi=(1n<<63n)-1n;
const fit=v=>v>=lo&&v<=hi;
const edge=[lo,lo+1n,-2n,-1n,0n,1n,2n,hi-1n,hi];
try {
 const source=join(dir,'guest.atto'),ir=join(dir,'guest.ll'),driver=join(dir,'observer.c');
 if(mode==='guest'){
  writeFileSync(source,'// oreslang:checked-i64-v1\npub fnc left(int a,int b,int c): int {return (a+b)+c;} pub fnc right(int a,int b,int c): int {return a+(b+c);} pub fnc main():int{return 0;}\n');
  const compiled=run(compiler,['--target=host',source]);assert.equal(compiled.status,0,compiled.stderr);
  assert.match(compiled.stdout,/define\s+i64\s+@left\(/);assert.match(compiled.stdout,/define\s+i64\s+@right\(/);
  const wrapper=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
  assert.equal([...compiled.stdout.matchAll(wrapper)].length,1);
  writeFileSync(ir,compiled.stdout.replace(wrapper,'define i32 @__atto_unused_main()$1{'));
 }else{
  // Independent C reference: never label this as Atto compiler execution.
  const c=join(dir,'reference.c');
  writeFileSync(c,`#include <stdint.h>
int64_t left(int64_t a,int64_t b,int64_t c){int64_t t,r;if(__builtin_add_overflow(a,b,&t)||__builtin_add_overflow(t,c,&r))__builtin_trap();return r;}
int64_t right(int64_t a,int64_t b,int64_t c){int64_t t,r;if(__builtin_add_overflow(b,c,&t)||__builtin_add_overflow(a,t,&r))__builtin_trap();return r;}
`);
  const compiled=run(process.env.CLANG??'clang',['-O0','-S','-emit-llvm',c,'-o',ir]);assert.equal(compiled.status,0,compiled.stderr);
 }
 writeFileSync(driver,'#include <inttypes.h>\n#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\nextern int64_t left(int64_t,int64_t,int64_t),right(int64_t,int64_t,int64_t);\nint main(int argc,char **argv){if(argc!=5)return 65;int64_t a=strtoimax(argv[2],0,10),b=strtoimax(argv[3],0,10),c=strtoimax(argv[4],0,10);printf("%" PRId64 "\\n",argv[1][0]==\x27l\x27?left(a,b,c):right(a,b,c));return 0;}\n');
 for(const opt of ['0','2']) {
  const exe=join(dir,'guest-'+opt);
  const linked=run(process.env.CLANG??'clang',['-O'+opt,'-Wno-override-module',ir,driver,'-o',exe]);assert.equal(linked.status,0,linked.stderr);
  let returns=0,traps=0,distinct=0,intermediate=0,final=0;
  for(const a of edge)for(const b of edge)for(const c of edge){
   const total=a+b+c,l=fit(a+b)&&fit(total),r=fit(b+c)&&fit(total);
   if(l!==r)distinct++;
   for(const [name,middle] of [['left',a+b],['right',b+c]]){
    const ok=fit(middle)&&fit(total),v=run(exe,[name,String(a),String(b),String(c)]),label=name+' '+[a,b,c]+' O'+opt;
    if(ok){assert.equal(v.status,0,label+' '+v.stderr);assert.equal(v.stdout,String(total)+'\n',label);assert.equal(v.stderr,'',label);returns++;}
    else{assert.equal(v.signal,'SIGILL',label+' '+JSON.stringify(v));assert.equal(v.stdout,'',label);assert.equal(v.stderr,'',label);traps++;if(!fit(middle))intermediate++;else final++;}
   }
  }
  assert.deepEqual([returns,traps,distinct,intermediate,final],[858,600,112,360,240]);
  const tag=mode==='guest'?'LLVM_REASSOCIATION_GUEST_PASS':'LLVM_REASSOCIATION_C_REFERENCE_PASS';
  console.log(tag+' O'+opt+' cases=1458 returns='+returns+' traps='+traps+' distinct='+distinct+' intermediate_oracle='+intermediate+' final_oracle='+final);
 }
}finally{rmSync(dir,{recursive:true,force:true});}
