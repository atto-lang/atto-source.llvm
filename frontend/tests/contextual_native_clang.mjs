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
// Linux linker receipt; ordinary native execution checks remain portable.
const measured=process.platform==='linux';
const calls=measured?250000:100;
const wrap=measured?['malloc','calloc','realloc','free','aligned_alloc'].map(x=>'-Wl,--wrap='+x):[];
const cases=[
 'return Scale::(5,7).apply(7);',
 'return Scale::(offset=7,factor=5).apply(7);',
 'let n = 5; const x = Scale::(offset=7,factor=n); const y = x; set n <- 9; return y.apply(7);',
 'const x = Scale::(2,1); const y = Scale::(3,6); return x.apply(7)+y.apply(7);',
 // And/Or skip an operand whose checked addition would abort the guest.
 'let n = 9223372036854775807; const x = Scale::(5,7); return And(n < 0, n + 1 > 0) ? 0 : Or(n > 0, n + 1 > 0) ? x.apply(7) : 0;'
];
try {
 const host=join(dir,'host.c');
 await writeFile(host,await readFile(new URL('./contextual_native_observer.c',import.meta.url)));
 if(measured){
  const mutant=join(dir,'allocation-control.c'),binary=join(dir,'allocation-control');
  await writeFile(mutant,await readFile(new URL('./contextual_native_control.c',import.meta.url)));
  const names=['malloc','calloc','realloc','aligned_alloc','free'];
  for(const opt of ['-O0','-O2']){
   for(const [mode,name] of ['clean',...names].entries()){
    ok('clang',['-std=gnu11',opt,'-Wall','-Wextra','-Werror','-fno-builtin','-DMEASURE_ALLOC','-DCALLS=1','-DCONTROL='+mode,mutant,host,...wrap,'-o',binary]);
    const result=run(binary,[]);
    if(mode===0){
     assert.equal(result.status,0,result.stderr);
     assert.equal(result.stderr,'');
     assert.equal(result.stdout,'CONTEXTUAL_NATIVE_RECEIPT calls=1 checksum=42 alloc=0 free=0\n');
    }else{
     assert.equal(result.status,3,result.stderr);
     assert.equal(result.stderr,'CONTEXTUAL_ALLOC_DETECTED '+names.map((n,i)=>n+'='+Number(i+1===mode)).join(' ')+'\n');
     assert.equal(result.stdout,'');
    }
    console.log('CONTEXTUAL_ALLOC_HOOK_CONTROL_PASS',opt,name);
   }
  }
  console.log('CONTEXTUAL_ALLOC_CONTROL_REJECTED');
 }
 for(const [i,body] of cases.entries()){
  const input=join(dir,i+'.atto'),c=join(dir,i+'.c');
  await writeFile(input,program(body));
  ok(compiler,['--emit=contextual-native-c',input,'-o',c]);
  for(const opt of ['-O0','-O2']){
   const ir=c+opt+'.ll',bin=c+opt;
   ok('clang',['-std=gnu11',opt,'-S','-emit-llvm',c,'-o',ir]);
   const llvm=await readFile(ir,'utf8');
   assert.match(llvm,/define[^\n]*@atto_guest_main\(/);
   assert.doesNotMatch(llvm,/@(?:malloc|calloc|realloc|aligned_alloc|free|GC_[A-Za-z_]+|atto_alloc)\b/);
   assert.doesNotMatch(llvm,/\b(?:call|invoke)\s+[^\n]*%[\w.]+\(/);
   ok('clang',['-std=gnu11',opt,'-fsanitize=undefined','-fno-sanitize-recover=all','-DCALLS='+calls,...(measured?['-DMEASURE_ALLOC','-fno-builtin']:[]),c,host,...wrap,'-o',bin]);
   const result=ok(bin,[]);
   assert.equal(result.stdout,`CONTEXTUAL_NATIVE_RECEIPT calls=${calls} checksum=${calls*42} alloc=0 free=0\n`);
   assert.equal(result.stderr,'');
   console.log('CONTEXTUAL_NATIVE_PASS',i,opt,calls);
   if(measured)console.log(result.stdout.trim());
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
