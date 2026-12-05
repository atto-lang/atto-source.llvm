import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {spawnSync} from 'node:child_process';
const compiler=process.env.ORESLANG_LLVMC;
assert(compiler,'real compiler required');
const dir=mkdtempSync(join(tmpdir(),'atto-llvm-reassoc-'));
const run=(cmd,args)=>{const r=spawnSync(cmd,args,{cwd:dir,encoding:'utf8',timeout:30000});if(r.error)throw r.error;return r;};
const lo=-(1n<<63n),hi=(1n<<63n)-1n;
const fit=v=>v>=lo&&v<=hi;
const edge=[lo,-1n,0n,1n,hi];
try {
 const source=join(dir,'guest.atto'), ir=join(dir,'guest.ll'),driver=join(dir,'observer.c');
 writeFileSync(source,'// oreslang:checked-i64-v1\npub fnc left(int a,int b,int c): int {return (a+b)+c;} pub fnc right(int a,int b,int c): int {return a+(b+c);} pub fnc main():int{return 0;}\n');
 const compiled=run(compiler,['--target=host',source]);assert.equal(compiled.status,0,compiled.stderr);
 assert.match(compiled.stdout,/define\s+i64\s+@left\(/);assert.match(compiled.stdout,/define\s+i64\s+@right\(/);
 const wrapper=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
 assert.equal([...compiled.stdout.matchAll(wrapper)].length,1);
 writeFileSync(ir,compiled.stdout.replace(wrapper,'define i32 @__atto_unused_main()$1{'));
 writeFileSync(driver,'#include <inttypes.h>\n#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\nextern int64_t left(int64_t,int64_t,int64_t),right(int64_t,int64_t,int64_t);\nint main(int argc,char **argv){if(argc!=5)return 65;int64_t a=strtoimax(argv[2],0,10),b=strtoimax(argv[3],0,10),c=strtoimax(argv[4],0,10);printf("%" PRId64 "\\n",argv[1][0]==\x27l\x27?left(a,b,c):right(a,b,c));return 0;}\n');
 for(const opt of ['0','2']) {
  const exe=join(dir,'guest-'+opt);
  const linked=run(process.env.CLANG??'clang',['-O'+opt,'-Wno-override-module',ir,driver,'-o',exe]);assert.equal(linked.status,0,linked.stderr);
  let returns=0,traps=0,distinct=0;
  for(const a of edge)for(const b of edge)for(const c of edge){
   const total=a+b+c, l=fit(a+b)&&fit(total),r=fit(b+c)&&fit(total);
   if(l!==r)distinct++;
   for(const [name,ok] of [['left',l],['right',r]]){
    const v=run(exe,[name,String(a),String(b),String(c)]);
    if(ok){assert.equal(v.status,0,name+' '+[a,b,c]+' '+v.stderr);assert.equal(v.stdout,String(total)+'\n');assert.equal(v.stderr,'');returns++;}
    else{assert.equal(v.signal,'SIGILL',name+' '+[a,b,c]+' '+JSON.stringify(v));assert.equal(v.stdout,'');traps++;}
   }
  }
  assert.equal(returns+traps,250);assert(returns&&traps&&distinct);
  console.log('LLVM_REASSOCIATION_PASS O'+opt+' cases=250 returns='+returns+' traps='+traps+' distinct='+distinct);
 }
}finally{rmSync(dir,{recursive:true,force:true});}
