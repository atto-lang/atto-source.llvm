// Exact-source native policy observations; not instrumentation or import parity.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync,statSync} from 'node:fs';
import {resolve,join} from 'node:path';
import {fileURLToPath} from 'node:url';
import {tmpdir} from 'node:os';
import {spawnSync} from 'node:child_process';
import {createHash} from 'node:crypto';
const root=fileURLToPath(new URL('..',import.meta.url));
const hash=b=>createHash('sha256').update(b).digest('hex');
const run=(file,args,env=process.env)=>spawnSync(file,args,{cwd:root,env,encoding:'utf8',timeout:60000,maxBuffer:2**20});
function checked(file,args){
 const p=run(file,args);assert.ifError(p.error);assert.equal(p.signal,null);assert.equal(p.status,0,p.stderr);return p.stdout.trim();
}
const head=checked('git',['rev-parse','HEAD']);
assert.equal(head,process.env.EXPECTED_HEAD,'wrong source head');
const tree=checked('git',['rev-parse','HEAD^{tree}']);
assert.equal(checked('git',['status','--porcelain','--untracked-files=all']),'','dirty source worktree before guest tests');
const policy='core/perf_policy.atto';
const source=readFileSync(join(root,policy),'utf8');
const blob=checked('git',['rev-parse','HEAD:'+policy]);
assert.equal(checked('git',['hash-object',policy]),blob);
const declared=source.replace(/^[\s\S]*?define module core as\s*/,'').replace(/\s*end\s*$/,'');
assert.notEqual(declared,source);
const funcs=new Map([...declared.matchAll(/^[ \t]*pub fnc ([a-z_]+)\([^\n]*\{\n[\s\S]*?^[ \t]*\}/gm)].map(m=>[m[1],m[0]]));
assert.equal(funcs.size,5);
const MAX='9223372036854775807', MIN='(-9223372036854775807 - 1)';
// Numeric boundary corpus: atto-profiler.rs conformance/perf_policy_vectors.tsv
// Canonical corpus blob e9d2de3d6cd75bd3ead08c4b3e29c99b0bcc34b7; independently owned backend driver.
const cases={
 perf_should_sample:[
  ["0, 1",true],
  ["0, 65536",true],
  ["1, 65536",false],
  ["42, 7",true],
  ["43, 7",false],
  ["9223372036854775807, 1",true],
  ["9223372036854775807, 2",false],
  ["9223372036854775806, 2",true],
  ["9223372036854775807, 65536",false],
  ["9223372036854710272, 65536",true],
  ["(-9223372036854775807 - 1), 1",false],
  ["-1, 7",false],
  ["0, 0",false],
  ["42, -1",false],
  ["65536, 65537",false],
  ["1, 9223372036854775807",false],
  ["65535, 65536",false],
  ["65536, 65536",true],
  ["65537, 65536",false],
  ["9223372036854775807, 3",false]
 ],
 perf_valid_probe:[
  ["0",false],
  ["1",true],
  ["29",true],
  ["2147483647",true],
  ["2147483648",false],
  ["-1",false],
  ["9223372036854775807",false],
  ["(-9223372036854775807 - 1)",false]
 ],
 perf_duration_ns:[
  ["0, 42","0"],
  ["1, 1","0"],
  ["40, 42","2"],
  ["42, 40","0"],
  ["1, 9223372036854775807","9223372036854775806"],
  ["(-9223372036854775807 - 1), 9223372036854775807","0"],
  ["9223372036854775806, 9223372036854775807","1"],
  ["9223372036854775807, 9223372036854775807","0"]
 ],
 perf_can_record:[
  ["false, 0, 1",false],
  ["true, -1, 1",false],
  ["true, 0, 1",true],
  ["true, 1, 1",false],
  ["true, 65535, 65536",true],
  ["true, 65536, 65536",false],
  ["true, 0, 0",false],
  ["true, 0, 65537",false],
  ["true, 9223372036854775807, 65536",false],
  ["true, 0, (-9223372036854775807 - 1)",false]
 ],
 perf_next_dropped:[
  ["-1","0"],
  ["0","1"],
  ["2147483646","2147483647"],
  ["2147483647","2147483647"],
  ["9223372036854775807","2147483647"],
  ["(-9223372036854775807 - 1)","0"],
  ["2147483648","2147483647"]
 ]
};
assert.equal(Object.values(cases).flat().length,53);
 // Fail closed on duplicated, omitted or modified rows, even if the total stays 53.
 const operation={perf_should_sample:'sample',perf_valid_probe:'probe',perf_duration_ns:'duration',perf_can_record:'admit',perf_next_dropped:'drop'};
 const canonicalRows=Object.entries(cases).flatMap(([name,rows])=>rows.map(([args,want])=>
   operation[name]+'|'+args.replaceAll('(-9223372036854775807 - 1)','-9223372036854775808').replaceAll(' ','')+'|'+String(want)));
 assert.equal(new Set(canonicalRows).size,53,'duplicate canonical policy vector');
 assert.equal(hash(canonicalRows.sort().join('\n')+'\n'),
   'ffdd3332e72c6b66d9acf15f1889c1366703c417c457b1630734645247f9b2b8',
   'canonical profiler policy inventory drift');
const compiler=process.env.ORESLANG_LLVMC, auditor=process.env.ORES_NO_GC_IR_AUDIT;
assert.ok(compiler&&auditor,'real built compiler and IR auditor required');
const compilerSha=hash(readFileSync(compiler)),auditorSha=hash(readFileSync(auditor));
const work=mkdtempSync(join(tmpdir(),'atto-perf-native-'));
const results=[];
function program(name,rows,body){
 const lines=rows.map(([args,want],i)=>{
  const call=name+'('+args+')';
  const bad=typeof want==='boolean'?(want?'!'+call:call):call+' != '+want;
  return '  if '+bad+' then return '+(i+1)+'; fi';
 });
 return body+'\npub fnc main(): int {\n'+lines.join('\n')+'\n  return 0;\n}\n';
}
try{
 for(const [name,rows] of Object.entries(cases)){
  const body=funcs.get(name);assert.ok(body);
  const guest=program(name,rows,body),input=join(work,name+'.atto');
  writeFileSync(input,guest,{flag:'wx'});
  for(const opt of ['0','2']){
   const output=join(work,name+'-O'+opt);
   const result={name,opt,vectors:rows.length,source_sha256:hash(guest),status:'failed'};
   try{
    const compile=run('bash',[join(root,'scripts/compile-aot.sh'),input,output],
      {...process.env,ORESLANG_LLVM_AOT_OPT_LEVEL:opt,ORESLANG_LLVM_AOT_PROFILE:'sealed-scalar-v1',ORESLANG_AOT_LTO:'off',ORESLANG_AOT_OBJECT_PIPELINE:'direct'});
    assert.ifError(compile.error);assert.equal(compile.signal,null);assert.equal(compile.status,0,compile.stderr);
    assert.ok(statSync(output).isFile());const bytes=readFileSync(output);
    assert.equal(bytes.subarray(0,4).toString('hex'),'7f454c46');
    result.artifact_sha256=hash(bytes);
    const p=run(output,[]);assert.ifError(p.error);assert.equal(p.signal,null);
    assert.equal(p.status,0,'guest returned failing vector '+p.status);
    assert.equal(hash(readFileSync(output)),result.artifact_sha256);
    assert.equal(hash(readFileSync(input)),result.source_sha256);
    result.status='executed';
   }catch(e){result.detail=String(e.message).slice(0,1600);}
   results.push(result);console.log(JSON.stringify(result));
  }
 }
}finally{rmSync(work,{recursive:true,force:true});}
assert.equal(checked('git',['rev-parse','HEAD']),head,'source HEAD changed during tests');
assert.equal(checked('git',['status','--porcelain','--untracked-files=all']),'','dirty source worktree after guest tests');
assert.equal(hash(readFileSync(compiler)),compilerSha,'compiler changed during tests');
assert.equal(hash(readFileSync(auditor)),auditorSha,'IR auditor changed during tests');
console.log(JSON.stringify({kind:'native_scalar_policy_observations',head,tree,policy_blob:blob,compiler_sha256:compilerSha,auditor_sha256:auditorSha,results}));
assert.equal(results.filter(r=>r.status==='executed').length,10,'all five policy groups must execute at both optimizations');
