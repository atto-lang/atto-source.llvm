// node tests/regex-guest.mjs target/debug/atto-llvm
// Compile actual Atto input through the CLI. The C++ driver supplies only
// signed i64 arguments and reads the return values of the native functions.
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {existsSync,mkdtempSync,readFileSync,rmSync,writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const compiler=resolve(process.argv[2]??'target/debug/atto-llvm');
const fixture=readFileSync(new URL('../fixtures/regex/mixed-array.atto',import.meta.url),'utf8');
const tmp=mkdtempSync(join(tmpdir(),'llvm-regex-'));
let programs=0,comparisons=0,rejected=0;
function run(command,args,status=0,input=''){
  const r=spawnSync(command,args,{cwd:tmp,encoding:'utf8',input,timeout:30000});
  assert.equal(r.status,status,[command,...args,r.error,r.stderr].join(' '));
  return r;
}
function check(source,cases,diagnostics){
  const input=++programs+'.atto',out=input+'.ll';
  writeFileSync(join(tmp,input),source);
  const args=[input,'-o',out,'--emit-llvm'];
  if(diagnostics){
    const r=run(compiler,args,1);
    assert.match(r.stderr,diagnostics);
    assert(!existsSync(join(tmp,out)));
    rejected++;
    return;
  }
  run(compiler,args);
  const ir=readFileSync(join(tmp,out),'utf8');
  assert.doesNotMatch(ir,/declare |malloc|@.*regex_compile/);
  const dynamic=cases[0][0].length===1;
  const values=cases.map(([,v])=>String(v));
  const stdin=cases.map(([args])=>String(args[0]??0n)).join('\n')+'\n';
  for(const opt of ['-O0','-O2']){
    run('clang',[opt,'-x','ir','-c',out,'-o','guest.o']);
    const exe=join(tmp,'guest');
    run('c++',[dynamic?'dynamic.o':'literal.o','guest.o','-o',exe]);
    assert.deepEqual(run(exe,[],0,stdin).stdout.trim().split('\n'),values,source);
  }
  comparisons+=cases.length;
}
try{
  for(const dynamic of [true,false]){
    writeFileSync(join(tmp,'driver.cpp'),`#include <cstdint>
#include <iostream>
extern "C" std::int64_t atto_regex_classify(${dynamic?'std::int64_t':''});
int main(){std::int64_t n;while(std::cin>>n)std::cout<<atto_regex_classify(${dynamic?'n':''})<<'\\n';}
`);
    run('c++',['-std=c++17','-c','driver.cpp','-o',dynamic?'dynamic.o':'literal.o']);
  }
  // atto-platform-conformance #2482, regex-bang-full
  const examples=[
  {
    "source": "a|ab",
    "input": "ab",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "ab|a",
    "input": "ab",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "a+?",
    "input": "aaa",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "(?:|a)",
    "input": "a",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "a*?",
    "input": "",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "a*?",
    "input": "aaa",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "a|ab",
    "input": "abc",
    "expected": false,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "a+?",
    "input": "ba",
    "expected": false,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "a+",
    "input": "",
    "expected": false,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "😀|😀a",
    "input": "😀a",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "😀|😀a",
    "input": "😀b",
    "expected": false,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "é",
    "input": "é",
    "expected": false,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "[a-z]+",
    "input": "abc",
    "expected": true,
    "status": "NOT_EXECUTED"
  },
  {
    "source": "[a-z]+",
    "input": "1abc",
    "expected": false,
    "status": "NOT_EXECUTED"
  }
];
  for(const {source,input,expected} of examples){
    assert.equal(typeof expected,'boolean');
    const guest='const Regex rx = Regex('+JSON.stringify(source)+'); define pub fnc classify(): int { return match<int> '+
      JSON.stringify(input)+' over regex! rx -> 1, _ -> 0 end; }';
    check(guest,[[[],expected?1n:0n]]);
  }
  // Exercise two layers of escaping, scalar boundaries, and dot newlines.
  for(const [pattern,input,want] of [
    ['\\d+','123',1n],['\\d+','１２３',0n],['\\.','.',1n],['\\.','x',0n],
    ['.','\r',0n],['.','\n',0n],['.','😀',1n],['.','\u{10ffff}',1n],
    ['[\ud7ff-\ue000]','\ud7ff',1n],['[\ud7ff-\ue000]','\ue000',1n],
    ['(a*)+','aaa',1n],['é','e\u0301',0n]
  ]){
    const source='const Regex rx = Regex('+JSON.stringify(pattern)+'); define pub fnc classify(): int { return match<int> '+
      JSON.stringify(input)+' over regex! rx -> 1, _ -> 0 end; }';
    check(source,[[[],want]]);
  }
  const ns=[-(1n<<63n),...Array.from({length:501},(_,i)=>BigInt(i-250)),(1n<<63n)-1n];
  check(fixture,ns.map(n=>[[n],n<0n?7n:42n]));
  const ordered=fixture.replace('-[0-9]+','[0-9]{2}').replace('match<int> s','match<int> first s')
    .replace('ps[2] -> 42,\n    p -> 7','p -> 7,\n    ps[2] -> 42');
  check(ordered,ns.map(n=>[[n],n<0n?0n:n>=10n&&n<=99n?7n:42n]));
  check(fixture.replace('[0-9]+','1*').replace('-[0-9]+','2'),
    [[[12n],0n],[[11n],42n],[[2n],7n]]);
  check(fixture.replace('[0-9]+','10203').replace('-[0-9]+','-9223372036854775808'),
    [[[10203n],42n],[[10204n],0n],[[-(1n<<63n)],7n],[[-(1n<<63n)+1n],0n]]);
  for(const [source,b] of [
    [fixture.replace('");','", "i");'),/E_REGEX_SYNTAX/],
    [fixture.replace('[0-9]+','(?m)a'),/E_REGEX_UNSUPPORTED/],
    [fixture.replace('[0-9]+','^a'),/E_REGEX_SYNTAX/],
    ...['a**','a+++','a???','a{1}*','a}'].map(p=>[fixture.replace('[0-9]+',p),/E_REGEX_SYNTAX/]),
    [fixture.replace('regex! digits','regex!digits'),/E_BANG_KEYWORD_WHITESPACE/],
    [fixture.replace('regex! digits','regex! p'),/E_REGEX_OPERAND/],
    [fixture.replace('ps[2]','ps[3]'),/E_PATTERN_INDEX/],
    [ordered.replace('first s','s'),/E_REGEX_OVERLAP/],
    [ordered.replace('p -> 7,\n    ps[2] -> 42','ps[2] -> 42,\n    p -> 7'),/E_REGEX_UNREACHABLE/],
    [fixture.replace('[0-9]+','(?=a)'),/E_REGEX_UNSUPPORTED/],
    [fixture.replace('[0-9]+','[ab]*a[ab]{10}'),/E_REGEX_(PROOF_)?BUDGET/]
  ])check(source,null,b);
  assert.equal(comparisons,1039);
  assert.equal(rejected,15);
  const projected=fixture.replace('define pub fnc',
    'define fnc pick_pattern(Pattern left, Pattern right): Pattern { return right; }\n'+
    'define fnc keep_pattern(Pattern item): Pattern { return item; }\ndefine pub fnc')
    .replace('ps[2] ->','pick_pattern(ps[1], keep_pattern(ps[2])) ->')
    .replace('p ->','keep_pattern(p) ->');
  check(projected,ns.map(n=>[[n],n<0n?7n:42n]));
  check(projected.replace('ps[1]','ps[3]'),null,/E_PATTERN_INDEX/);
  check(projected.replace('return right;', 'return missing;'),null,/E_PATTERN_RETURN/);
  check(projected.replace('keep_pattern(p)','keep_pattern('.repeat(34)+'p'+')'.repeat(34)),null,/E_REGEX_BUDGET/);
  check(fixture.replace('[0-9]+','\\d+'),null,/E_REGEX_ESCAPE/);
  check(fixture.replace('classify','main'),null,/E_ENTRY/);
  check(fixture+' return 9;',null,/E_REGEX_SYNTAX/);
  const numbers=Array.from({length:5001},(_,i)=>BigInt(i-2500));
  for(const pattern of ['1*|2','(1*|2)3','(1|2)*3','(1?)*2','(1|12)+','1{1,3}2?',
    '1{0,2}2*','[1-3]+','[^1-3]+','-?[0-9]{1,2}','(?:|0)1+','(0|1|2)*','(12|21){1,2}']){
    const oracle=new RegExp('^(?:'+pattern+')$','u');
    check(fixture.replace('[0-9]+',()=>pattern).replace('p -> 7,',''),
      numbers.map(n=>[[n],oracle.test(String(n))?42n:0n]));
  }
  writeFileSync(join(tmp,'lib.atto'),fixture);
  run(compiler,['--check','lib.atto']);
  assert.match(run(compiler,['lib.atto','-o','lib'],1).stderr,/E_ENTRY/);
  assert(!existsSync(join(tmp,'lib')));
  for(const flag of ['--freestanding-core','--effect-check=pure']){
    run(compiler,['lib.atto','-o','restricted.ll','--emit-llvm',flag],1);
    assert(!existsSync(join(tmp,'restricted.ll')));
  }
  const main='const Regex r = Regex("a|ab"); define pub fnc main(): int { return match<int> "ab" over regex! r -> 42, _ -> 7 end; }';
  const exe=join(tmp,'main');
  writeFileSync(join(tmp,'main.atto'),main);
  run(compiler,['main.atto','-o','main']);
  run(exe,[],42);
  writeFileSync(join(tmp,'main.atto'),main.replace('a|ab','a**'));
  run(compiler,['main.atto','-o','main'],1);
  run(exe,[],42);
  assert.equal(comparisons,66555);
  assert.equal(rejected,21);
  console.log({programs,comparisons,rejected,optimizations:['O0','O2']});
}finally{rmSync(tmp,{recursive:true,force:true});}
