// Direct native qualification of the emitted array_add helper.
// Test-only linkage exposure; production entry point and compiler unchanged.
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,writeFileSync,readFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const cli=resolve(process.argv[2]),root=mkdtempSync(join(tmpdir(),'atto-array-state-'));
const run=(cmd,args)=>{const r=spawnSync(cmd,args,{encoding:'utf8',timeout:30000});assert.ifError(r.error);assert.equal(r.signal,null);return r;};
const ok=(cmd,args)=>{const r=run(cmd,args);assert.equal(r.status,0,r.stderr);return r;};
const c=String.raw`#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
extern bool array_add(int64_t*,uint32_t*,uint32_t*,uint32_t*,uint32_t*,uint32_t,int64_t);
#define CHECK(c) do { if (!(c)) { fprintf(stderr,"STATE_MISMATCH line=%d budget=%u step=%u\n",__LINE__,budget,step); return 1; } } while(0)
int main(void){
 unsigned attempts=0,denials=0;
 for(uint32_t budget=8;budget<=248;budget++){
  int64_t cells[31]={0}, logical[16]={0}, expected[31]={0};
  uint32_t len=0,cap=1,base=0,used=1,model_len=0,model_cap=1,model_base=0,model_used=1;
  for(unsigned step=0;step<19;step++){
   int64_t value=step%2?INT64_MAX-(int64_t)step:INT64_MIN+(int64_t)step;
   bool admit=true;
   if(model_len==model_cap){
    uint32_t next=model_cap*2;
    if(next>16||(model_used+next)*8>budget)admit=false;
    else{model_base=model_used;model_used+=next;model_cap=next;}
   }
   if(admit)logical[model_len++]=value;else denials++;
   for(unsigned j=0;j<31;j++)expected[j]=0;
   for(unsigned j=0;j<model_len;j++)expected[model_base+j]=logical[j];
   bool actual=array_add(cells,&len,&cap,&base,&used,budget,value);
   CHECK(actual==admit);
   CHECK(len==model_len && cap==model_cap && base==model_base && used==model_used);
   for(unsigned j=0;j<31;j++){CHECK(cells[j]==expected[j]);}
   attempts++;
  }
 }
 printf("ARRAY_IR_STATE_PASS attempts=%u denials=%u\n",attempts,denials);
 return attempts==4579 && denials>0 ? 0:2;
}
`;
try{
 const src=join(root,'main.atto'),ir=join(root,'guest.ll'),harness=join(root,'state.c'),obj=join(root,'guest.o'),bin=join(root,'guest');
 writeFileSync(src,'fnc index():int{return 0;} pub fnc main():void{let mut Array<int> v = new Array<int>(); val int chosen=index(); v.add(1); return;}');
 writeFileSync(harness,c);ok(cli,[src,'-o',ir,'--emit-llvm']);
 const raw=readFileSync(ir,'utf8'),signature='define internal i1 @array_add(';
 assert.equal(raw.split(signature).length,2);
 const exposed=raw.replace(signature,'define i1 @array_add(');
 const guard='%budget_bad = icmp ugt i32 %charge, %budget';
 assert.equal(exposed.split(guard).length,2);
 function build(text,opt){
  writeFileSync(ir,text);ok('clang',[opt,'-c',ir,'-o',obj]);
  ok('objcopy',['--redefine-sym','main=atto_unused_main',obj]);
  ok('clang',[opt,harness,obj,'-o',bin]);
 }
 for(const opt of ['-O0','-O2']){
  build(exposed,opt);const r=ok(bin,[]);assert.match(r.stdout,/ARRAY_IR_STATE_PASS attempts=4579 denials=\d+/);console.log(opt,r.stdout.trim());
  build(exposed.replace(guard,'%budget_bad = icmp uge i32 %charge, %budget'),opt);
  const mutant=run(bin,[]);assert.equal(mutant.status,1);assert.match(mutant.stderr,/STATE_MISMATCH/);
 }
 console.log('ARRAY_IR_MUTANTS_CAUGHT=2');
}finally{rmSync(root,{recursive:true,force:true});}
