// Backend-internal native runtime-input correspondence, NOT an Atto source ABI.
// Compile exact shared source once; link generated object to an independent C driver.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
import {createHash} from 'node:crypto';
const [compilerArg,fixtureArg]=process.argv.slice(2);
assert.ok(compilerArg&&fixtureArg);
const compiler=resolve(compilerArg),root=resolve(fixtureArg);
const manifest=JSON.parse(readFileSync(join(root,'manifest.json'),'utf8'));
const dir=mkdtempSync(join(tmpdir(),'atto-llvm-sequence-runtime-'));
const run=(command,args)=>{
  const r=spawnSync(command,args,{encoding:'utf8',timeout:60000,maxBuffer:1024*1024});
  assert.ifError(r.error);assert.equal(r.signal,null,command);return r;
};
const ok=(cmd,args)=>{
  const r=run(cmd,args);assert.equal(r.status,0,cmd+': '+r.stderr);return r;
};
const driver=join(dir,'driver.c');
writeFileSync(driver,`#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <limits.h>
_Static_assert(LLONG_MAX == INT64_MAX, "requires signed 64-bit long long");
extern int atto_sequence_run(int64_t index);
int main(int argc, char **argv) {
    if (argc != 2) return 99;
    char *end = 0;
    errno = 0;
    long long v = strtoll(argv[1], &end, 10);
    if (errno || end == argv[1] || *end) return 99;
    return atto_sequence_run((int64_t)v);
}
`);
const inputs=[...Array.from({length:41},(_,i)=>BigInt(i-20)),
  -9223372036854775808n,-4294967296n,-2147483649n,-256n,
  255n,256n,2147483648n,4294967296n,9223372036854775807n];
let accepted=0,rejected=0,artifacts=0;
try{
  for(const id of ['array-write-frame','tuple-dynamic-read']){
    const c=manifest.cases.find(x=>x.id===id);assert.ok(c);assert.equal(c.path,id+'.atto');
    const file=join(root,c.path),bytes=readFileSync(file);
    assert.equal(createHash('sha1').update('blob '+bytes.length+'\0').update(bytes).digest('hex'),c.blob);
    const ir=join(dir,id+'.ll');
    ok(compiler,[file,'-o',ir,'--emit-llvm']);
    const text=readFileSync(ir,'utf8');
    assert.match(text,/define hidden i32 @atto_sequence_run\(i64 %selected\)/);
    assert.match(text,/icmp sge i64 %selected, 0/);
    assert.match(text,/icmp slt i64 %selected, [0-9]+/);
    assert.match(text,/switch i64 %selected/);
    for(const opt of ['-O0','-O2']){
      const obj=join(dir,id+opt+'.o'),exe=join(dir,id+opt);
      ok('clang',['-x','ir',opt,'-c',ir,'-o',obj]);
      // Rename only the generated entry symbol to permit an independent
      // driver main. The tested atto_sequence_run body is not rewritten.
      ok('objcopy',['--redefine-sym','main=atto_fixture_closed_main',obj]);
      ok('clang',[opt,driver,obj,'-o',exe]);artifacts++;
      for(const input of inputs){
        const r=run(exe,[String(input)]);assert.equal(r.stderr,'');
        let expected=null;
        if(id==='array-write-frame'&&input>=0n&&input<3n){
          const cells=[11,22,33];cells[Number(input)]=42;
          expected=[cells[0],42,cells[2]].join('\n')+'\n';
        }
        if(id==='tuple-dynamic-read'&&input>=0n&&input<2n){
          expected=[11,42][Number(input)]+'\n';
        }
        if(expected===null){assert.equal(r.status,10,id+' '+opt+' '+input);assert.equal(r.stdout,'');rejected++;}
        else{assert.equal(r.status,0,id+' '+opt+' '+input);assert.equal(r.stdout,expected);accepted++;}
      }
      console.log(JSON.stringify({id,opt,elf_sha256:createHash('sha256').update(readFileSync(exe)).digest('hex'),inputs:inputs.length}));
    }
  }
  assert.equal(artifacts,4);assert.equal(accepted,10);assert.equal(rejected,190);
  console.log('BOUNDED_SEQUENCE_EXTERNAL_INPUT_PASS artifacts=4 executions=200 accepted=10 rejected=190');
}finally{rmSync(dir,{recursive:true,force:true});}
