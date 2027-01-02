// Exercise the actual native entry. GNU ld wraps the host allocator so an
// early return, double free, leaked arena or premature publication fails.
import assert from 'node:assert/strict';
import {mkdtempSync,rmSync,writeFileSync,existsSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';

const compiler=resolve(process.argv[2]);
const tmp=mkdtempSync(join(tmpdir(),'llvm-arrays-'));
const input=join(tmp,'case.atto'), ir=join(tmp,'case.ll'), exe=join(tmp,'test');
const host=join(tmp,'test.c');
function run(cmd,args){
  const result=spawnSync(cmd,args,{encoding:'utf8',timeout:30000});
  assert.ifError(result.error);
  assert.equal(result.signal,null,result.stderr);
  assert.equal(result.status,0,result.stderr);
}
function check(source,want,code=0,limit=1048576){
  writeFileSync(input,source);
  rmSync(ir,{force:true});
  run(compiler,[input,'-o',ir]);
  writeFileSync(host,[
    '#include <assert.h>',
    '#include <stdint.h>',
    '#include <stdlib.h>',
    'extern int32_t atto_array_run(int64_t, int64_t *);',
    'extern void *__real_calloc(size_t, size_t);',
    'extern void __real_free(void *);',
    'static volatile int allocations, releases, deny; static void *volatile live;',
    'void *__wrap_calloc(size_t n, size_t s) {',
    '  assert(!live); if(deny) return NULL;',
    '  live=__real_calloc(n,s); assert(live); ++allocations; return live;',
    '}',
    'void __wrap_free(void *p) {',
    '  assert(p && p==live); ++releases; live=NULL; __real_free(p);',
    '}',
    'int main(void){',
    '  int64_t result=-777;',
    '  assert(atto_array_run(1048577,&result)==3 && result==-777);',
    '  assert(atto_array_run(-1,&result)==3 && result==-777);',
    '  assert(atto_array_run(1048576,NULL)==3);',
    '  assert(allocations==0);',
    '  deny=1; assert(atto_array_run(1048576,&result)==3 && result==-777); deny=0;',
    '  for(int i=1;i<=32;i++){',
    '    result=-777;',
    '    assert(atto_array_run('+limit+',&result)=='+code+');',
    '    assert(result=='+(code===0?want:-777)+');',
    '    assert(allocations==i && releases==i && !live);',
    '  }',
    '}',
  ].join('\n'));
  for(const opt of ['-O0','-O2']){
    run('clang',[opt,'-Wno-override-module','-fno-builtin-calloc','-fno-builtin-free',
                 ir,host,'-Wl,--wrap=calloc,--wrap=free','-o',exe]);
    console.log(opt,source,limit,code);
    run(exe,[]);
  }
}
function deny(source,code){
  writeFileSync(input,source);
  rmSync(ir,{force:true});
  const p=spawnSync(compiler,[input,'-o',ir],{encoding:'utf8',timeout:20000});
  assert.ifError(p.error);
  assert.equal(p.status,1,p.stderr);
  assert.ok(p.stderr.includes(code),p.stderr);
  assert.ok(!existsSync(ir));
}
try{
  const index='fnc sample(Array<float> a, int i): int { if a[i] eq 1.5 do return 42; fi return 9; }';
  const read=i=>index+' pub fnc main(): int { val a = [1.5]; return sample(a,'+i+'); }';
  check(read('0'),42,0,32);
  check(read('0'),0,3,31);
  check(read('0'),0,3,0);
  for(const bad of ['-1','1','4294967296','(-9223372036854775807 - 1)','9223372036854775807'])
    check(read(bad),0,10);
  check('pub fnc main(): int { val a = [1.0]; let int i = 4294967296; a[i] = 0.0; return 0; }',0,10);
  check('pub fnc main(): int { val a = [1.0]; let int i = 9223372036854775807; return i + a.size; }',0,1);
  const growth='pub fnc main(): int { val a = new Array<float>(); for (let int i = 0; i < 6; set i <- i+1) { a.add(1.5); } return a.size; }';
  check(growth,6,0,88);
  check(growth,0,3,87);
  check('pub fnc main(): int { val a = [2.0]; val b = [3.0]; a.add(4.0); val c = copy! a; c[0] = 9.0; if a[0] neq 2.0 || b[0] neq 3.0 || c[1] neq 4.0 do return 1; fi return 42; }',42);
  deny('fnc change(mut Array<float> a, Array<float> b): void { a[0] = b[0]; } pub fnc main(): int { val a = [1.0]; change(borrow! a,a); return 0; }','E_BORROW');
  deny('pub fnc main(): int { let a = [1.0]; let b = a; return a.size+b.size; }','E_MOVED');
  deny('pub fnc main(): int { val a = [1.0]; stdio.println(a.size); return 0; }','E_CHECKED_IR_PROFILE');
  deny('fnc rec(int i): int { return rec(i); } pub fnc main(): int { val a = [1.0]; return rec(a.size); }','E_ARRAY_IR');
  console.log('LLVM_ARRAY_LIFETIME_PASS cases=13 calls=832 rejections=4 injected_failures=26');
}finally{rmSync(tmp,{recursive:true,force:true});}
