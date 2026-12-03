import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,existsSync,mkdtempSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
import {createHash} from 'node:crypto';
const [compilerArg,fixtureArg]=process.argv.slice(2);
assert.ok(compilerArg&&fixtureArg);
const compiler=resolve(compilerArg),root=resolve(fixtureArg);
const manifest=JSON.parse(readFileSync(join(root,'manifest.json'),'utf8'));
assert.equal(manifest.cases.length,12);
const dir=mkdtempSync(join(tmpdir(),'atto-llvm-sequence-'));
let positive=0,negative=0;
try{
  for(const c of manifest.cases){
    assert.match(c.id,/^[a-z0-9-]+$/); assert.equal(c.path,c.id+'.atto');
    const file=join(root,c.path),bytes=readFileSync(file);
    assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),c.blob);
    const out=join(dir,c.id);
    const b=spawnSync(compiler,[file,'-o',out],{encoding:'utf8',timeout:60000});
    assert.ifError(b.error);assert.equal(b.status,0,c.id+': '+b.stderr);assert.ok(existsSync(out));
    const elf=readFileSync(out);assert.equal(elf.subarray(0,4).toString('hex'),'7f454c46');
    const g=spawnSync(out,[],{encoding:'utf8',timeout:5000});
    assert.ifError(g.error);assert.equal(g.signal,null);assert.equal(g.stderr,'');
    if(c.expected.kind==='stdout'){assert.equal(g.status,0);assert.equal(g.stdout,c.expected.value);positive++;}
    else{assert.equal(g.status,10,'profile-local index rejection exit');assert.equal(g.stdout,c.expected.stdoutBeforeFailure);negative++;}
    console.log(JSON.stringify({id:c.id,elf_sha256:createHash('sha256').update(elf).digest('hex'),stdout:g.stdout,status:g.status}));
  }
  // Same protected function identities as the ordinary compiler checker.
  const fixture=manifest.cases.find(c=>c.id==='array-write-frame');
  const valid=readFileSync(join(root,fixture.path),'utf8');
  assert.match(valid,/fnc selector\(/);
  for(const name of ['And','Or','Xor','stdio','Ok','Err','Some','None']){
    const invalid=valid.replaceAll(/\bselector\b/g,name);
    const source=join(dir,'reserved-'+name+'.atto'),out=join(dir,'reserved-'+name);
    writeFileSync(source,invalid);
    const b=spawnSync(compiler,[source,'-o',out],{encoding:'utf8',timeout:60000});
    assert.ifError(b.error);assert.equal(b.signal,null);assert.notEqual(b.status,0,name);
    assert.ok(!existsSync(out),'reserved selector published native artifact: '+name);
  }
  console.log('RESERVED_SEQUENCE_SELECTOR_DENIALS=8');
  assert.equal(positive,2);assert.equal(negative,10);
  console.log('BOUNDED_SEQUENCE_NATIVE_PASS positive=2 index_denial=10 profile_local_exit=10');
}finally{rmSync(dir,{recursive:true,force:true});}
