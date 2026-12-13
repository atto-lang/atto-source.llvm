// Actual compiler -> LLVM IR -> native executable. Dynamic parameters prevent
// the test from being merely a constant-folding check.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {createHash} from 'node:crypto';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
const bytes=readFileSync(new URL('./fixtures/hardware-mailbox-predicate-v1.json',import.meta.url));
assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),'97b232054b6c68675c1fe49a293754ff46f0a0b5');
const corpus=JSON.parse(bytes),compiler=resolve(process.env.ATTO_LLVM||'build/oreslang-llvmc');
const dir=mkdtempSync(join(tmpdir(),'atto-llvm-mailbox-'));
function run(exe,args,expected=0){
 const r=spawnSync(exe,args,{cwd:dir,encoding:'utf8',timeout:30000});
 assert.ifError(r.error);assert.equal(r.signal,null);assert.equal(r.status,expected,r.stderr);return r;
}
try{
 const params=corpus.inputs.map(k=>'int '+k).join(',');
 const helpers=Object.entries(corpus.formulas).map(([name,expr])=>'fnc pred_'+name+'('+params+'):int { return '+expr+'; }').join('\n');
 const cases=corpus.rows.flatMap(row=>Object.keys(corpus.formulas).map(name=>({call:'pred_'+name+'('+corpus.inputs.map(k=>row.inputs[k]).join(',')+')',expected:row.expected[name]})));
 assert.equal(cases.length,96);
 function batch(rows,mutant=false){
  const src=join(dir,'guest.atto'),ll=join(dir,'guest.ll'),exe=join(dir,'guest');
  writeFileSync(src,helpers+'\npub fnc main():int {\n'+rows.map(({call,expected},i)=>'if '+call+' neq '+(mutant&&i===0?expected^1:expected)+' then return '+(i+1)+'; fi').join('\n')+'\nreturn 42; }');
  const ir=run(compiler,[src]).stdout;assert.match(ir,/\bor i64\b/);assert.match(ir,/\band i64\b/);assert.match(ir,/\bxor i64\b/);
  writeFileSync(ll,ir);run('clang',['-O2','-Wno-override-module','-x','ir',ll,'-o',exe]);const r=run(exe,[],mutant?1:42);assert.equal(r.stdout,'');assert.equal(r.stderr,'');
 }
 for(let i=0;i<cases.length;i+=12)batch(cases.slice(i,i+12));
 batch(cases.slice(0,12),true);
 for(const expr of ['true | false','1 | true','1 |','1 | | 2','| 1']){
  const src=join(dir,'bad.atto');writeFileSync(src,'pub fnc main():int { return '+expr+'; }');
  const r=spawnSync(compiler,[src],{cwd:dir,encoding:'utf8',timeout:30000});
  assert.ifError(r.error);assert.equal(r.signal,null);assert.notEqual(r.status,0);assert.ok(r.stderr.length>0);
 }
 console.log('HARDWARE_MAILBOX_LLVM_NATIVE_PASS cases=96 batches=8 negatives=5 mutant=1');
}finally{rmSync(dir,{recursive:true,force:true});}
