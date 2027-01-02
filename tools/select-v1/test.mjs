// From the LLVM root: node tools/select-v1/test.mjs <source.js> <typed-v1>
import {spawnSync} from 'node:child_process';
import {mkdtempSync,readFileSync,writeFileSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {pathToFileURL} from 'node:url';
import assert from 'node:assert/strict';
const [js,dir]=process.argv.slice(2);
const tmp=mkdtempSync(join(tmpdir(),'atto-select-'));
const path=n=>join(tmp,n);
const cxx=process.env.CXX||'g++';
function run(cmd,args,ok=true){
  const r=spawnSync(cmd,args,{encoding:'utf8',timeout:cmd===cxx && args.includes('-c') ? 600000 : 120000,maxBuffer:8<<20});
  assert.ifError(r.error);
  assert.equal(r.signal,null);
  assert.equal(r.status,ok?0:1,cmd+' '+args.join(' ')+' '+r.stderr);
  return r;
}
function guest(file,{value,reject,error,stop=false}){
  const r=run(process.execPath,['tools/select-v1/emit.mjs',js,file],!reject);
  if (reject) {
    assert.equal(r.stdout,'');
    assert.ok(r.stderr.includes(reject),r.stderr);
    if (!reject.startsWith('E_NATIVE_')) assert.ok(r.stderr.includes('E_LIVE_SELECT_PROFILE'));
    return;
  }
  writeFileSync(path('guest.ll'),r.stdout);
  run(process.env.LLC||'llc',['-filetype=obj','-relocation-model=pic',path('guest.ll'),'-o',path('guest.o')]);
  run(cxx,[path('guest.o'),path('runtime.o'),path('scheduler.o'),'-pthread','-o',path('guest')]);
  const result=run(path('guest'),stop?['--stop-on-park']:[],!error);
  if (error) assert.equal(result.stderr.trim(),error);
  else assert.equal(result.stdout.trim(),String(value),file);
}
try {
  run(process.env.CC||'gcc',['-std=c11','-O1','-pthread','-Isrc/main/cpp','-c',
    'src/main/cpp/oreslang/runtime/NativeActorScheduler.c','-o',path('scheduler.o')]);
  run(cxx,['-std=c++20','-Wall','-Wextra','-Werror','-O1','-Isrc/main/cpp','-c',
    'tools/select-v1/runtime.cpp','-o',path('runtime.o')]);
  const cases=JSON.parse(readFileSync(join(dir,'cases.json'),'utf8'));
  assert.equal(new Set(cases.map(c=>c.name)).size,27);
  assert.equal(cases.length,27);
  assert.equal(cases.filter(c=>c.reject).length,16);
  for (const c of cases) {
    assert.match(c.name,/^[a-z0-9-]+$/);
    guest(join(dir,c.name+'.atto'),c);
    console.log('PASS',c.name);
  }
  guest(join(js,'tests/fixtures/select-source-v2/live-replace.atto'),{value:42});
  const prefix='pub susp fnc main(): int { val Channel<int> a = Channel.new<int>(1); val SelectPlan<int> p = SelectPlan.new<int>(); ';
  const wait='const Future<Selection<int>> f = select live from p; ';
  const {rendezvousCases}=await import(pathToFileURL(resolve(js,'tests/fixtures/select-source-v2/rendezvous-cases.mjs')));
  assert.equal(rendezvousCases.length,18);
  for (const c of rendezvousCases) {
    writeFileSync(path('rendezvous.atto'),c.source);
    guest(path('rendezvous.atto'),c);
  }
  for (const [body,expected] of [
    ['p.put(1,a); p.put_after(2,60000); '+wait+'await f; return 99;', {stop:true,error:'E_SELECT_STOPPED'}],
    ['writech a,40; p.put_after(1,30); await select from p; p.put_after(1,30); '+
     'const Selection<int> t = await select from p; p.clear(); p.put(2,a); '+
     'const Selection<int> r = await select from p; return r.value + r.key;', {value:42}],
    ['p.put_after(1,30); await select from p; return 9223372036854775807 + 1;', {error:'E_I64_OVERFLOW'}],
    ['p.put_after(1,10); const Future<Selection<int>> sibling = select from p; '+
     'p.remove(1); p.put_after(41,50); const Selection<int> r = await select from p; '+
     'const Selection<int> s = await sibling; return r.key + s.key;', {value:42}],
    ['writech a,1; writech a,2; '+wait+'await f; return 0;', {error:'E_LIVE_WRITE_WOULD_BLOCK'}],
    ['p.put_after(1,0); await select from p; return 9223372036854775807 + 1;', {error:'E_I64_OVERFLOW'}],
    ['val SelectPlan<int> q = SelectPlan.new<int>(); val Channel<int> b = Channel.new<int>(1); '+
     'p.add_any(7,a >> val x,b >> val y -> 40); q.add_any(7,a >> val x,b >> val y -> 2); '+
     'writech a,1; const Future<Selection<int>> f = select from p; p.put(7,b); '+
     'writech b,1; const Selection<int> s = await select from q; const Selection<int> r = await f; return r.value + s.value;', {value:42}],
    [wait+'f.cancel(); await f; return 0;', {error:'E_SELECT_CANCELLED'}],
    [wait+'await f; return 0;', {error:'E_LIVE_SELECT_NO_PRODUCER'}],
    ['p.put_write(1,a,7); const Selection<int> r = await select from p; return r.value;', {error:'E_SELECTION_NO_VALUE'}],
    ['p.put_after(1,0); await select from p; const Selection<int> r = await select from p; return r.key;', {value:1}],
    ['p.put_after(42,10); const Future<Selection<int>> f = select from p; p.clear(); '+
     'const Selection<int> r = await f; return r.key;', {value:42}],
    ['p.put_after(1,60000); '+wait+'p.put_after(42,5); const Selection<int> r = await f; return r.key;', {value:42}],
    ['p.put_after(1,60000); '+wait+'p.disable(1); await f; return 0;', {error:'E_LIVE_SELECT_NO_PRODUCER'}],
    ['p.put_after(1,60000); '+wait+'f.cancel(); await f; return 0;', {error:'E_SELECT_CANCELLED'}],
    ['val Channel<int> b = Channel.new<int>(2); writech b,10; writech b,30; writech a,2; '+
     'const int sum = await select<int> { when<all>(a >> val x,b >> val y) -> x + y; }; '+
     'p.put(7,b); const Selection<int> r = await select from p; return sum + r.value;', {value:42}],
    ['val Channel<int> b = Channel.new<int>(256); writech b,40; writech b,2; '+
     'p.put(1,b); const Selection<int> x = await select from p; const Selection<int> y = await select from p; '+
     'return x.value + y.value;', {value:42}],
    ['val Channel<int> b = Channel.new<int>(2); writech b,1; writech b,2; p.put_write(1,b,0); '+
     'p.put_after(42,0); const Selection<int> r = await select from p; return r.key;', {value:42}],
    ['writech a,42; const int v = await select<int> { case a >> val n -> { if false then return 9223372036854775807 + 1; fi return n; }; }; return v;', {value:42}]
  ]) {
    writeFileSync(path('test.atto'),prefix+body+' }');
    guest(path('test.atto'),expected);
  }
  const {wideCases}=await import(pathToFileURL(resolve(js,'tests/fixtures/select-source-v2/wide-cases.mjs')));
  assert.equal(wideCases.length,16);
  for (const c of wideCases) {
    writeFileSync(path('wide.atto'),c.source);
    guest(path('wide.atto'),c);
    console.log('PASS',c.name);
  }
  console.log('NATIVE_SELECT_GUEST_PASS');
} finally { rmSync(tmp,{recursive:true,force:true}); }
