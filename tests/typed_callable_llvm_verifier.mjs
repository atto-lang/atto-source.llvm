// Restricted typed callable ABI/checked helper validator; assumes well-formed LLVM IR.
import {readFileSync} from 'node:fs';
const api=(function typedCallableVerifier(){
 const fail=m=>{throw Error(m)};
 const id="[A-Za-z0-9$._-]+",ssa="%"+id,number="-?(?:0|[1-9][0-9]*)",operand="(?:"+ssa+"|"+number+")",pair="\\{\\s*i64,\\s*i1\\s*\\}",ptr="(?:ptr|i64\\*)";
 const esc=s=>{if(typeof s!=="string"||!new RegExp("^"+id+"$").test(s))fail("invalid symbol");return s.replace(/[.*+?^${}()|[\]\\]/g,"\\$&");};
 const symbol=s=>"(?:\""+esc(s)+"\"|"+esc(s)+")";
 const lit=s=>{if(typeof s!=="string"||s.length>21||!new RegExp("^"+number+"$").test(s))fail("invalid i64 literal");const n=BigInt(s);if(n<-(1n<<63n)||n>(1n<<63n)-1n)fail("i64 range");return ["lit",String(n)];};
 const eq=(a,b)=>JSON.stringify(a)===JSON.stringify(b);
 function validate(ir,helper,guest,params,args,expected){
  if(typeof ir!=="string"||ir.length>1000000||!Array.isArray(params)||params.length<1||params.length>8||new Set(params).size!==params.length||!Array.isArray(args)||args.length!==params.length||helper===guest)fail("invalid profile input");
  params.forEach(esc);const values=args.map(lit);
  const lines=ir.split(/\r?\n/).map(x=>x.replace(/;.*$/,"").trim()).filter(Boolean);
  function body(name,signature,link){
   const h=new RegExp("^define "+link+"i64 @"+symbol(name)+"\\("+signature+"\\)(?: !atto\\.source\\.routine_id\\.v1 ![0-9]+)? \\{$");
   const matches=lines.map((x,i)=>h.test(x)?i:-1).filter(i=>i>=0);
   if(matches.length!==1)fail("unique expected function signature: "+name);
   const start=matches[0],end=lines.indexOf("}",start+1);
   if(end<0||end-start>1024)fail("function limit");
   const blocks=new Map();let b;
   for(const line of lines.slice(start+1,end)){
    const label=line.match(new RegExp("^("+id+"):$"));
    if(label){if(blocks.has(label[1]))fail("duplicate label");b=[];blocks.set(label[1],b);}
    else{if(!b)fail("missing explicit block");b.push(line);}
   }
   if(!blocks.has("entry")||blocks.keys().next().value!=="entry")fail("entry required");
   return blocks;
  }
  const g=body(guest,"","(?:internal |dso_local )?");
  const gl=g.get("entry"),callRe=new RegExp("^("+ssa+") = call i64 @"+symbol(helper)+"\\("+values.map(v=>"i64 "+v[1]).join(", ")+"\\)$");
  const call=gl[0]?.match(callRe);
  if(g.size!==1||gl.length!==2||!call||gl[1]!=="ret i64 "+call[1])fail("caller must pass exact ordered literals and return helper result");
  const blocks=body(helper,params.map(p=>"i64 %"+esc(p)).join(", "),"(?:internal |private )");
  const defs=new Map(params.map(p=>["%"+p,["param",p]]));
  const slots=new Map(),saved=new Set(),used=new Set(),visited=new Set(),ops=[],sizes=new WeakMap();
  const set=(key,val)=>{if(defs.has(key)||slots.has(key))fail("duplicate SSA identity");defs.set(key,val);};
  const get=key=>{if(key.startsWith("%")){if(!defs.has(key)||!Array.isArray(defs.get(key)))fail("undefined scalar");return defs.get(key);}return lit(key);};
  const allocRe=new RegExp("^("+ssa+") = alloca i64(?:, align (?:4|8))?$");
  const storeRe=new RegExp("^store i64 ("+ssa+"), "+ptr+" ("+ssa+")(?:, align (?:4|8))?$");
  const loadRe=new RegExp("^("+ssa+") = load i64, "+ptr+" ("+ssa+")(?:, align (?:4|8))?$");
  const checkedRe=new RegExp("^("+ssa+") = call "+pair+" @llvm\\.s(add|sub|mul)\\.with\\.overflow\\.i64\\(i64 ("+operand+"), i64 ("+operand+")\\)$");
  const extractRe=new RegExp("^("+ssa+") = extractvalue "+pair+" ("+ssa+"), ([01])$");
  const brRe=new RegExp("^br i1 ("+ssa+"), label %("+id+"), label %("+id+")$");
  const retRe=new RegExp("^ret i64 ("+operand+")$");
  let label="entry",result=null;
  for(let step=0;step<128;step++){
   if(visited.has(label)||!blocks.has(label))fail("cycle or missing block");
   visited.add(label);const b=blocks.get(label);let i=0;
   if(label==="entry"){
    for(const p of params){
     const a=b[i++]?.match(allocRe),s=b[i++]?.match(storeRe);
     if(!a||!s||s[1]!=="%"+p||s[2]!==a[1]||defs.has(a[1])||slots.has(a[1]))fail("distinct ordered parameter store required");
     slots.set(a[1],["param",p]);saved.add(p);
    }
   }
   while(i<b.length){
    const l=b[i].match(loadRe);if(!l)break;
    if(!slots.has(l[2]))fail("unknown parameter slot");
    set(l[1],slots.get(l[2]));used.add(l[1]);i++;
   }
   const ret=b[i]?.match(retRe);
   if(ret&&i+1===b.length){result=get(ret[1]);break;}
   if(b.length-i!==4)fail("unsupported arithmetic block");
   const c=b[i].match(checkedRe),x=b[i+1].match(extractRe),y=b[i+2].match(extractRe),br=b[i+3].match(brRe);
   if(!c||!x||!y||!br||x[2]!==c[1]||y[2]!==c[1]||x[3]!=="0"||y[3]!=="1"||br[1]!==y[1])fail("overflow guard shape");
   const left=get(c[3]),right=get(c[4]),size=1+(sizes.get(left)??1)+(sizes.get(right)??1);
   if(size>511)fail("expanded expression limit");
   const op=[c[2],left,right];sizes.set(op,size);ops.push(op);
   set(c[1],{pair:true});set(x[1],op);set(y[1],{flag:true});
   const trap=blocks.get(br[2]);if(br[2]===br[3]||visited.has(br[2])||!trap||!eq(trap,["call void @llvm.trap()","unreachable"]))fail("overflow must trap");
   visited.add(br[2]);label=br[3];
  }
  if(!result||visited.size!==blocks.size||saved.size!==params.length)fail("incomplete helper");
  const required=[];let budget=511;
  function term(e,depth=0){
   if(!Array.isArray(e)||--budget<0||depth>64)fail("source AST limit");
   if(e[0]==="lit"&&e.length===2)return lit(e[1]);
   if(e[0]==="param"&&e.length===2&&params.includes(e[1]))return e;
   let v;
   if(e[0]==="neg"&&e.length===2)v=["sub",["lit","0"],term(e[1],depth+1)];
   else if(["add","sub","mul"].includes(e[0])&&e.length===3)v=[e[0],term(e[1],depth+1),term(e[2],depth+1)];
   else fail("unsupported source AST");
   required.push(v);return v;
  }
  const target=term(expected);
  if(!eq(target,result)||!eq(required,ops))fail("source arithmetic or binding mismatch");
  return {ok:true,parameters:params.length,slots:slots.size,operations:ops.length,blocks:visited.size};
 }
 function selfTest(){
  const ir=`define internal i64 @helper(i64 %x, i64 %y) {
entry:
  %xs = alloca i64, align 8
  store i64 %x, ptr %xs, align 8
  %ys = alloca i64, align 8
  store i64 %y, ptr %ys, align 8
  %a = load i64, ptr %xs, align 8
  %b = load i64, ptr %ys, align 8
  %p = call { i64, i1 } @llvm.ssub.with.overflow.i64(i64 %a, i64 %b)
  %v = extractvalue { i64, i1 } %p, 0
  %o = extractvalue { i64, i1 } %p, 1
  br i1 %o, label %trap, label %ok
trap:
  call void @llvm.trap()
  unreachable
ok:
  ret i64 %v
}
define i64 @guest() {
entry:
  %r = call i64 @helper(i64 20, i64 3)
  ret i64 %r
}`;
  const params=["x","y"],args=["20","3"],ast=["sub",["param","x"],["param","y"]];
  const positives=[validate(ir,"helper","guest",params,args,ast),validate(ir.replaceAll("ptr %","i64* %"),"helper","guest",params,args,ast)];
  const eight=Array.from({length:8},(_,i)=>"p"+i),eightArgs=["0","1","2","3","4","5","6","9223372036854775807"];
  const eightIR="define private i64 @eight("+eight.map(p=>"i64 %"+p).join(", ")+") {\nentry:\n"+eight.map(p=>"%"+p+"s = alloca i64, align 8\nstore i64 %"+p+", ptr %"+p+"s, align 8").join("\n")+"\n%r = load i64, ptr %p7s, align 8\nret i64 %r\n}\ndefine i64 @guest() {\nentry:\n%r = call i64 @eight("+eightArgs.map(x=>"i64 "+x).join(", ")+")\nret i64 %r\n}";
  positives.push(validate(eightIR,"eight","guest",eight,eightArgs,["param","p7"]));
  const mutants=[
   ["swapped-arguments",ir.replace("i64 20, i64 3","i64 3, i64 20")],
   ["swapped-store",ir.replace("store i64 %x, ptr %xs","store i64 %y, ptr %xs")],
   ["aliased-slot",ir.replace("%ys = alloca","%xs = alloca").replace("store i64 %y, ptr %ys","store i64 %y, ptr %xs")],
   ["swapped-read",ir.replace("load i64, ptr %xs","load i64, ptr %ys")],
   ["wrong-width",ir.replace("i64 %x, i64 %y","i32 %x, i64 %y")],
   ["wrong-return",ir.replace("ret i64 %r","ret i64 17")],
   ["wrong-intrinsic",ir.replace("ssub.with","sadd.with")],
   ["missing-trap",ir.replace("call void @llvm.trap()","call void @other()")],
   ["unvalidated-block",ir.replace("ok:\n","other:\nret i64 0\nok:\n")],
   ["external-helper",ir.replace("define internal i64 @helper","define i64 @helper")],
   ["missing-initialization",ir.replace("  store i64 %y, ptr %ys, align 8\n","")],
   ["unexpected-write",ir.replace("  %a = load","  store i64 0, ptr %xs\n  %a = load")]
  ];
  const rejected=mutants.map(([mutation,code])=>{try{validate(code,"helper","guest",params,args,ast);return {mutation,rejected:false};}catch(e){return {mutation,rejected:true,reason:e.message};}});
  if(rejected.some(x=>!x.rejected))fail("mutation escaped");
  return {positive:positives.length,mutations:rejected.length,positives,rejected};
 }
 return {validate,selfTest};
})();
if(process.argv.length===2) console.log(JSON.stringify(api.selfTest(),null,2));
else if(process.argv.length===8) console.log(JSON.stringify(api.validate(readFileSync(process.argv[2],'utf8'),process.argv[3],process.argv[4],JSON.parse(process.argv[5]),JSON.parse(process.argv[6]),JSON.parse(process.argv[7]))));
else throw Error('usage: node validator.mjs [module.ll helper guest params-json args-json expected-ast-json]');
