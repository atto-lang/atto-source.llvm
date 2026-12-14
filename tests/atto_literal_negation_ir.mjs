// Compiler IR regression, not guest execution.
import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {createHash} from 'node:crypto';
import fs from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join, resolve} from 'node:path';

const compiler=await fs.realpath(resolve(process.argv[2]));
const hash=b=>createHash('sha256').update(b).digest('hex');
const before=hash(await fs.readFile(compiler));
const dir=await fs.mkdtemp(join(tmpdir(),'atto-literal-ir-'));
async function compileIr(name,source) {
  const file=join(dir,name+'.atto');
  await fs.writeFile(file,source,{flag:'wx'});
  const ir=execFileSync(compiler,['--tree-shake','--tree-shake-root=main','--target=wasm32',file],
    {cwd:dir,encoding:'utf8',timeout:30000,maxBuffer:2*1024*1024});
  assert.match(ir,/^target triple = "wasm32-[^"\n]+"$/m,name+': target');
  assert.equal(await fs.readFile(file,'utf8'),source,name+': source changed');
  return ir;
}
function body(ir,name) {
  const found=[...ir.matchAll(new RegExp('^define\\s+i64\\s+@'+name+'\\([^)]*\\)[^\\n{]*\\{\\n([\\s\\S]*?)^\\}','gm'))];
  assert.equal(found.length,1,name+': exact function body required');
  return found[0][1];
}
try {
  const helper='fnc checked(int x, int y): int { return x + y; }\n';
  const pairs=[
    ['small','-2, -1','-2, i64 -1'],
    ['max-magnitude','-9223372036854775807, -2','-9223372036854775807, i64 -2'],
    ['min-literal','-9223372036854775808, -1','-9223372036854775808, i64 -1'],
    ['zero','-0, 2','0, i64 2']
  ];
  for(const [name,args,expected] of pairs){
    const source=helper+'pub fnc main(): int { return checked('+args+'); }\n';
    const ir=await compileIr(name,source),entry=body(ir,'main');
    assert.ok(entry.includes('call i64 @checked(i64 '+expected+')'),name+': expected immediate arguments');
    assert.doesNotMatch(entry,/with\.overflow|llvm\.trap/,name+': redundant literal control flow');
    assert.ok(body(ir,'checked').includes('@llvm.sadd.with.overflow.i64'),name+': checked addition removed');
    console.log(JSON.stringify({case:name,source_sha256:hash(source),ir_sha256:hash(ir),result:'literal-immediate'}));
  }
  for(const [name,source,fn] of [
    ['runtime-min','fnc checked(int x, int y): int { return -x; }\npub fnc main(): int { return checked(-9223372036854775808, 0); }\n','checked'],
    ['nested-min','pub fnc main(): int { return -(-9223372036854775808); }\n','main']
  ]){
    const ir=await compileIr(name,source),b=body(ir,fn);
    assert.ok(b.includes('@llvm.ssub.with.overflow.i64')&&b.includes('llvm.trap')&&b.includes('unreachable'),name+': runtime negation lost checked trap');
    console.log(JSON.stringify({case:name,source_sha256:hash(source),ir_sha256:hash(ir),result:'checked-negation'}));
  }
  assert.equal(hash(await fs.readFile(compiler)),before,'compiler changed during test');
  console.log('LITERAL_NEGATION_IR_PASS cases=6 IR_ONLY compiler_sha256='+before);
}finally{await fs.rm(dir,{recursive:true,force:true})}
