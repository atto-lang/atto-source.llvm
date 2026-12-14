import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,readFileSync,rmSync,existsSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
const corpus=JSON.parse(readFileSync(new URL('./fixtures/line-ending-guest-v1.json',import.meta.url),'utf8'));
assert.equal(corpus.schema,'atto-line-ending-guest-v1');
assert.equal(corpus.status,'TEST_PLAN_NOT_EXECUTED');
assert.equal(corpus.cases.length,12);
assert.equal(new Set(corpus.cases.map(c=>c.id)).size,12);
const compiler=resolve(process.argv[2]??'frontend/target/debug/attoc');
const scratch=mkdtempSync(join(tmpdir(),'atto-line-endings-'));
let positive=0,negative=0;
try{
  for(const c of corpus.cases){
    assert.match(c.id,/^[a-z-]+$/);
    assert.match(c.sourceHex,/^(?:[0-7][0-9a-f])+$/);
    const source=join(scratch,c.id+'.atto'),output=join(scratch,c.id+'.wasm');
    writeFileSync(source,Buffer.from(c.sourceHex,'hex'));
    const run=spawnSync(compiler,[source,'-o',output],{encoding:'utf8',timeout:10000});
    assert.ifError(run.error);
    assert.equal(run.signal,null,c.id);
    if(c.expected.kind==='return'){
      assert.equal(c.expected.value,42,c.id);
      assert.equal(run.status,0,c.id+' '+run.stderr);
      const {instance}=await WebAssembly.instantiate(readFileSync(output),{});
      assert.equal(instance.exports.main(),42n,c.id);
      positive++;
    }else{
      assert.deepEqual(c.expected,{kind:'reject',phase:'compile'});
      assert.equal(run.status,1,c.id+' '+run.stderr);
      assert.match(run.stderr,/E_COMMENT/,c.id);
      assert.equal(existsSync(output),false,c.id);
      negative++;
    }
  }
  assert.equal(positive,9);assert.equal(negative,3);
  console.log(JSON.stringify({positive,negative}));
}finally{rmSync(scratch,{recursive:true,force:true});}
