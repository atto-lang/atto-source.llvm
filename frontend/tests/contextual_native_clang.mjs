// Real frontend -> checked C -> LLVM IR and linked native guest, not a host evaluator.
import assert from 'node:assert/strict';
import {mkdtemp,readFile,writeFile,rm,stat} from 'node:fs/promises';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const compiler=resolve(process.env.ATTOC??'target/debug/attoc');
const dir=await mkdtemp(join(tmpdir(),'atto-context-native-'));
const run=(exe,args)=>{const r=spawnSync(exe,args,{encoding:'utf8',timeout:30000});assert.ifError(r.error);assert.equal(r.signal,null);assert.ok(Number.isInteger(r.status));return r;};
const ok=(exe,args)=>{const r=run(exe,args);assert.equal(r.status,0,r.stderr);return r;};
const declaration='define class Scale as pub static fnc apply::(int factor, int offset)(int value) -> int { return factor * value + offset; } end ';
const program=b=>declaration+'fnc main() -> int { '+b+' }';
const cases=[
 'return Scale::(5,7).apply(7);',
 'return Scale::(offset=7,factor=5).apply(7);',
 'let n = 5; const x = Scale::(offset=7,factor=n); const y = x; set n = 9; return y.apply(7);',
 'const x = Scale::(2,1); const y = Scale::(3,6); return x.apply(7)+y.apply(7);'
];
try {
 const host=join(dir,'host.c');
 await writeFile(host,'#include <stdint.h>\n#include <stdlib.h>\nextern int64_t atto_guest_main(void);\n_Noreturn void atto_panic(int32_t n){exit(n+100);}\nint main(void){for(int i=0;i<100;i++)if(atto_guest_main()!=42)return 1;return 0;}\n');
 for(const [i,body] of cases.entries()){
  const input=join(dir,i+'.atto'),c=join(dir,i+'.c');
  await writeFile(input,program(body));
  ok(compiler,['--emit=contextual-native-c',input,'-o',c]);
  for(const opt of ['-O0','-O2']){
   const ir=c+opt+'.ll',bin=c+opt;
   ok('clang',['-std=gnu11',opt,'-S','-emit-llvm',c,'-o',ir]);
   const llvm=await readFile(ir,'utf8');
   assert.match(llvm,/define[^\n]*@atto_guest_main\(/);
   assert.doesNotMatch(llvm,/@(?:malloc|calloc|realloc|free|GC_[A-Za-z_]+|atto_alloc)\b/);
   assert.doesNotMatch(llvm,/\b(?:call|invoke)\s+[^\n]*%[\w.]+\(/);
   ok('clang',['-std=gnu11',opt,'-fsanitize=undefined','-fno-sanitize-recover=all',c,host,'-o',bin]);
   ok(bin,[]);
   console.log('CONTEXTUAL_NATIVE_PASS',i,opt,100);
  }
 }
 const bad=[
  program('return Scale::(offset=7,offset=5).apply(7);'),
  program('const x = Scale::(5,7); return x;'),
  program('return 42; const x = Scale::(5,7);'),
  program('return main();'),
  program('return Scale::(5,7).apply(7);').replace('factor * value + offset','main()'),
  program('return Scale::(5,7).apply(7);').replace('int factor','Arena factor'),
  program('return Scale::(5,7).apply(7);').replace('factor * value + offset','factor / value'),
  'fnc main() -> int { return 42; }'
 ];
 for(const [i,s] of bad.entries()){
  const input=join(dir,'bad'+i+'.atto'),c=input+'.c';
  await writeFile(input,s);
  const r=run(compiler,['--emit=contextual-native-c',input,'-o',c]);
  assert.equal(r.status,1,r.stderr);assert.equal(r.stdout,'');
  await assert.rejects(stat(c),{code:'ENOENT'});
 }
}finally{await rm(dir,{recursive:true,force:true});}
