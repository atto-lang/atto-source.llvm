// Independent restricted textual LLVM IR translation validator. Node 22+.
// Validates only one closed private i64 helper, not the entrypoint or full module.
import { readFileSync } from 'node:fs';
const api = (function translationValidator() {
  const min=-(1n<<63n),max=(1n<<63n)-1n;
  const valuePattern="(?:%[A-Za-z0-9$._-]+|-?(?:0|[1-9][0-9]*))";
  const idPattern="%[A-Za-z0-9$._-]+";
  const labelPattern="[A-Za-z0-9$._-]+";
  const pairType="\\{\\s*i64,\\s*i1\\s*\\}";
  const fail=m=>{throw Error(m)};
  function literal(s){const n=BigInt(s);if(n<min||n>max)fail("literal out of range");return ["lit",String(n)];}
  function term(e,depth=0,budget={remaining:511}){
    if(depth>64||--budget.remaining<0)fail("source AST limit");
    if(!Array.isArray(e))fail("invalid source AST");
    if(e[0]==="lit"&&e.length===2&&typeof e[1]==="string"&&/^-?(0|[1-9][0-9]*)$/.test(e[1]))return literal(e[1]);
    if(e[0]==="neg"&&e.length===2)return ["sub",literal("0"),term(e[1],depth+1,budget)];
    if(["add","sub","mul"].includes(e[0])&&e.length===3)return [e[0],term(e[1],depth+1,budget),term(e[2],depth+1,budget)];
    fail("unsupported source AST");
  }
  function validate(ir,name,expected){
    if(typeof ir!=="string"||ir.length>1000000||!/^[A-Za-z0-9$._-]+$/.test(name))fail("input limit or invalid name");
    const clean=ir.split(/\r?\n/).map(l=>l.replace(/;.*$/,"").trim()).filter(Boolean);
    const header=new RegExp("^define\\s+(?:internal|private)\\s+i64\\s+@(?:\""+name.replace(/[.*+?^${}()|[\]\\]/g,"\\$&")+"\"|"+name.replace(/[.*+?^${}()|[\]\\]/g,"\\$&")+")\\(\\)\\s*(?:#[0-9]+\\s*)?\\{$");
    const starts=clean.map((s,i)=>header.test(s)?i:-1).filter(i=>i>=0);
    if(starts.length!==1)fail("unique private nullary i64 helper required");
    const start=starts[0],end=clean.indexOf("}",start+1);
    if(end<0||end-start>1024)fail("helper size or terminator");
    const blocks=new Map();let current=null;
    for(const line of clean.slice(start+1,end)){
      const m=line.match(new RegExp("^("+labelPattern+"):$"));
      if(m){if(blocks.has(m[1]))fail("duplicate block");current=[];blocks.set(m[1],current);}
      else {if(!current)fail("explicit entry required");current.push(line);}
    }
    if(!blocks.size)fail("empty helper");
    const visited=new Set(),defs=new Map(),ops=[],sizes=new WeakMap();let label=blocks.keys().next().value;
    const set=(n,v)=>{if(defs.has(n))fail("duplicate SSA definition");defs.set(n,v);};
    const get=n=>{if(n.startsWith("%")){if(!defs.has(n))fail("undefined SSA operand");return defs.get(n);}return literal(n);};
    const scalar=n=>{const v=get(n);if(!Array.isArray(v))fail("non-scalar operand");return v;};
    const callRe=new RegExp("^("+idPattern+") = call "+pairType+" @llvm\\.s(add|sub|mul)\\.with\\.overflow\\.i64\\(i64 ("+valuePattern+"), i64 ("+valuePattern+")\\)$");
    const extractRe=new RegExp("^("+idPattern+") = extractvalue "+pairType+" ("+idPattern+"), ([01])$");
    const brRe=new RegExp("^br i1 ("+idPattern+"), label %("+labelPattern+"), label %("+labelPattern+")$");
    const retRe=new RegExp("^ret i64 ("+valuePattern+")$");
    let result;
    for(let steps=0;steps<128;steps++){
      if(visited.has(label)||!blocks.has(label))fail("cycle or missing block");
      visited.add(label);const body=blocks.get(label);
      // Each success block has either a single return or one checked op.
      const ret=body.length===1&&body[0].match(retRe);
      if(ret){result=scalar(ret[1]);break;}
      if(body.length!==4)fail("unsupported instruction sequence");
      const c=body[0].match(callRe),x=body[1].match(extractRe),y=body[2].match(extractRe),b=body[3].match(brRe);
      if(!c||!x||!y||!b||x[2]!==c[1]||y[2]!==c[1]||x[3]!=="0"||y[3]!=="1"||b[1]!==y[1])fail("checked intrinsic/extract/guard mismatch");
      const left=scalar(c[3]),right=scalar(c[4]);
      const size=1+(sizes.get(left)??1)+(sizes.get(right)??1);
      if(size>511)fail("expanded IR expression limit");
      const op=[c[2],left,right];sizes.set(op,size);
      set(c[1],{pair:true});set(x[1],op);set(y[1],{overflow:true});ops.push(op);
      const trap=blocks.get(b[2]);
      if(b[2]===b[3]||visited.has(b[2])||!trap||trap.length!==2||trap[0]!=="call void @llvm.trap()"||trap[1]!=="unreachable")fail("overflow must trap");
      visited.add(b[2]);label=b[3];
    }
    if(!result||visited.size!==blocks.size)fail("missing return or unvalidated block");
    const target=term(expected);
    if(JSON.stringify(result)!==JSON.stringify(target))fail("source/IR expression mismatch");
    // Every checked operation must contribute exactly once in postorder.
    // This also rejects extra checked operations with observable overflow.
    const required=[];function walk(e){if(e[0]==="lit")return;walk(e[1]);walk(e[2]);required.push(e);}walk(target);
    if(JSON.stringify(ops)!==JSON.stringify(required))fail("operation order/count mismatch");
    return {ok:true,checkedOperations:ops.length,validatedBlocks:visited.size};
  }
  function selfTest(){
    const ir=`define internal i64 @"$atto_closed_nullary$0"() {
entry:
  %p = call { i64, i1 } @llvm.ssub.with.overflow.i64(i64 20, i64 3)
  %v = extractvalue { i64, i1 } %p, 0
  %o = extractvalue { i64, i1 } %p, 1
  br i1 %o, label %trap, label %ok
trap:
  call void @llvm.trap()
  unreachable
ok:
  ret i64 %v
}`;
    const name="$atto_closed_nullary$0",expected=["sub",["lit","20"],["lit","3"]];
    const nested=`define internal i64 @"$atto_closed_nullary$0"() {
entry:
  %p = call { i64, i1 } @llvm.ssub.with.overflow.i64(i64 70, i64 1)
  %v = extractvalue { i64, i1 } %p, 0
  %o = extractvalue { i64, i1 } %p, 1
  br i1 %o, label %trap, label %next
trap:
  call void @llvm.trap()
  unreachable
next:
  %p2 = call { i64, i1 } @llvm.ssub.with.overflow.i64(i64 100, i64 %v)
  %v2 = extractvalue { i64, i1 } %p2, 0
  %o2 = extractvalue { i64, i1 } %p2, 1
  br i1 %o2, label %trap2, label %ok
trap2:
  call void @llvm.trap()
  unreachable
ok:
  ret i64 %v2
}`;
    const valid=[validate(ir,name,expected),validate(nested,name,["sub",["lit","100"],["sub",["lit","70"],["lit","1"]]]),validate(`define private i64 @f() {\nentry:\nret i64 42\n}`, "f",["lit","42"])];
    const mutants=[
      ["reverse-operands",ir.replace("i64 20, i64 3","i64 3, i64 20")],
      ["wrong-op",ir.replace("ssub.with","sadd.with")],
      ["ignore-overflow",ir.replace("br i1 %o","br i1 %v")],
      ["swap-edges",ir.replace("label %trap, label %ok","label %ok, label %trap")],
      ["no-trap",ir.replace("call void @llvm.trap()","call void @other()")],
      ["constant-return",ir.replace("ret i64 %v","ret i64 17")],
      ["missing-extract",ir.replace("  %o = extractvalue { i64, i1 } %p, 1\n","")],
      ["unvalidated-block",ir.replace("ok:\n","extra:\n  ret i64 0\nok:\n")],
      ["external-helper",ir.replace("define internal","define")],
      ["side-effect",ir.replace("ret i64 %v","call void @side_effect()\n  ret i64 %v")],
      ["duplicate-ssa",nested.replace("%p2 = call","%p = call")]
    ];
    const rejected=mutants.map(([nameOfMutation,code])=>{try{validate(code,name,nameOfMutation==="duplicate-ssa"?["sub",["lit","100"],["sub",["lit","70"],["lit","1"]]]:expected);return {mutation:nameOfMutation,ok:false};}catch(e){return {mutation:nameOfMutation,ok:true,reason:e.message};}});
    // Ensure expanded DAG terms cannot exhaust the verifier.
    let deep=["lit","1"];
    for(let i=0;i<70;i++)deep=["neg",deep];
    const tiny="define private i64 @f() {\nentry:\nret i64 1\n}";
    const limitChecks=[];
    try {validate(tiny,"f",deep);fail("depth accepted");}
    catch(e){if(e.message!=="source AST limit")throw e;limitChecks.push("source AST depth");}
    let dag="define private i64 @f() {\nentry:\n",operand="1";
    for(let i=0;i<10;i++){
      dag+="%p"+i+" = call { i64, i1 } @llvm.sadd.with.overflow.i64(i64 "+operand+", i64 "+operand+")\n";
      dag+="%v"+i+" = extractvalue { i64, i1 } %p"+i+", 0\n";
      dag+="%o"+i+" = extractvalue { i64, i1 } %p"+i+", 1\n";
      dag+="br i1 %o"+i+", label %trap"+i+", label %next"+i+"\n";
      dag+="trap"+i+":\ncall void @llvm.trap()\nunreachable\nnext"+i+":\n";
      operand="%v"+i;
    }
    dag+="ret i64 "+operand+"\n}";
    try {validate(dag,"f",["lit","1"]);fail("expanded DAG accepted");}
    catch(e){if(e.message!=="expanded IR expression limit")throw e;limitChecks.push("expanded IR DAG");}
    if(rejected.some(x=>!x.ok))fail("mutation escaped");
    return {positive:valid.length,rejected:rejected.length,valid,mutations:rejected,limitChecks};
  }
  return {validate,selfTest};
})();
if (process.argv.length === 2) console.log(JSON.stringify(api.selfTest(),null,2));
else if (process.argv.length === 5) console.log(JSON.stringify(api.validate(readFileSync(process.argv[2],'utf8'),process.argv[3],JSON.parse(process.argv[4]))));
else throw Error('usage: node validator.mjs [module.ll helper-name expected-AST-JSON]');
