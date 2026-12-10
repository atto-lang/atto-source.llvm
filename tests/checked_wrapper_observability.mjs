import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';

const lo=-(1n<<63n), hi=(1n<<63n)-1n;
const edge=[lo,lo+1n,-1n,0n,1n,hi-1n,hi];
const fit=v=>v>=lo&&v<=hi;
const sub=(a,b)=>fit(a-b)?a-b:null;
const eager=(a,b)=>fit(a+1n)&&fit(b+1n)?a+1n:null;
const counts={pairs:0,returns:0,traps:0,swapped:0,discarded:0,unchecked:0};
for(const a of edge)for(const b of edge){
  counts.pairs++;
  for(const v of [sub(a,b),eager(a,b)]) {
    if(v===null) counts.traps++; else counts.returns++;
  }
  if(sub(a,b)!==sub(b,a)) counts.swapped++;
  if(eager(a,b)!==(fit(a+1n)?a+1n:null)) counts.discarded++;
  if(sub(a,b)!==BigInt.asIntN(64,a-b)) counts.unchecked++;
}
assert.deepEqual(counts,{pairs:49,returns:72,traps:26,swapped:32,discarded:6,unchecked:13});
console.log('WRAPPER_ORACLE_PASS '+JSON.stringify(counts));
if(process.argv.includes('--oracle-only')){
  console.log('ATTO_GENERATED_GUEST=NOT_EXECUTED');
  process.exit(0);
}
assert(process.env.ORESLANG_LLVMC,'real LLVM compiler required');
const compiler=resolve(process.env.ORESLANG_LLVMC);
const dir=mkdtempSync(join(tmpdir(),'atto-wrapper-'));
function run(cmd,args){
  const r=spawnSync(cmd,args,{cwd:dir,encoding:'utf8',timeout:30000,maxBuffer:8*1024*1024});
  if(r.error)throw r.error;
  return r;
}
try{
  const src=join(dir,'guest.atto'),ir=join(dir,'guest.ll'),driver=join(dir,'observer.c');
  writeFileSync(src,`// oreslang:checked-i64-v1
fnc leaf(int a,int b): int { return a-b; }
fnc forward(int a,int b): int { return leaf(a,b); }
fnc first(int a,int b): int { return a; }
fnc forward_first(int a,int b): int { return first(a,b); }
pub fnc wrapped_sub(int a,int b): int { return forward(a,b); }
pub fnc direct_sub(int a,int b): int { return leaf(a,b); }
pub fnc wrapped_eager(int a,int b): int { return forward_first(a+1,b+1); }
pub fnc direct_eager(int a,int b): int { return first(a+1,b+1); }
pub fnc main(): int { return 0; }
`);
  const compiled=run(compiler,['--target=host',src]);
  assert.equal(compiled.status,0,compiled.stderr);
  const names=['wrapped_sub','direct_sub','wrapped_eager','direct_eager'];
  for(const name of names)assert.match(compiled.stdout,new RegExp('define\\s+i64\\s+@'+name+'\\('));
  const main=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
  assert.equal([...compiled.stdout.matchAll(main)].length,1);
  writeFileSync(ir,compiled.stdout.replace(main,'define i32 @__atto_unused_main()$1{'));
  writeFileSync(driver,`#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
${names.map(n=>'extern int64_t '+n+'(int64_t,int64_t);').join('\n')}
int main(int argc,char **argv){
 if(argc!=4)return 65;
 int64_t a=strtoimax(argv[2],0,10),b=strtoimax(argv[3],0,10),v;
 ${names.map((n,i)=>(i?'else ':'')+'if(strcmp(argv[1],"'+n+'")==0)v='+n+'(a,b);').join('\n')}
 else return 66;
 printf("%" PRId64 "\\n",v);return 0;
}
`);
  for(const opt of ['0','2']){
    const exe=join(dir,'guest-'+opt);
    const built=run(process.env.CLANG??'clang',['-O'+opt,'-Wno-override-module',ir,driver,'-o',exe]);
    assert.equal(built.status,0,built.stderr);
    let returns=0,traps=0;
    for(const a of edge)for(const b of edge)for(const name of names){
      const expected=name.endsWith('_sub')?sub(a,b):eager(a,b);
      const g=run(exe,[name,String(a),String(b)]);
      if(expected===null){
        assert.equal(g.signal,'SIGILL',name+' '+[a,b]+' '+JSON.stringify(g));
        assert.equal(g.stdout,'');assert.equal(g.stderr,'');traps++;
      }else{
        assert.equal(g.status,0,name+' '+[a,b]+' '+g.stderr);
        assert.equal(g.signal,null);assert.equal(g.stdout,String(expected)+'\n');
        assert.equal(g.stderr,'');returns++;
      }
    }
    assert.equal(returns,144);assert.equal(traps,52);
    console.log('WRAPPER_GUEST_PASS O'+opt+' returns='+returns+' traps='+traps);
  }
}finally{rmSync(dir,{recursive:true,force:true});}
