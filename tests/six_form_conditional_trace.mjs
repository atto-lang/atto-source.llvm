#!/usr/bin/env node
// Native guest refinement of conformance #921 and Java #2714.
// A mutable guest object records decimal event digits: predicate=1, true=2, false=3.
// No host substitution, no skipped unsupported forms, no inferred cleanup proof.
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,writeFileSync,readFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {createHash} from 'node:crypto';
const [compilerArg,clangArg]=process.argv.slice(2);
assert.ok(compilerArg && clangArg,'usage: node tests/six_form_conditional_trace.mjs /path/to/compiler /path/to/clang');
const compiler=resolve(compilerArg),clang=resolve(clangArg);
const digest=b=>createHash('sha256').update(b).digest('hex');
const dir=mkdtempSync(join(tmpdir(),'atto-conditional-native-'));
const helpers=`
define class TraceState as
  pub let int first = 0;
  pub let int second = 0;
end
fnc predicate(borrow mut TraceState p, bool value): bool {
  p.first = p.first * 10 + 1;
  return value;
}
fnc selected(borrow mut TraceState p, int value, int digit): int {
  p.first = p.first * 10 + digit;
  return value;
}
`;
const forms=[
 ['value-if',true,(p,a,b)=>'val int v = if '+p+' then '+a+' else '+b+' fi; return v + 100;'],
 ['ternary',true,(p,a,b)=>'val int v = '+p+' ? '+a+' : '+b+'; return v + 100;'],
 ['braced-ternary',true,(p,a,b)=>'val int v = '+p+' ? { return '+a+'; } : { return '+b+'; }; return v + 100;'],
 ['prefix-do-if',false,(p,a,b)=>'do if '+p+' then return '+a+'; else return '+b+'; fi'],
 ['suffix-if-do',false,(p,a,b)=>'if '+p+' do return '+a+'; else return '+b+'; fi'],
 ['braced-if',false,(p,a,b)=>'if '+p+' { return '+a+'; } else { return '+b+'; }'],
];
function run(command,args) {
  const r=spawnSync(command,args,{encoding:'utf8',timeout:120000,maxBuffer:16*1024*1024,shell:false});
  assert.ifError(r.error); assert.equal(r.signal,null,'process signal '+r.signal);
  assert.ok(Number.isInteger(r.status),'missing exit status');
  return r;
}
const results=[];
function attempt(id,source,fn){
  const src=join(dir,id+'.atto');
  writeFileSync(src,source);
  const source_sha256=digest(source);
  try{results.push({id,source_sha256,...fn(src),status:'pass'});}
  catch(e){results.push({id,source_sha256,status:'failed',detail:String(e.message).slice(0,1500)});}
}
try {
  for(const [id,expr,form] of forms) for(const p of [true,false]){
    const original=form('predicate(rt mut borrow p, '+p+')',
      'selected(rt mut borrow p, 7, 2)','selected(rt mut borrow p, 9, 3)');
    // Keep the original mutating value forms as negative witnesses.
    // In positive expressions the effects surround the pure choice.
    const body=expr ? 'val bool gate = predicate(rt mut borrow p, '+p+'); '
      +form('gate','7','9').replace('return v + 100;',
        'val int digit = if gate then 2 else 3 fi; return selected(rt mut borrow p, v, digit) + 100;') : original;
    const value=(p?7:9)+(expr?100:0), trace=p?12:13;
    // Encode the exact observation into the real process exit. Any wrong result
    // or trace returns 1/2, which cannot alias the success exit 42.
    const source=helpers+'fnc choose(borrow mut TraceState p): int { '+body+' }\n'
      +'pub fnc main(): int { let mut TraceState p = new TraceState(); '
      +'val int result = choose(rt mut borrow p); '
      +'if result == '+value+' { if p.first == '+trace+' { return 42; } return 2; } return 1; }';
    attempt(id+'-'+p,source,src=>{
      if(expr){
        const bad=src+'.bad.atto';
        writeFileSync(bad,source.replace(body,original));
        const denied=run(compiler,['--tree-shake',bad]);
        assert.equal(denied.status,1);
        assert.match(denied.stderr,/E_IF_EFFECT/);
        assert.equal(denied.stdout.trim(),'');
      }
      const ir=run(compiler,['--tree-shake',src]);
      assert.equal(ir.status,0,ir.stderr);assert.ok(ir.stdout.trim(),'missing IR');
      const ll=src+'.ll',exe=src+'.bin';writeFileSync(ll,ir.stdout);
      const built=run(clang,['-O1','-x','ir',ll,'-o',exe]);assert.equal(built.status,0,built.stderr);
      const artifact_sha256=digest(readFileSync(exe));
      const guest=run(exe,[]);assert.equal(guest.status,42,'native trace/result mismatch: '+guest.stderr);
      assert.equal(digest(readFileSync(exe)),artifact_sha256);
      assert.equal(digest(readFileSync(src)),digest(source));
      return {phase:'native-guest',guest_exit:42,expected_trace:trace,expected_value:value,artifact_sha256};
    });
  }
  for(const [id,,form] of forms){
    const body=form('true','7','false');
    const source='pub fnc main(): int { '+body+' }';
    attempt(id+'-dead-arm-type',source,src=>{
      const rejected=run(compiler,[src]);assert.equal(rejected.status,1);
      assert.equal(rejected.stdout.trim(),'','rejected program emitted IR');
      // Require a type-related diagnostic, not merely a missing syntax feature.
      assert.match(rejected.stderr,/type mismatch|incompatible|expected int|requires int|expected i64|expected.*bool|cannot.*bool|return.*type|branch.*type|arm.*type/i);
      return {phase:'admission-reject',compile_exit:1,diagnostic:rejected.stderr.trim().slice(0,500)};
    });
  }
  for(const row of results)console.log('NATIVE_CONDITIONAL_TRACE '+JSON.stringify(row));
  const passed=results.filter(x=>x.status==='pass').length;
  console.log(JSON.stringify({kind:'NATIVE_CONDITIONAL_TRACE_SUMMARY',cases:results.length,passed,failed:results.length-passed}));
  assert.equal(results.length,18);
  assert.equal(passed,18,'unsupported or failed cases must not be reported as parity');
}finally{rmSync(dir,{recursive:true,force:true});}
