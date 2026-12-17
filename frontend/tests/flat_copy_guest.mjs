import assert from 'node:assert/strict';
import {mkdtempSync,writeFileSync,readFileSync,existsSync,rmSync} from 'node:fs';
import {join,resolve} from 'node:path';
import {tmpdir} from 'node:os';
import {spawnSync} from 'node:child_process';
import {validRejection} from './copy_guest_receipt.mjs';
const compiler=resolve(process.env.ATTOC??'target/debug/attoc');
const flat='define class Box as\n pub let int n = 20;\nend\n';
const deep=flat.replace('Box as','Box implements DeepCopyable<Box> as');
const main=s=>'pub fnc main(): int { '+s+' }';
const cases=[
 ['scalar-modes',main('let int a = 20; let int b = copy! a; let int c = copy!! a; a = 2; return a+b+c;'),42],
 ['nested-negation',main('let bool a = false; let bool b = copy! !a; let bool c = copy!! !a; return (b && c) ? 42 : 0;'),42],
 ['precedence',main('return copy! 20 + copy!! 22;'),42],
 ['flat-shallow',flat+main('let Box a = new Box(); let Box b = copy! a; a.n = 11; b.n = 31; return a.n+b.n;'),42],
 ['flat-deep-no-consent',flat+main('let Box a = new Box(); let Box b = copy!! a; return b.n;'),'E_COPY_OPT_IN_REQUIRED'],
 ['flat-deep-consent',deep+main('let Box a = new Box(); a.n = 41; let Box b = copy!! a; b.n = 1; return a.n+b.n;'),42],
 ['flat-deep-third',deep+main('let Box a = new Box(); let Box b = copy!! a; let Box c = copy!! b; a.n = 10; b.n = 12; return a.n+b.n+c.n;'),42],
 ['wrong-self-consent','define class Other as end\n'+deep.replace('DeepCopyable<Box>','DeepCopyable<Other>')+main('return 42;'),'E_COPY_OPT_IN_REQUIRED'],
 ['lookalike-consent',deep.replace('DeepCopyable','Impostor')+main('return 42;'),'E_UNSUPPORTED'],
 ['shadowed-core','define class DeepCopyable as end\n'+deep+main('return 42;'),'E_RESERVED'],
 ['deep-consent-unproved-layout','define class Box implements DeepCopyable<Box> as pub let string s = "x"; end\n'+main('let Box a = new Box(); let Box b = copy!! a; return 42;'),'E_COPY_UNPROVEN'],
 ['flat-third',flat+main('let Box a = new Box(); let Box b = copy! a; let Box c = copy! b; a.n = 10; b.n = 12; return a.n+b.n+c.n;'),42],
 ['moved-source',flat+main('let Box a = new Box(); let Box b = a; let Box c = copy! a; return b.n+c.n;'),'E_MOVED'],
 ['temporary-class-call',flat+'\nfnc read(Box x): int { return x.n; }\n'+main('let Box a = new Box(); return read(copy! a);'),'E_COPY_UNPROVEN'],
 ['actor-ref-denial','define actor A receives int as\n receive(ActorMail<int> mail): void { return; }\nend\n'+main('let a = spawn A(); let b = copy! a; return 42;'),'E_COPY_UNPROVEN'],
 ['fixed-slot',flat.replace('pub let','pub val')+main('let Box a = new Box(); let Box b = copy! a; b.n = 5; return 42;'),'E_IMMUTABLE'],
 ['immutable-root',flat+main('let Box a = new Box(); val Box b = copy! a; b.n = 5; return 42;'),'E_IMMUTABLE'],
 ['private-slot',flat.replace('pub let','let')+main('let Box a = new Box(); let Box b = copy! a; b.n = 5; return 42;'),'E_PRIVATE'],
 ['bad-bang',main('return copy!!! 42;'),'E_TYPE'],
 ['current-value',flat+main('let Box a = new Box(); a.n = 41; let Box b = copy! a; a.n = 1; return a.n+b.n;'),42],
 ['string-field', 'define class Box as pub let string s = "x"; end\n'+main('let Box a = new Box(); let Box b = copy! a; return 42;'), 'E_COPY_UNPROVEN'],
 ['rebound-root',flat+main('let Box a = new Box(); let Box b = copy! a; b = new Box(); b.n = 5; return 42;'),'E_OWNERSHIP'],
 ['rhs-moves-root',flat+'\nfnc take_value(Box x): int { return x.n; }\n'+main('let Box a = new Box(); let Box b = copy! a; b.n = take_value(b); return 42;'),'E_OWNERSHIP'],
 ['branch-authority-denial',flat+main('let Box a = new Box(); if true { a.n = 2; } return 42;'),'E_OWNERSHIP'],
 ['two-field-snapshot','define class Pair as pub let int x = 10; pub let int y = 11; end\n'+main('let Pair a = new Pair(); a.x = 20; let Pair b = copy! a; a.x = 1; b.y = 10; return a.x+a.y+b.x+b.y;'),42],
 ['two-field-third-copy','define class Pair as pub let int x = 4; pub let int y = 5; end\n'+main('let Pair a = new Pair(); let Pair b = copy! a; b.x = 10; let Pair c = copy! b; a.y = 1; b.y = 12; c.x = 10; return a.x+a.y+b.x+b.y+c.x+c.y;'),42],
 ['mixed-scalar-snapshot','define class Flags as pub let int n = 20; pub let bool flag = true; end\n'+main('let Flags a = new Flags(); let Flags b = copy! a; a.flag = false; b.n = 22; return (!a.flag && b.flag) ? a.n+b.n : 0;'),42],
 ['bool-isolation','define class Flags as pub let bool b = true; end\n'+main('let Flags a = new Flags(); let Flags b = copy! a; b.b = false; return (a.b && !b.b) ? 42 : 0;'),42],
];
assert.equal(new Set(cases.map(([id])=>id)).size,cases.length,'duplicate guest case ID');
const dir=mkdtempSync(join(tmpdir(),'atto-copy-modes-'));
try{
 for(const [id,source,expected] of cases){
  const input=join(dir,id+'.atto'), output=join(dir,id+'.wasm');
  writeFileSync(input,source);
  const r=spawnSync(compiler,[input,'-o',output],{encoding:'utf8',timeout:30000,maxBuffer:1048576});
  assert.equal(r.error,undefined,id); assert.equal(r.signal,null,id);
  if(typeof expected==='number'){
   assert.equal(r.status,0,id+': '+r.stderr);
   const bytes=readFileSync(output);assert.ok(WebAssembly.validate(bytes),id);
   const mod=new WebAssembly.Module(bytes);
   const imports=WebAssembly.Module.imports(mod); const allowed=new Set(['print_i64','print_bool','print_f64','print_str','print_newline','actor_spawn','actor_send']); for(const i of imports){assert.equal(i.module,'atto');assert.equal(i.kind,'function');assert.ok(allowed.has(i.name));} const instance=new WebAssembly.Instance(mod,{atto:Object.fromEntries(imports.map(i=>[i.name,()=>{throw Error('unexpected host effect')}]))});
   assert.equal(instance.exports.main(),BigInt(expected),id);assert.equal(instance.exports.panic_code.value,0,id);
  } else {
   assert.ok(validRejection(input,expected,r,existsSync(output)),id+': wrong diagnostic, process failure or emitted artifact: '+r.stderr);
  }
  console.log('PASS',id,expected);
 }
}finally{rmSync(dir,{recursive:true,force:true});}
