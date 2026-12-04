// Actual compiler/IR/native guest gate. Fail on missing i32 ABI, not an i64 substitution.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {createHash} from 'node:crypto';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const compiler=resolve(process.argv[2]??'build/oreslang-llvmc');
const clang=process.argv[3]??'clang';
const raw=readFileSync(new URL('./fixtures/checked-i32-guarded-guest-v1.json',import.meta.url));
const hash=createHash('sha1').update('blob '+raw.length+'\0').update(raw).digest('hex');
assert.equal(hash,'feb5b7b3ddeb226af4a96005c87be33821390470');
const m=JSON.parse(raw);
assert.equal(m.status,'SOURCE_ONLY_UNATTESTED');
assert.equal(m.positive.length,10);assert.equal(m.negative.length,8);assert.equal(m.vectors.length,9);
const dir=mkdtempSync(join(tmpdir(),'atto-i32-native-'));
function run(exe,args) {
  const r=spawnSync(exe,args,{encoding:'utf8',timeout:30000});
  assert.ifError(r.error);return r;
}
function ok(r,label) {assert.equal(r.signal,null,label);assert.equal(r.status,0,label+' '+r.stderr);return r;}
const observer=join(dir,'observer.c');
writeFileSync(observer,`#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
extern int32_t atto_shared_i32(int32_t);
int main(int argc,char **argv) {
  if(argc!=2)return 65;
  char *end; errno=0; intmax_t n=strtoimax(argv[1],&end,10);
  if(errno||*end||n<INT32_MIN||n>INT32_MAX)return 65;
  int32_t v=atto_shared_i32((int32_t)n);
  printf("%" PRId32 "\\n",v);return 0;
}
`);
let values=0, traps=0, staticDenials=0;
const failures=[];
try {
 const invalid=[
  'pub fnc main(int x): i32 { return x; }',
  'pub fnc main(i32 x): int { return x; }',
  'pub fnc main(i32 x): i32 { return 2147483648; }',
  'pub fnc main(i32 x): i32 { return -2147483649; }',
  'pub fnc main(i32 x): i32 { const i32 x = 1; return x; }',
  'pub fnc main(i32 x): i32 { do if x < 0 then return missing; fi return x; }',
  'pub fnc main(i32 x): i32 { return x; } fnc f(){}',
  'pub fnc main(i32 x): i32 { return '+ '('.repeat(33)+'x'+')'.repeat(33)+'; }',
  'pub fnc main(i32 x): i32 { return '+ 'x+'.repeat(260)+'x; }',
  'pub fnc main(i32 x): i32 { return f(x); }',
 ];
 for(const [i,s] of invalid.entries()){
  const p=join(dir,'invalid-'+i+'.atto');writeFileSync(p,s);
  const r=run(compiler,['--experimental-static-checked-i32-v1',p]);
  assert.equal(r.status,1);assert.equal(r.signal,null);assert.equal(r.stdout,'');assert.match(r.stderr,/E_CHECKED_I32_SOURCE/);
 }
 console.log('LLVM_I32_SOURCE_DENIALS_PASS cases='+invalid.length);
 for(const [kind,cases] of [['positive',m.positive],['negative',m.negative]]) {
  for(const c of cases) {
   try {
   assert.match(c.id,/^[a-z0-9-]+$/);
   const src=join(dir,c.id+'.atto'),ir=join(dir,c.id+'.ll');
   writeFileSync(src,c.source);
   const compiled=run(compiler,['--experimental-static-checked-i32-v1',src]);
   if(kind==='negative') {
     // Reject only a specific checked-overflow diagnostic, not arbitrary syntax/type errors.
     assert.equal(compiled.status,1);assert.equal(compiled.signal,null);assert.equal(compiled.stdout,'');assert.match(compiled.stderr,/E_CHECKED_I32_UNPROVEN/,c.id);
     staticDenials++;continue;
   }
   ok(compiled,c.id+' compile');
   const text=compiled.stdout;
   assert.match(text,/^define\s+[^\n@]*\bi32\s+@main\(i32\b/m,c.id+' needs an actual signed i32 entry ABI');
   writeFileSync(ir,text);
   for(const opt of ['-O0','-O2']) {
    const obj=join(dir,c.id+opt+'.o'),renamed=join(dir,c.id+opt+'.renamed.o'),exe=join(dir,c.id+opt);
    ok(run(clang,[opt,'-Wno-override-module','-x','ir','-c',ir,'-o',obj]),'IR compile');
    ok(run('objcopy',['--redefine-sym','main=atto_shared_i32',obj,renamed]),'symbol rename');
    ok(run(clang,['-std=c11','-Wall','-Wextra','-Werror',observer,renamed,'-o',exe]),'native link');
    if(kind==='positive') {
      assert.equal(c.expected.length,m.vectors.length);
      for(const [i,x] of m.vectors.entries()){
        const observed=ok(run(exe,[String(x)]),c.id+' input '+x);
        assert.equal(observed.stderr,'');assert.equal(observed.stdout,String(c.expected[i])+'\n');values++;
      }
    } else {
      // Native trap observation is distinct from typed guest Error semantics.
      assert.match(text,/llvm\.(?:sadd|ssub|smul)\.with\.overflow\.i32/);
      assert.match(text,/llvm\.trap/);
      const observed=run(exe,[String(c.overflowWitness)]);
      assert.equal(observed.signal,'SIGILL',c.id+' overflow witness');
      assert.equal(observed.stdout,'');traps++;
    }
   }
   } catch(e) {
     const failure={id:c.id,kind,message:String(e.message)};
     failures.push(failure);
     console.error('CHECKED_I32_FIXTURE_FAILURE '+JSON.stringify(failure));
   }
  }
 }
 console.log(JSON.stringify({status:'NATIVE_I32_INVENTORY',values,traps,staticDenials,failures:failures.length,fixture:hash}));
 assert.equal(failures.length,0,'shared corpus has failed fixtures');
 assert.equal(values,180);
 assert.equal(staticDenials,8);assert.equal(traps,0);
 console.log(JSON.stringify({status:'NATIVE_I32_STATIC_SUBSET_EXECUTED',values,traps,staticDenials,fixture:hash}));
} finally {rmSync(dir,{recursive:true,force:true});}
