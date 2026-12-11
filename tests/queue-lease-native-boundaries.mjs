import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,writeFileSync,readFileSync,rmSync,realpathSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {boundaryGuests} from '../contracts/queue-delivery-v1/boundary-guests.mjs';
import {observeNativeIR,observerC} from './llvm-full-width-observer.mjs';

const [mode,compilerPath]=process.argv.slice(2);
assert.ok(['llvm','forge'].includes(mode)&&compilerPath);
const compiler=realpathSync(compilerPath);
const corpus=boundaryGuests(readFileSync('contracts/queue-delivery-v1/lease-guards.atto','utf8'));
assert.equal(corpus.baselineCases,140);
assert.equal(corpus.baselineGuests,20);
assert.equal(corpus.controls,4);
assert.equal(corpus.admitted,51);
assert.equal(corpus.guests.length,24);
assert.equal(new Set(corpus.guests.map(g=>g.name)).size,24);
assert.equal(corpus.guests.filter(g=>g.expected===42n).length,20);
assert.equal(corpus.guests.filter(g=>g.expected===1n).length,4);
let digest=0xcbf29ce484222325n;
for(const g of corpus.guests){
  assert.match(g.name,/^[a-z_]+-[0-6](?:-wrong-oracle)?$/);
  assert.equal(g.expected,g.name.endsWith('-wrong-oracle')?1n:42n);
  assert.equal(g.cases,7);
  for(const byte of Buffer.from(g.name+'\0'+g.expected+'\0'+g.source+'\0'))digest=BigInt.asUintN(64,(digest^BigInt(byte))*0x100000001b3n);
}
assert.equal(digest.toString(16),'1f8cea124e320fac');
function run(cmd,args,expected,label,timeout=30000){
  const p=spawnSync(cmd,args,{encoding:'utf8',timeout,maxBuffer:8*1024*1024});
  assert.ok(!p.error&&!p.signal,label+' infrastructure: '+(p.error??p.signal));
  assert.equal(p.status,expected,label+': '+p.stderr);
  return p.stdout;
}
let executions=0;
for(const g of corpus.guests){
  const dir=mkdtempSync(join(tmpdir(),'atto-native-queue-'));
  try{
    const input=join(dir,'main.atto'),binary=join(dir,'guest');
    writeFileSync(input,g.source);
    if(mode==='llvm'){
      const ir=run(compiler,[input],0,g.name+' compile');
      assert.ok(ir.trim(),g.name+' empty IR');
      const ll=join(dir,'guest.ll'),observer=join(dir,'observer.c');writeFileSync(ll,observeNativeIR(ir));writeFileSync(observer,observerC);
      for(const opt of ['O0','O2']){
        run('clang',['-'+opt,'-Werror','-Wno-override-module','-x','ir',ll,'-x','c',observer,'-o',binary],0,g.name+' '+opt+' link');
        assert.equal(run(binary,[],0,g.name+' '+opt+' execute',10000),g.expected+'\n',g.name+' full-width result');
        executions++;
      }
    }else{
      const asm=run(compiler,['emit-call-asm','x86_64',input],0,g.name+' compile');
      assert.ok(asm.trim(),g.name+' empty assembly');
      const s=join(dir,'guest.s'),driver=join(dir,'driver.cpp');
      writeFileSync(s,asm);
      writeFileSync(driver,'#include <cstdint>\n#include <iostream>\nextern "C" std::int64_t oresforge_entry();\nint main(){std::cout << oresforge_entry() << \'\\n\';}\n');
      run('c++',['-Wall','-Wextra','-Werror','-x','assembler',s,'-x','c++',driver,'-o',binary],0,g.name+' link');
      assert.equal(run(binary,[],0,g.name+' execute',10000),g.expected+'\n',g.name+' result');
      executions++;
    }
  }finally{rmSync(dir,{recursive:true,force:true});}
}
assert.equal(executions,mode==='llvm'?48:24);
console.log('QUEUE_LEASE_NATIVE_BOUNDARY_PASS mode='+mode+' cases=140 admitted=51 guests=20 wrong_oracle_controls=4 executions='+executions+' digest='+digest.toString(16));
