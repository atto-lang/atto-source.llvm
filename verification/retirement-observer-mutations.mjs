// HOST_ONLY actual-source mutation tests. Compile errors and hangs do not count.
import {mkdtempSync,cpSync,readFileSync,writeFileSync,rmSync,mkdirSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,dirname} from 'node:path';
import {spawnSync} from 'node:child_process';
import assert from 'node:assert/strict';
const p=process.argv[2],native=p==='llvm'||p==='forge';
const cfg={
js:['src','tests/physical-receipt-serial-product.test.mjs','pool-retirement-registry-v1.mjs'],
llvm:['src/main/cpp/oreslang/runtime','tests/physical_receipt_race_product_test.cpp','PoolRetirementRegistryV1.hpp'],
forge:['runtime','verification/physical_receipt_race_product_test.cpp','PoolRetirementRegistryV1.hpp'],
java:['src/main/java/dev/oreslang/runtime','tests/PhysicalReceiptRaceProductSmoke.java','PoolRetirementRegistryV1.java'],
net:['runtime/Ores.Net.Runtime','verification/PhysicalReceiptRaceProduct','PoolRetirementRegistryV1.cs']
}[p];
assert.ok(cfg);
const [src,test,leaf]=cfg,file=src+'/'+leaf;
const mutations=native?[
 ['cancel-refund','slot->stage=PhysicalStage::Cancelled;return true;','slot->stage=PhysicalStage::Free;return true;'],
 ['ignore-live-receipt','for(const auto& slot:physical_)if(slot.stage!=PhysicalStage::Free)return false;','// omit receipt gate'],
 ['ignore-callback-debt','if(!clean||physical_failed_)return false;\n        for(const auto& slot:physical_)if(slot.stage!=PhysicalStage::Free)return false;\n        if(!ledger_->try_retire())return false;','(void)clean; if(physical_failed_)return false;\n        for(const auto& slot:physical_)if(slot.stage!=PhysicalStage::Free)return false;']
]:p==='js'?[
 ['cancel-refund',"this.#physical.set(token,'cancelled');return true;","this.#physical.delete(token);return true;"],
 ['ignore-live-receipt','if(!clean||this.#physicalFailed||this.#physical.size!==0)return false;','if(!clean||this.#physicalFailed)return false;'],
 ['ignore-callback-debt','if(!clean||this.#physicalFailed||this.#physical.size!==0)return false;\n    if(!this.#ledger.tryRetire())return false;','if(this.#physicalFailed||this.#physical.size!==0)return false;\n    void clean;']
]:p==='java'?[
 ['cancel-refund','physical.put(ticket,Phase.CANCELLED);return true;','physical.remove(ticket);return true;'],
 ['ignore-live-receipt','if(!clean||physical_failed||!physical.isEmpty()||!ledger.try_retire())return false;','if(!clean||physical_failed||!ledger.try_retire())return false;'],
 ['ignore-callback-debt','if(!clean||physical_failed||!physical.isEmpty()||!ledger.try_retire())return false;','if(physical_failed||!physical.isEmpty())return false;']
]:[
 ['cancel-refund','physical[ticket.Index].Phase=PhysicalPhase.Cancelled;return true;','physical[ticket.Index].Phase=PhysicalPhase.Free;return true;'],
 ['ignore-live-receipt','foreach(var slot in physical)if(slot.Phase!=PhysicalPhase.Free)return false;','// omit receipt gate'],
 ['ignore-callback-debt','if(!clean||work!=0||ioBytes!=0||handlers.Count!=0||physicalFailed)return false;','if(physicalFailed)return false; _=clean;']
];
const root=mkdtempSync(join(tmpdir(),'atto-retirement-mutations-'));
function run(cmd,args,cwd){
 const r=spawnSync(cmd,args,{cwd,encoding:'utf8',timeout:120000,maxBuffer:8*1024*1024});assert.ifError(r.error);return r;
}
function compile(cmd,args,cwd){
 const r=run(cmd,args,cwd);assert.equal(r.status,0,r.stdout+'\n'+r.stderr);assert.equal(r.signal,null);
}
function copy(path,dest){const to=join(dest,path);mkdirSync(dirname(to),{recursive:true});cpSync(path,to,{recursive:true});}
function execute(dest){
 if(p==='js')return run(process.execPath,['--test',test],dest);
 if(native){
  compile(process.env.CXX||'g++',['-std=c++17','-O1','-g','-pthread','-Wall','-Wextra','-Werror','-I'+src,test,'-o','race'],dest);
  return run('./race',[],dest);
 }
 if(p==='java'){
  mkdirSync(join(dest,'classes'));
  compile('javac',['-Xlint:all','-Werror','-d','classes',...['ActorRetirementLedgerV1','ActorPooledIoV1','PoolRetirementRegistryV1'].map(x=>src+'/'+x+'.java'),test],dest);
  return run('java',['-cp','classes','dev.oreslang.runtime.PhysicalReceiptRaceProductSmoke'],dest);
 }
 compile('dotnet',['build',test+'/PhysicalReceiptRaceProduct.csproj','-c','Release','-o','out'],dest);
 return run('dotnet',['out/PhysicalReceiptRaceProduct.dll'],dest);
}
try{
 const original=readFileSync(file,'utf8');
 for(const [name,before,after] of [['baseline',null,null],...mutations]){
  const dest=join(root,name);mkdirSync(dest);
  const files=p==='js'?['actor-retirement-ledger-v1.mjs','actor-pooled-io-v1.mjs',leaf]:
   native?['ActorRetirementLedgerV1.hpp','ActorPooledIoV1.hpp',leaf]:
   p==='java'?['ActorRetirementLedgerV1.java','ActorPooledIoV1.java',leaf]:[leaf];
  for(const x of files)copy(src+'/'+x,dest);
  if(p==='net')copy(test+'/PhysicalReceiptRaceProduct.csproj',dest),copy(test+'/Program.cs',dest);
  else copy(test,dest);
  if(before!==null){
   assert.equal(original.split(before).length,2,'nonunique mutation anchor: '+name);
   writeFileSync(join(dest,file),original.replace(before,after));
  }
  const r=execute(dest),out=r.stdout+'\n'+r.stderr;
  if(name==='baseline'){
   assert.equal(r.status,0,out);assert.equal(r.signal,null);
   assert.match(out,/RETIREMENT_OBSERVER_(?:CALLBACK_)?PASS/);
  }else{
   if(p==='js'){assert.equal(r.status,1,out);assert.equal(r.signal,null);assert.match(out,/ERR_ASSERTION/);}
   else if(native){assert.equal(r.signal,'SIGABRT',out);assert.match(out,/receipt race invariant/);}
   else if(p==='java'){assert.equal(r.status,1,out);assert.equal(r.signal,null);assert.match(out,/AssertionError: physical arbitration/);}
   else {assert.ok(r.signal==='SIGABRT'||r.status===134,out);assert.match(out,/Exception: physical arbitration/);}
   console.log('MUTATION_DETECTED '+name);
  }
 }
 assert.equal(readFileSync(file,'utf8'),original);
 console.log('ACTUAL_REGISTRY_MUTATIONS_PASS profile='+p+' controls='+mutations.length);
}finally{rmSync(root,{recursive:true,force:true});}
