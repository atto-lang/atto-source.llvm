// Run the regular native compiler on real checked source programs.
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync, readFileSync, rmSync, writeFileSync, existsSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {fileURLToPath} from 'node:url';

const root = fileURLToPath(new URL('../../', import.meta.url));
const compiler = join(root, 'target/debug/atto-llvm');
const fixture = name => readFileSync(new URL(name, import.meta.url), 'utf8');
const source = fixture('native.atto');
const write = 'self.handle_state(critical-write |s| -> { s.total = data.seed - data.step; });';
const read = 'stdio.print(self.handle_state(critical-read |s| -> s.total + mail.value));';

function run(cmd, args, {fault = false, reject = null} = {}) {
  const r = spawnSync(cmd, args, {cwd:root, encoding:'utf8', timeout:cmd==='cargo' ? 1200000 : 60000});
  if (r.error) throw r.error;
  if (fault) {
    assert.ok(['SIGTRAP','SIGILL'].includes(r.signal), String(r.signal) + r.stderr);
  } else {
    assert.equal(r.status, reject ? 1 : 0, cmd + ' ' + r.stderr);
    if (reject) assert.ok(r.stderr.includes(reject), reject + ' ' + r.stderr);
  }
  return r.stdout;
}

function guest(program, {supervised = false, fault = false, reject = null} = {}) {
  const work = mkdtempSync(join(tmpdir(),'atto-llvm-init-'));
  try {
    const input = join(work,'guest.atto');
    const ir = join(work,'guest.ll');
    const exe = join(work,'guest');
    writeFileSync(input, program);
    run(compiler,[input,'-o',ir,'--emit-llvm'],{reject});
    if (reject) {
      assert.ok(!existsSync(ir), 'published rejected program');
      return;
    }
    if (!supervised && process.platform === 'linux' && process.arch === 'x64') {
      run(compiler,[input,'-o',exe]);
    } else {
      const flags = supervised ? ['-DATTO_ACTOR_RESTART_LIMIT=16'] : [];
      run('clang',['-O2','-pthread',...flags,ir,'runtime/actor_runtime.c','-o',exe]);
    }
    return run(exe,[],{fault});
  } finally {
    rmSync(work,{recursive:true,force:true});
  }
}

process.env.CARGO_PROFILE_DEV_DEBUG='0';
run('cargo',['build','--locked','--bin','atto-llvm']);
assert.equal(guest(source),'24442');
const computed = source.replace('val a =','const ActorRef a =')
  .replace('data.seed - data.step','(data.seed - data.step) * 2 + 1');
assert.equal(guest(computed),'24485');
const two = source.replace('a.send(0);',
  'val b = spawn Worker() with { init { seed = 58; step = step; } }; a.send(0); b.send(0);');
assert.ok(['2444249','2444942'].includes(guest(two)));

const mutable = source.replace(read,
  'self.handle_state(critical-write |s| -> { s.total = s.total + mail.value; }); ' +
  'stdio.print(self.handle_state(critical-read |s| -> s.total));');
const pair = 'a.send(9223372036854775807); a.send(2); ';
const replay = count => mutable.replace('a.send(0);','a.send(4); '+pair.repeat(count));
const expected = '24446' + Array.from({length:16},(_,i)=>48+2*i).join('');
assert.equal(guest(replay(16), {supervised:true}), expected);
guest(replay(1),{fault:true});
guest(replay(17),{supervised:true,fault:true});
guest(source.replace('data.seed - data.step','data.seed + 9223372036854775807'),
  {supervised:true,fault:true});

// The scheduler may interleave actors. Each actor must keep its own order.
const trace = guest(fixture('signed-siblings.atto'),{supervised:true}).trim().split('\n').map(Number);
assert.equal(trace.length,4);
assert.deepEqual(trace.filter(n=>n>0),[44,46]);
assert.deepEqual(trace.filter(n=>n<=0),[-42,-40]);

const indices = Array.from({length:256},(_,i)=>i);
const wide = source.replace('int seed; int step;',indices.map(i=>'int x'+i+';').join(' '))
  .replace('data.seed - data.step','data.x255 - data.x0')
  .replace('step = mark(step); seed = mark(calculate(42));',
    indices.reverse().map(i=>'x'+i+' = '+i+';').join(' '));
assert.equal(guest(wide),'255');
const bad = [
  ['state { let int total; }','let int total;','E_ACTOR_FIELD'],
  ['state { let int total; }','val int total;','E_ACTOR_FIELD'],
  ['step = mark(step);','','E_INIT_MISSING'],
  ['step = mark(step);','extra = 1;','E_INIT_UNKNOWN'],
  ['step = mark(step);','seed = 1;','E_SPAWN_OPTION_DUPLICATE'],
  ['int step;','int seed;','E_INIT_DUPLICATE'],
  ['int step;','bool step;','E_INIT_TYPE'],
  ['step = mark(step);','step = true;','E_INIT_TYPE'],
  ['const data','let data','E_INIT_TAKE'],
  ['take_init()','take_init(1)','E_INIT_TAKE'],
  ['data.step','data.bad','E_INIT_UNKNOWN'],
  [read,'const again = self.take_init(); '+read,'E_INIT_TAKE'],
  [write,'self.total = data.seed - data.step;','E_SEALED'],
  [read,'stdio.print(self.total + mail.value);','E_SEALED'],
  [read,'self.total = mail.value;','E_SEALED'],
  [write,write.replace('write','read'),'E_READONLY'],
  [read,read.replace('s.total + mail.value','{ s.total = mail.value; }'),'E_READONLY'],
  [read,read.replace('s.total + mail.value','s'),'E_ESCAPE'],
  [read,read.replace('s.total + mail.value','mark(s.total)'),'E_UNSUPPORTED_CRITICAL'],
  [read,read.replace('s.total + mail.value','self.total'),'E_SEALED'],
  [' with { init { step = mark(step); seed = mark(calculate(42)); } }','','E_INIT_MISSING'],
];
for (const [from,to,reject] of bad) {
  assert.ok(source.includes(from),from);
  guest(source.replaceAll(from,to),{reject});
}
console.log('Native startup, recovery, 256 slots and',bad.length,'rejections passed');
