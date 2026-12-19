// Observe real native Result records, not an expected-outcome-derived trap label.
// Usage: node tests/closed_remainder_receipt.mjs COMPILER AUDITOR CORPUS_DIRECTORY
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {join,resolve,dirname} from 'node:path';
import {fileURLToPath} from 'node:url';
import {tmpdir} from 'node:os';
import {spawnSync} from 'node:child_process';
assert.ok(process.argv.length===5||(process.argv.length===6&&process.argv[5]==='--dynamic'));
const dynamic=process.argv.length===6;
const [compiler,auditor,corpus]=process.argv.slice(2,5).map(x=>resolve(x));
const runtime=resolve(dirname(fileURLToPath(import.meta.url)),'../src/main/cpp/oreslang/runtime/NativeRecordRegion.c');
const stringRuntime=join(dirname(runtime),'NativeStringRegion.c');
const sha=b=>createHash('sha256').update(b).digest('hex');
const expected=readFileSync(join(corpus,'expected.tsv'),'utf8');
assert.equal(sha(expected),'e0005d15b6533df2353445992528dbbb77267b7b1625c3b5c762e7ef7c513ae1');
const manifest=readFileSync(join(corpus,'SHA256SUMS'),'utf8');
assert.equal(sha(manifest),'960db893723d79d91d1814a43d77714c4285def1da0cf8271c02d233ec5b2d4b');
const files=new Map();
for(const line of manifest.trimEnd().split('\n')){
  const m=/^([0-9a-f]{64})  (case-\d{3}\.atto|expected\.tsv)$/.exec(line);
  assert.ok(m&&!files.has(m[2]));
  const bytes=readFileSync(join(corpus,m[2]));
  assert.equal(sha(bytes),m[1]);files.set(m[2],bytes);
}
assert.equal(files.size,169);
const cases=[];
for(const [i,row] of expected.trimEnd().split('\n').entries()){
  const [id,want]=row.split('\t');
  assert.equal(id,'case-'+String(i).padStart(3,'0'));
  const source=files.get(id+'.atto').toString('utf8');
  const m=/^fnc checked\(int x, int y\): int \{ return (.+); \}\npub fnc main\(\): int \{ return checked\((-?\d+), (-?\d+)\); \}\n$/.exec(source);
  assert.ok(m,id);
  if(i===167){assert.equal(m[1],'(Integer.mod(x, y) eq 2) ? 17 : 2');continue;}
  // Closed literal specialization, explicitly NOT original dynamic corpus.
  const literal=v=>v==='-9223372036854775808'?'(-9223372036854775807 - 1)':'('+v+')';
  const expr=m[1].replace(/\b[xy]\b/g,v=>literal(v==='x'?m[2]:m[3]));
  cases.push({id,expr,want,dynamicExpr:m[1],args:literal(m[2])+', '+literal(m[3])});
}
cases.push({id:'first-overflow',expr:'(9223372036854775807 + 1) + Integer.rem(42, 0)',want:'OVERFLOW',dynamicExpr:'(x + 1) + Integer.rem(42, y)',args:'9223372036854775807, 0'});
cases.push({id:'first-zero',expr:'Integer.mod(42, 0) + (9223372036854775807 + 1)',want:'ZERO',dynamicExpr:'Integer.mod(42, y) + (x + 1)',args:'9223372036854775807, 0'});
assert.equal(cases.length,169);
const tmp=mkdtempSync(join(tmpdir(),'atto-closed-receipt-'));
const observer=join(tmp,'observer.c'),input=join(tmp,'guest.atto'),ir=join(tmp,'guest.ll'),exe=join(tmp,'guest');
writeFileSync(observer,'#include <stdint.h>\n#include <inttypes.h>\n#include <stdio.h>\n#include <stdlib.h>\n'+
'extern int64_t __real_ores_record_new(int64_t,int64_t,const int64_t*);\n'+
'extern int64_t ores_record_get(int64_t,int64_t,int64_t);\n'+
'extern int64_t ores_record_check_shape(int64_t,int64_t,int64_t);\n'+
'int64_t __wrap_ores_record_new(int64_t schema,int64_t fields,const int64_t* values){\n'+
' int64_t h=__real_ores_record_new(schema,fields,values);\n'+
' if(h<=0||fields!=3||ores_record_check_shape(h,schema,3)!=0) abort();\n'+
' int64_t tag=ores_record_get(h,schema,0),ok=ores_record_get(h,schema,1),err=ores_record_get(h,schema,2);\n'+
' if(printf("RESULT\\t%" PRId64 "\\t%" PRId64 "\\t%" PRId64 "\\n",tag,ok,err)<0) abort();\n'+
' return h;\n}\n');
function run(cmd,args,status=0){
  const p=spawnSync(cmd,args,{encoding:'utf8',timeout:60000,maxBuffer:8*1024*1024});
  assert.ifError(p.error);assert.equal(p.signal,null,cmd);assert.equal(p.status,status,cmd+': '+p.stderr?.slice(0,1500));return p.stdout;
}
const receipts=[],failures=[];let values=0,zero=0,overflow=0;
try{
  for(const {id,expr,want,dynamicExpr,args} of cases){
    const source=dynamic ?
      'fnc checked(int x, int y): int {\n  val Result<int, Error> wrapped = trap! ('+dynamicExpr+');\n  return wrapped.is_err() ? wrapped.unwrap_or(42) : 42;\n}\npub fnc main(): int { return checked('+args+'); }\n' :
      'pub fnc main(): int {\n  val Result<int, Error> wrapped = trap! ('+expr+');\n  return wrapped.is_err() ? wrapped.unwrap_or(42) : 42;\n}\n';
    writeFileSync(input,source);
    try{
      const emitted=run(compiler,['--target=host',input]);
      assert.ok(emitted.includes('@ores_record_new('));
      writeFileSync(ir,emitted);
      run(auditor,[ir]);
      for(const opt of ['0','2']){
        try{
          // No IR rewriting. The linker interposes only the allocation call,
          // forwards it unchanged, then reads the real stored record.
          // Match the production AOT driver's runtime dependency selection.
          const runtimeSources=[runtime];
          if(/^declare .*@ores_string_/m.test(emitted)) runtimeSources.push(stringRuntime);
          run('clang',['-O'+opt,'-Wno-override-module','-x','ir',ir,'-x','c','-std=c11',...runtimeSources,observer,'-Wl,--wrap=ores_record_new','-o',exe]);
          const result=run(exe,[],42);
          const match=/^RESULT\t([01])\t(-?\d+)\t(\d+)\n$/.exec(result);
          assert.ok(match,'expected exactly one observed result record: '+result);
          const [,tag,ok,err]=match;let actual;
          if(tag==='0'){assert.equal(err,'0');actual='VALUE:'+ok;values++;}
          else{assert.equal(ok,'0');if(err==='65537'){actual='OVERFLOW';overflow++;}else if(err==='65538'){actual='ZERO';zero++;}else throw Error('unknown error ID '+err);}
          assert.equal(actual,want);
          receipts.push([id,opt,actual,sha(source),sha(emitted)].join('\t'));
        }catch(e){failures.push({id,opt,detail:String(e.message).slice(0,1000)});}
      }
      assert.equal(readFileSync(input,'utf8'),source);
      assert.equal(readFileSync(ir,'utf8'),emitted);
    }catch(e){failures.push({id,stage:'emit-audit',detail:String(e.message).slice(0,1000)});}
  }
  for(const f of failures.slice(0,25))console.log(JSON.stringify(f));
  console.log(JSON.stringify({kind:'LLVM_CLOSED_TRAP_RECORD_OBSERVATION',cases:169,executions:receipts.length,values,zero,overflow,failures:failures.length,receipt_sha256:sha(receipts.join('\n')+'\n'),original_dynamic_corpus:false,operand_profile:dynamic?'dynamic':'closed'}));
  assert.equal(failures.length,0);
  assert.equal(receipts.length,338);assert.equal(values,290);assert.equal(zero,42);assert.equal(overflow,6);
  for(const [name,bytes] of files)assert.equal(sha(readFileSync(join(corpus,name))),sha(bytes));
  console.log('LLVM_'+(dynamic?'DYNAMIC':'CLOSED')+'_TRAP_RECORD_PASS cases=169 actual_executions=338 typed_identity=true first_fault=true');
}finally{rmSync(tmp,{recursive:true,force:true});}
