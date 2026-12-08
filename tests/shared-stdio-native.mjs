// Native LLVM AOT qualification using byte-identical shared spec inputs.
// This proves stdout bytes and exit status, not physical record boundaries.
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import {spawnSync} from 'node:child_process';

const [compilerArg, clang, corpus] = process.argv.slice(2);
assert.ok(compilerArg && clang && corpus, 'usage: node tests/shared-stdio-native.mjs COMPILER CLANG CORPUS');
const compiler = path.resolve(compilerArg);
const root = fileURLToPath(new URL('../', import.meta.url));
const raw = fs.readFileSync(corpus);
const blob = createHash('sha1').update('blob '+raw.length+'\0').update(raw).digest('hex');
assert.equal(blob, '5576bb41898bcad07854216ce9b06f91dc800c76');
const doc = JSON.parse(raw);
assert.equal(doc.positive.length, 41);
assert.equal(doc.negative.length, 3);
assert.equal(new Set([...doc.positive,...doc.negative].map(v=>v.id)).size,44);
const dir = fs.mkdtempSync(path.join(os.tmpdir(),'atto-shared-llvm-'));
const source = path.join(dir,'shared.atto');
const executable = path.join(dir,'guest');
const env = {...process.env, ORESLANG_LLVMC:compiler, CLANG:clang,
  ORES_NO_GC_IR_AUDIT:process.env.ORES_NO_GC_IR_AUDIT || path.join(path.dirname(compiler),'oreslang-no-gc-ir-audit'),
  ORESLANG_AOT_LTO:'off', ORESLANG_AOT_OBJECT_PIPELINE:'direct', ORESLANG_LLVM_AOT_PROFILE:'off'};
let positive=0,negative=0,failures=0;
const invoke=(cmd,args,extra={})=>{
  const r=spawnSync(cmd,args,{env,maxBuffer:8<<20,timeout:120000,...extra});
  assert.ifError(r.error);assert.equal(r.signal,null,'signal is not a semantic result');
  return r;
};
try {
  for(const opt of ['0','2']) for(const v of doc.positive) {
    try {
      fs.writeFileSync(source,v.source,'utf8');
      fs.rmSync(executable,{force:true});
      const built=invoke('bash',[path.join(root,'scripts/compile-aot.sh'),source,executable],
        {env:{...env,ORESLANG_LLVM_AOT_OPT_LEVEL:opt}});
      assert.equal(built.status,0,built.stderr.toString());
      assert.ok(fs.statSync(executable).isFile());
      const r=invoke(executable,[]);
      assert.equal(r.status,v.exit_code,r.stderr.toString());
      assert.equal(r.stdout.toString('hex'),v.stdout_utf8_hex);
      positive++;
    } catch(e) {failures++;console.error('CASE_FAILED',opt,v.id,String(e));}
  }
  for(const v of doc.negative) {
    try {
      fs.writeFileSync(source,v.source,'utf8');
      const r=invoke(compiler,['--target=host',source]);
      assert.equal(r.status,1,'expected compiler rejection, not infrastructure failure');
      assert.equal(r.stdout.length,0,'rejected guest emitted IR');
      assert.ok(r.stderr.length>0,'missing rejection diagnostic');
      negative++;
    } catch(e) {failures++;console.error('NEGATIVE_FAILED',v.id,String(e));}
  }
  console.log('LLVM_SHARED_STDIO_RECEIPT',JSON.stringify({blob,positive,negative,failures,scope:'native O0/O2 exact bytes and exit; record boundaries unobserved'}));
  assert.deepEqual([positive,negative,failures],[82,3,0]);
} finally {fs.rmSync(dir,{recursive:true,force:true});}
