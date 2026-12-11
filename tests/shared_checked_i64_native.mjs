// Source-derived adapter of the pinned Java/JS/Cranelift/Forge/.NET corpus.
// The BigInt oracle validates mapping; only native mode executes Atto output.
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {createHash} from 'node:crypto';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
function reviewedCases(tsv){
  const MIN=-(1n<<63n),MAX=(1n<<63n)-1n;
  const map=[
    ["safe-zero","sum(0,0)","sum",["0","0"]],
    ["safe-upper","sum(9223372036854775807,-1)","sum",["9223372036854775807","-1"]],
    ["safe-lower","subtract(-9223372036854775808,-1)","sub",["-9223372036854775808","-1"]],
    ["safe-multiply","multiply(-3037000499,3037000499)","mul",["-3037000499","3037000499"]],
    ["safe-negate","opposite(-42)","neg",["-42"]],
    ["safe-min-rem","remainder(-9223372036854775808,-1)","rem",["-9223372036854775808","-1"]],
    ["safe-negative-rem","remainder(-7,3)","rem",["-7","3"]],
    ["overflow-add","sum(9223372036854775807,1)","sum",["9223372036854775807","1"]],
    ["overflow-sub","subtract(-9223372036854775808,1)","sub",["-9223372036854775808","1"]],
    ["overflow-mul","multiply(3037000500,3037000500)","mul",["3037000500","3037000500"]],
    ["overflow-negate","opposite(-9223372036854775808)","neg",["-9223372036854775808"]],
    ["overflow-mul-min","multiply(-9223372036854775808,-1)","mul",["-9223372036854775808","-1"]],
    ["overflow-cancel","subtract(sum(9223372036854775807,1),1)","cancel",["9223372036854775807","1","1"]],
    ["overflow-argument","sum(opposite(-9223372036854775808),1)","arg",["-9223372036854775808","1"]],
    ["zero-divisor","remainder(1,0)","rem",["1","0"]]
  ];
  const rows=tsv.trimEnd().split("\n");
  if(rows.length!==map.length)throw Error("Unexpected corpus length");
  const cases=rows.map((line,i)=>{
    const fields=line.split("|");
    if(fields.length!==4)throw Error("Bad row "+i);
    const [id,kind,expression,expected]=fields,[name,expr,op,args]=map[i];
    if(id!==name||expression!==expr)throw Error("Unreviewed source mapping "+id);
    const [x,y,z]=args.map(BigInt);
    function checked(n){if(n<MIN||n>MAX)throw Error("ORES_I64_OVERFLOW");return n;}
    let actual,classification;
    try{
      switch(op){
        case "sum": actual=checked(x+y);break;
        case "sub": actual=checked(x-y);break;
        case "mul": actual=checked(x*y);break;
        case "neg": actual=checked(-x);break;
        case "rem": if(y===0n)throw Error("DIVISION_BY_ZERO");actual=x%y;break;
        case "cancel": actual=checked(checked(x+y)-z);break;
        case "arg": actual=checked(checked(-x)+y);break;
        default:throw Error("Invalid mapping");
      }
      classification="value";actual=String(actual);
    }catch(e){
      if(e.message==="ORES_I64_OVERFLOW")classification="overflow";
      else if(e.message==="DIVISION_BY_ZERO")classification="zero";
      else throw e;
      actual=e.message;
    }
    if(actual!==expected||classification!==kind)throw Error("Reference disagrees "+id);
    return {id,kind,expected,op,args};
  });
  return cases;
}
const corpus=readFileSync(new URL('../contracts/checked-i64-all-backends-v1/cases.tsv',import.meta.url));
const hash=createHash('sha1').update('blob '+corpus.length+'\0').update(corpus).digest('hex');
assert.equal(hash,'71309fac2ab6b2191a0056c84d78987bd342dce0');
const cases=reviewedCases(corpus.toString('utf8'));
assert.equal(cases.filter(c=>c.kind==='value').length,7);
assert.equal(cases.filter(c=>c.kind==='overflow').length,7);
assert.equal(cases.filter(c=>c.kind==='zero').length,1);
if(process.argv[2]==='--reference-only'){
  console.log('SHARED_I64_REFERENCE_PASS cases=15 native_guest=NOT_EXECUTED');
} else {
  assert.equal(process.platform,'linux');
  assert.equal(process.arch,'x64');
  assert(process.argv[2],'actual LLVM compiler path required');
  const compiler=resolve(process.argv[2]),clang=process.argv[3]??'clang';
  const work=mkdtempSync(join(tmpdir(),'atto-i64-native-'));
  function run(cmd,args){
    const out=spawnSync(cmd,args,{cwd:work,encoding:'utf8',timeout:20000,maxBuffer:8*1024*1024});
    if(out.error)throw out.error;
    return out;
  }
  function success(cmd,args){
    const out=run(cmd,args);
    assert.equal(out.signal,null,cmd);
    assert.equal(out.status,0,cmd+': '+out.stderr);
    return out.stdout;
  }
  function cInt(s){
    if(s==='-9223372036854775808')return 'INT64_MIN';
    if(s.startsWith('-'))return '(-INT64_C('+s.slice(1)+'))';
    return 'INT64_C('+s+')';
  }
  try{
    const source=[
      'pub fnc atto_shared_sum(int x,int y): int { return x+y; }',
      'pub fnc atto_shared_sub(int x,int y): int { return x-y; }',
      'pub fnc atto_shared_mul(int x,int y): int { return x*y; }',
      'pub fnc atto_shared_neg(int x): int { return -x; }',
      'pub fnc atto_shared_rem(int x,int y): int { return Integer.rem(x,y); }',
      'pub fnc atto_shared_cancel(int x,int y,int z): int { return (x+y)-z; }',
      'pub fnc atto_shared_arg(int x,int y): int { return -x+y; }',
      'pub fnc main(): int { return 42; }',''
    ].join('\n');
    writeFileSync(join(work,'guest.atto'),source,{flag:'wx'});
    const ir=success(compiler,[join(work,'guest.atto')]);
    assert.match(ir,/llvm\.trap/);
    for(const op of ['sum','sub','mul','neg','rem','cancel','arg']){
      assert.match(ir,new RegExp('define[^\\n]*i64 @atto_shared_'+op+'\\('));
    }
    writeFileSync(join(work,'guest.ll'),ir,{flag:'wx'});
    const observer=[
      '#include <stdint.h>','#include <inttypes.h>','#include <stdio.h>','#include <stdlib.h>','#include <sys/resource.h>',
      ...['sum','sub','mul','neg','rem','cancel','arg'].map(op=>'extern int64_t atto_shared_'+op+'('+Array(op==='neg'?1:op==='cancel'?3:2).fill('int64_t').join(',')+');'),
      'int main(int argc,char **argv){',
      'struct rlimit lim={0,0}; if(setrlimit(RLIMIT_CORE,&lim)!=0||argc!=2)return 90;',
      'int64_t result; switch(atoi(argv[1])){',
      ...cases.map((c,i)=>'case '+i+': result=atto_shared_'+c.op+'('+c.args.map(cInt).join(',')+');break;'),
      'default:return 91;} printf("%" PRId64 "\\n",result);return 0;}',''
    ].join('\n');
    writeFileSync(join(work,'observer.c'),observer,{flag:'wx'});
    let values=0,traps=0;
    for(const opt of ['0','2']){
      success(clang,['-O'+opt,'-x','ir','-c','guest.ll','-o','guest-O'+opt+'.o']);
      success('objcopy',['--redefine-sym','main=atto_shared_fixture_main','guest-O'+opt+'.o','renamed-O'+opt+'.o']);
      success(clang,['-O2','-std=c11','-Wall','-Wextra','-Werror','observer.c','renamed-O'+opt+'.o','-o','observer-O'+opt]);
      for(const [i,c] of cases.entries()){
        const observed=run(join(work,'observer-O'+opt),[String(i)]);
        assert.equal(observed.stderr,'',c.id);
        if(c.kind==='value'){
          assert.equal(observed.signal,null,c.id);
          assert.equal(observed.status,0,c.id);
          assert.equal(observed.stdout,c.expected+'\n',c.id);
          values++;
        }else{
          assert.equal(observed.stdout,'',c.id);
          assert.equal(observed.status,null,c.id);
          assert.equal(observed.signal,'SIGILL',c.id+' requires terminal native trap');
          traps++;
        }
      }
    }
    assert.equal(values,14);assert.equal(traps,16);
    assert.equal(readFileSync(join(work,'guest.atto'),'utf8'),source);
    console.log('SHARED_I64_LLVM_NATIVE_PASS values=14 terminal_traps=16 modes=O0,O2');
  }finally{rmSync(work,{recursive:true,force:true});}
}
