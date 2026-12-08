// Real native compiler -> LLVM IR -> Clang executable, not a reference-only oracle.
import assert from 'node:assert/strict';
import {mkdtemp,readFile,writeFile,rm,stat} from 'node:fs/promises';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
const compiler=process.env.ATTO_LLVM||'target/debug/atto-llvm';
const min=-(1n<<63n),max=(1n<<63n)-1n;
const groups=[-130n,-64n,-1n,0n,61n,127n,min,max-127n]
 .map(lo=>[0n,1n,7n,31n,63n,64n,95n,127n].map(d=>lo+d));
groups.push([min,-128n,-64n,0n,64n,128n,256n,max]);
const dir=await mkdtemp(join(tmpdir(),'atto-native-mask-'));
let probes=0,executions=0,negative=0;
function run(exe,args,status=0){
 const r=spawnSync(exe,args,{encoding:'utf8',timeout:60000});
 assert.ifError(r.error);assert.equal(r.signal,null);
 assert.equal(r.status,status,r.stderr+'\n'+r.stdout);return r;
}
try{
 const input=join(dir,'input.atto'),ir=join(dir,'output.ll'),binary=join(dir,'guest');
 for(const [i,labels] of groups.entries()){
   const lo=labels[0],hi=labels.at(-1);
   const values=[...new Set([...labels,lo+2n,lo+62n,lo+65n,lo-1n,hi+1n,lo-128n,hi+128n,min,max])]
      .filter(x=>x>=min&&x<=max);
   const body='case '+labels.join(', ')+': return 42; default: return 17;';
   const stmt=i%2?'switch v over { '+body+' }':'do switch v over '+body+' end;';
   const checks=values.map(x=>'if classify('+x+') != '+(labels.includes(x)?42:17)+' then return 1; fi').join(' ');
   await writeFile(input,'fnc classify(int v): int { '+stmt+' } pub fnc main(): int { '+checks+' return 42; }');
   run(compiler,[input,'-o',ir,'--emit-llvm','--effect-check=no-alloc']);
   const text=await readFile(ir,'utf8');
   assert.equal(/ = lshr i64 %mask_word\d+, %mask_shift\d+/.test(text),i<8,text);
   if(i<8){
     assert.match(text,/ = and i64 [^\n]+, 63\n/);
     assert.match(text,/ = icmp sge i64 /);assert.match(text,/ = icmp sle i64 /);
   }
   assert(!/\b(?:call|invoke)\b[^\n]*@(?:malloc|calloc|realloc|aligned_alloc|free)\b/.test(text));
   for(const opt of ['-O0','-O2']){
     run('clang',['-Wno-override-module',opt,'-x','ir',ir,'-o',binary]);
     run(binary,[],42);executions++;
   }
   probes+=values.length;
 }
 // Verify priority in both directions without permitting a rewritten predicate.
 for(const before of [true,false]){
   const group='case '+groups[4].join(', ')+': return 42; ';
   const pred='case v >= 0: return 23; ';
   const body=(before?pred+group:group+pred)+'default: return 17;';
   await writeFile(input,'fnc classify(int v):int { do switch v over '+body+' end; } pub fnc main():int { return classify(61); }');
   run(compiler,[input,'-o',ir,'--emit-llvm','--effect-check=no-alloc']);
   assert.match(await readFile(ir,'utf8'),/ = lshr i64 /);
   for(const opt of ['-O0','-O2']){
     run('clang',['-Wno-override-module',opt,'-x','ir',ir,'-o',binary]);
     run(binary,[],before?23:42);executions++;
   }
   probes++;
 }
 for(const labels of [[...groups[3],0n],[...groups[3],max+1n]]){
   await rm(ir,{force:true});
   await writeFile(input,'pub fnc main():int { do switch 0 over case '+labels.join(', ')+': return 42; default: return 17; end; }');
   run(compiler,[input,'-o',ir,'--emit-llvm'],1);
   await assert.rejects(stat(ir),{code:'ENOENT'});negative++;
 }
 assert.equal(probes,143);assert.equal(executions,22);assert.equal(negative,2);
 console.log('NATIVE_MASK_GUEST_PASS probes=143 executions=22 negative=2');
}finally{await rm(dir,{recursive:true,force:true});}
