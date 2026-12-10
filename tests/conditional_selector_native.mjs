import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
import {selectorCases} from './fixtures/conditional-return-selector-corpus.mjs';
assert.equal(process.argv.length,4);
const compiler=resolve(process.argv[2]),clang=process.argv[3];
const cases=selectorCases();
assert.equal(cases.length,318);
assert.equal(new Set(cases.map(c=>c.id)).size,318);
const dir=mkdtempSync(join(tmpdir(),'llvm-selector-'));
const input=join(dir,'main.atto'),ir=join(dir,'main.ll'),exe=join(dir,'guest');
function invoke(cmd,args){const r=spawnSync(cmd,args,{cwd:dir,encoding:'utf8',timeout:30000,maxBuffer:8*1024*1024});assert.ifError(r.error);assert.equal(r.signal,null);return r;}
function run(cmd,args){const r=invoke(cmd,args);assert.equal(r.status,0,r.stderr);return r.stdout;}
function execute(c,expected,exit){
  // Preserve the canonical choose body and call. Only adapt the OS exit
  // boundary: compare the full i64 inside a guest wrapper, never low bytes.
  const header='pub fnc main(): int {';
  assert.equal(c.source.split(header).length,2,c.id);
  assert.match(expected,/^-?\d+$/);
  const source=c.source.replace(header,'fnc selector_value(): int {')+
    '\npub fnc main(): int { if selector_value() eq '+expected+' then return 0; fi return 17; }\n';
  writeFileSync(input,source);
  const emitted=run(compiler,['--target=host',input]);
  assert.ok(emitted.trim(),c.id);
  writeFileSync(ir,emitted);
  for(const opt of ['-O0','-O2']){
    run(clang,[opt,'-x','ir',ir,'-o',exe]);
    const result=invoke(exe,[]);
    assert.equal(result.status,exit,c.id+' '+opt+' '+result.stderr);
    assert.equal(result.stdout,'',c.id);
    assert.equal(result.stderr,'',c.id);
  }
}
let positive=0,negative=0;
try {
  // Wrong oracle must fail for full-width signed endpoint, not just low byte.
  const control=cases.find(c=>c.id==='length-1-probe-0');
  assert.ok(control);
  execute(control,(BigInt(control.expectedReturn)+256n).toString(),17);
  for(const c of cases){
    if(c.expect==='reject'){
      writeFileSync(input,c.source);
      const r=invoke(compiler,['--target=host',input]);
      assert.ok(r.status>0,c.id);assert.equal(r.stdout,'',c.id);assert.ok(r.stderr.trim(),c.id);
      execute(control,control.expectedReturn,0);
      negative++;
    }else{
      assert.equal(c.expect,'accept');
      execute(c,c.expectedReturn,0);positive++;
    }
  }
  assert.equal(positive,314);assert.equal(negative,4);
  console.log('LLVM_SHARED_SELECTOR_PASS accepted='+positive+' rejected='+negative+' native='+2*positive+' source_wrapper=true');
}finally{rmSync(dir,{recursive:true,force:true});}
