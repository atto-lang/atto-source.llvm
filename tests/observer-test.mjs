import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {observeNativeIR,observerC} from './llvm-full-width-observer.mjs';
function sample(v){return `define i64 @__oreslang_guest_main() {\n  ret i64 ${v}\n}\ndefine i32 @main() {\n  %v = call i64 @__oreslang_guest_main()\n  %ok = icmp ule i64 %v, 255\n  %n = trunc i64 %v to i32\n  %r = select i1 %ok, i32 %n, i32 1\n  ret i32 %r\n}\n`;}
function run(cmd,args){const p=spawnSync(cmd,args,{encoding:'utf8',timeout:10000});assert.ok(!p.error&&!p.signal,String(p.error??p.signal));return p;}
const values=[0n,1n,42n,255n,256n,257n,298n,-1n,-(1n<<63n),(1n<<63n)-1n];
let executions=0,aliases=0;
const dir=mkdtempSync(join(tmpdir(),'atto-observer-'));
try{
  const ll=join(dir,'guest.ll'),c=join(dir,'observer.c'),bin=join(dir,'guest');writeFileSync(c,observerC);
  for(const v of values){const src=sample(v);for(const opt of ['-O0','-O2']){
    writeFileSync(ll,src);let p=run('clang',[opt,'-Wno-override-module',ll,'-o',bin]);assert.equal(p.status,0,p.stderr);
    p=run(bin,[]);assert.equal(p.status,v>=0n&&v<=255n?Number(v):1);if(v!==1n&&p.status===1)aliases++;
    const adapted=observeNativeIR(src);assert.equal(adapted.replace('define i32 @__atto_observed_os_wrapper()','define i32 @main()'),src);
    writeFileSync(ll,adapted);p=run('clang',[opt,'-Wno-override-module',ll,c,'-o',bin]);assert.equal(p.status,0,p.stderr);
    p=run(bin,[]);assert.deepEqual([p.status,p.stdout,p.stderr],[0,v+'\n','']);executions++;
  }}
  const s=sample(42n);for(const bad of [s.replace('define i32 @main()','define i32 @other()'),s.replace('define i64 @__oreslang_guest_main()','define i32 @__oreslang_guest_main()'),s+'\n; @main\n',s+'\n; @__atto_observed_os_wrapper\n',s.replace('call i64 @__oreslang_guest_main()','call i64 @other()')])assert.throws(()=>observeNativeIR(bad));
}finally{rmSync(dir,{recursive:true,force:true});}
console.log(`OBSERVER_SELFTEST_PASS full_width=${executions} legacy_status_one_aliases=${aliases} rejected_shapes=5`);
