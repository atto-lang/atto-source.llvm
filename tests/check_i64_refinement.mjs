// Standalone LLVM IR reference and mutation controls; not Atto guest execution.
import assert from 'node:assert/strict';
import {mkdtempSync,readFileSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,dirname} from 'node:path';
import {fileURLToPath} from 'node:url';
import {spawnSync} from 'node:child_process';
const root=dirname(fileURLToPath(import.meta.url));
const source=readFileSync(join(root,'checked_i64_refinement.ll'),'utf8');
const oracle=join(root,'checked_i64_refinement_oracle.cpp');
const tmp=mkdtempSync(join(tmpdir(),'atto-i64-reference-'));
const mutants=[
 ['ignore-overflow','br i1 %overflow, label %bad, label %write','br label %write'],
 ['remainder-min-rejected','br i1 %ro, label %remzero, label %remsafe','br i1 %ro, label %bad, label %remsafe'],
 ['zero-misclassified','zero:\n  ret i32 2','zero:\n  ret i32 1'],
 ['error-output-clobber','bad:\n  ret i32 1','bad:\n  store i64 0, ptr %out\n  ret i32 1'],
 ['wrong-operation','%ap = call { i64, i1 } @llvm.sadd.with.overflow.i64','%ap = call { i64, i1 } @llvm.ssub.with.overflow.i64'],
];
function run(cmd,args){const r=spawnSync(cmd,args,{encoding:'utf8',timeout:30000,maxBuffer:1024*1024});if(r.error)throw r.error;assert.equal(r.signal,null,`${cmd} signaled ${r.signal}`);return r;}
function execute(name,ir,opt){
 const file=join(tmp,`${name}.ll`),bin=join(tmp,`${name}-O${opt}`);
 writeFileSync(file,ir);
 const c=run(process.env.CLANGXX||'clang++',['-Wno-override-module',`-O${opt}`,file,oracle,'-o',bin]);
 assert.equal(c.status,0,`compilation failed: ${c.stderr}`);
 return run(bin,[]);
}
try{
 for(const opt of [0,2,3]){
  const r=execute('baseline',source,opt);assert.equal(r.status,0,r.stderr);
  assert.match(r.stdout,/^ORACLE_PASS comparisons=30582 value=\d+ overflow=\d+ zero=\d+ invalid=1\n$/);
  console.log(`O${opt}: ${r.stdout.trim()}`);
 }
 for(const [name,old,replacement] of mutants){
  assert.equal(source.split(old).length,2,`${name}: mutation anchor not unique`);
  const r=execute(name,source.replace(old,replacement),2);
  assert.equal(r.status,1,`${name}: expected semantic oracle failure, got ${r.status}`);
  assert.match(r.stderr,/^ORACLE_MISMATCH /,`${name}: missing oracle diagnostic`);
  console.log(`${name}: rejected`);
 }
 console.log(`MUTATION_CONTROLS_PASS ${mutants.length}/${mutants.length}`);
}finally{rmSync(tmp,{recursive:true,force:true});}
