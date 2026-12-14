import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,writeFileSync,readFileSync,rmSync,existsSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const cli=resolve(process.argv[2]);
const root=mkdtempSync(join(tmpdir(),'atto-growing-array-'));
const run=(cmd,args)=>spawnSync(cmd,args,{encoding:'utf8',timeout:10000});
function ok(cmd,args){const r=run(cmd,args);assert.equal(r.status,0,r.stderr);return r;}
const source=ops=>'fnc index():int{return 0;} pub fnc main():void{let mut Array<int> v = new Array<int>(); val int chosen=index(); '+ops+' return;}';
let cases=0;
try {
 writeFileSync(join(root,'driver.c'),'#include <stdint.h>\n#include <stdlib.h>\nextern int atto_growing_array_run(int64_t,int);\nint main(int argc,char**argv){if(argc!=3)return 99;return atto_growing_array_run(strtoll(argv[1],0,10),atoi(argv[2]));}\n');
 for(let h=0;h<4;h++){
  const ops=[];
  for(let i=0;i<8;i++){ops.push([0,i===0?-(1n<<63n):BigInt(h*100+i)]);if(i===2||i===5){ops.push([2,BigInt(h%(i+1)),-42n]);ops.push([3,BigInt(h%(i+1))]);}}
  ops.push([2,null,42n],[3,null],[0,99n],[1],[3,8n]);
  const code=ops.map(([op,a,b])=>op===0?'v.add('+a+');':op===1?'stdio.println(v.size);':op===2?'v.set('+(a===null?'chosen':a)+','+b+');':'stdio.println(v.get('+(a===null?'chosen':a)+'));').join(' ');
  const src=join(root,'main.atto'),ir=join(root,'guest.ll'),obj=join(root,'guest.o'),bin=join(root,'guest');
  writeFileSync(src,source(code));ok(cli,[src,'-o',ir,'--emit-llvm']);
  assert.match(readFileSync(ir,'utf8'),/define hidden i32 @atto_growing_array_run/);
  for(const opt of ['-O0','-O2']){
   ok('clang',[opt,'-c',ir,'-o',obj]);ok('objcopy',['--redefine-sym','main=atto_unused_main',obj]);
   ok('clang',[opt,join(root,'driver.c'),obj,'-o',bin]);
   for(const budget of [-1,8,23,24,55,56,119,120,247,248,249])for(const idx of [-1n,0n,1n,4294967296n]){
    const values=[];let cap=1,used=8,status=0,output='';
    if(budget<8||budget>248)status=12;
    else for(const [op,a,b] of ops){
     if(op===0){if(values.length===cap){if(cap===16||used+2*cap*8>budget){status=12;break;}used+=2*cap*8;cap*=2;}values.push(a);}
     else if(op===1)output+=values.length+'\n';
     else {const i=a===null?idx:a;if(i<0n||i>=BigInt(values.length)){status=10;break;}if(op===2)values[Number(i)]=b;else output+=values[Number(i)]+'\n';}
    }
    const r=run(bin,[String(idx),String(budget)]);assert.equal(r.status,status,r.stderr);assert.equal(r.stdout,output);cases++;
   }
  }
 }
 for(const ops of ['v.add(true);','let mut Array<int> alias=v;','v.add(1); if true then v.add(2); fi','v.set(0,true);']){
  const src=join(root,'bad.atto'),ir=join(root,'bad.ll');rmSync(ir,{force:true});writeFileSync(src,source(ops));const r=run(cli,[src,'-o',ir,'--emit-llvm']);assert.equal(r.status,1,r.stderr);assert.ok(!existsSync(ir));
 }
 assert.equal(cases,352);
 console.log('LLVM_GROWING_ARRAY_GUEST_PASS cases='+cases+' rejects=4');
} finally {rmSync(root,{recursive:true,force:true});}
