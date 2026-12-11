// Current-main forward-port of the lexical const slice of LLVM #587.
// Canonical 19-case scalar corpus remains byte-identical and separate.
import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,readFileSync,readdirSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {spawnSync} from 'node:child_process';
const compiler=resolve(process.env.ORESLANG_LLVMC ?? 'build/oreslang-llvmc');
const clang=process.env.CLANG ?? 'clang';
const positives=[
 ['branch-literal','if true then const x=7; return x*6; fi return 0;','42'],
 ['branch-arithmetic','if true then const x=40+2; return x; fi return 0;','42'],
 ['untaken-branch','if false then const x=7; return x; fi return 42;','42'],
 ['branch-i64-min','if true then const x=-9223372036854775808; return x; fi return 0;','-9223372036854775808'],
 ['branch-i64-max','if true then const x=9223372036854775806; return x; fi return 0;','9223372036854775806'],
];
const negatives=[
 ['branch-immutable','if true then const x=7; x=8; return x; fi return 0;','E_IMMUTABLE_REBIND'],
];
const root=mkdtempSync(join(tmpdir(),'atto-branch-const-'));
function run(cmd,args,cwd){
 const res=spawnSync(cmd,args,{cwd,encoding:'utf8',timeout:60000,maxBuffer:8*1024*1024});
 if(res.error||res.signal)throw Error(cmd+': '+(res.error?.message??res.signal));
 return res;
}
function fixture(name,body){
 const dir=mkdtempSync(join(root,name+'-')),src=join(dir,'main.atto');
 const bytes='pub fnc main(): int { '+body+' }\n';
 writeFileSync(src,bytes,{flag:'wx'});
 return {dir,src,bytes};
}
try{
 const observer=join(root,'observer.c');
 writeFileSync(observer,'#include <stdint.h>\n#include <inttypes.h>\n#include <stdio.h>\nextern int64_t __oreslang_guest_main(void);\nint main(void){printf("%" PRId64 "\\n", __oreslang_guest_main());return 0;}\n');
 let executions=0;
 for(const [name,body,value] of positives){
  const {dir,src,bytes}=fixture(name,body);
  const out=run(compiler,['--target=host',src],dir);
  assert.equal(out.status,0,name+': '+out.stderr);
  assert.match(out.stdout,/define i64 @__oreslang_guest_main\(\)/);
  assert.equal(out.stderr,'',name);
  assert.deepEqual(readdirSync(dir),['main.atto']);
  assert.equal(readFileSync(src,'utf8'),bytes);
  const wrapper=/^define\s+i32\s+@main\(\)([^\n{]*)\{/gm;
  assert.equal([...out.stdout.matchAll(wrapper)].length,1,name);
  const ll=join(dir,'guest.ll');
  writeFileSync(ll,out.stdout.replace(wrapper,'define i32 @__atto_host_main_unused()$1{'));
  for(const opt of ['0','2']){
   const obj=join(dir,'guest-O'+opt+'.o'),bin=join(dir,'guest-O'+opt);
   const built=run(clang,['-O'+opt,'-c','-x','ir',ll,'-o',obj],dir);
   assert.equal(built.status,0,built.stderr);
   const linked=run(clang,['-O'+opt,observer,obj,'-o',bin],dir);
   assert.equal(linked.status,0,linked.stderr);
   const guest=run(bin,[],dir);
   assert.equal(guest.status,0,name);
   assert.equal(guest.stdout,value+'\n',name+' O'+opt);
   assert.equal(guest.stderr,'',name);
   executions++;
  }
 }
 for(const [name,body,diagnostic] of negatives){
  const {dir,src,bytes}=fixture(name,body);
  const out=run(compiler,['--target=host',src],dir);
  assert.equal(out.status,1,name+': '+out.stderr);
  assert.equal(out.stdout,'',name);
  assert.ok(out.stderr.includes(diagnostic),name+': '+out.stderr);
  assert.deepEqual(readdirSync(dir),['main.atto']);
  assert.equal(readFileSync(src,'utf8'),bytes);
 }
 assert.equal(executions,10);
 console.log('LLVM_BRANCH_CONST_NATIVE_PASS positives=10 negatives=1');
}finally{rmSync(root,{recursive:true,force:true});}
