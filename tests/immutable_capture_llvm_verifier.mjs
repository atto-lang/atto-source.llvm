// Independent restricted unoptimized capture translation validator. Requires LLVM well-formedness separately.
import {readFileSync} from 'node:fs';
const api=(function captureVerifier(){
 const fail=m=>{throw Error(m)},eq=(a,b)=>JSON.stringify(a)===JSON.stringify(b);
 const id="[A-Za-z0-9$._-]+",ssa="%"+id,num="-?(?:0|[1-9][0-9]*)",arg="(?:"+ssa+"|"+num+")",ptr="(?:ptr|i64\\*)",pair="\\{\\s*i64,\\s*i1\\s*\\}";
 const re=s=>new RegExp("^"+s+"$"),symbol=s=>{if(!re(id).test(s))fail("symbol");const e=s.replace(/[.*+?^${}()|[\]\\]/g,"\\$&");return '(?:"'+e+'"|'+e+')';};
 const literal=x=>{if(!re(num).test(x)||x.length>21)fail("literal");let n=BigInt(x);if(n<-(1n<<63n)||n>(1n<<63n)-1n)fail("i64 range");return ["lit",String(n)]};
 const L=x=>["lit",String(x)],V=x=>["read",x],P=x=>["param",x],O=(op,a,b)=>[op,a,b];
 const fixtures={
 offset:{locals:[["offset",L(10)]],captures:["offset"],params:["x"],args:[L(32)],result:O("add",P("x"),P("offset"))},
 order:{locals:[["a",L(20)],["b",L(3)]],captures:["b","a"],params:["x"],args:[L(34)],result:O("add",O("sub",P("b"),P("a")),P("x"))},
 repeated:{locals:[["offset",L(10)]],captures:["offset"],params:["x"],args:[L(22)],result:O("add",O("add",P("offset"),P("x")),P("offset"))},
 chained:{locals:[["a",L(10)],["b",O("add",V("a"),L(2))]],captures:["b"],params:["x"],args:[L(30)],result:O("add",P("b"),P("x"))},
 computed:{locals:[["offset",L(10)]],captures:["offset"],params:["x"],args:[O("mul",L(4),L(8))],result:O("add",P("x"),P("offset"))},
 unused:{locals:[["ignored",L(99)],["offset",L(10)]],captures:["offset"],params:["x"],args:[L(32)],result:O("add",P("x"),P("offset"))},
 shadow:{locals:[["x",L(99)]],captures:[],params:["x"],args:[L(41)],result:O("add",P("x"),L(1))},
 boundary:{locals:[["offset",L("9223372036854775807")]],captures:["offset"],params:["x"],args:[L("9223372036854775796")],result:O("sub",P("offset"),P("x"))}
 };
 const alloc=re("("+ssa+") = alloca i64(?:, align (?:4|8))?"),store=re("store i64 ("+arg+"), "+ptr+" ("+ssa+")(?:, align (?:4|8))?"),load=re("("+ssa+") = load i64, "+ptr+" ("+ssa+")(?:, align (?:4|8))?"),life=re("call void @llvm\\.lifetime\\.(start|end)\\.(?:p0|p0i8)\\(i64 8, (?:ptr|i8\\*) (?:nonnull )?("+ssa+")\\)"),checked=re("("+ssa+") = call "+pair+" @llvm\\.s(add|sub|mul)\\.with\\.overflow\\.i64\\(i64 ("+arg+"), i64 ("+arg+")\\)"),extract=re("("+ssa+") = extractvalue "+pair+" ("+ssa+"), ([01])"),branch=re("br i1 ("+ssa+"), label %("+id+"), label %("+id+")"),ret=re("ret i64 ("+arg+")");
 function validate(ir,key,helper,guest="__oreslang_guest_main"){
  const f=fixtures[key];if(!f||typeof ir!=="string"||ir.length>1000000||helper===guest)fail("profile");
  const params=[...f.captures,...f.params],lines=ir.split(/\r?\n/).map(l=>l.replace(/;.*$/,"").trim()).filter(Boolean);
  function blocks(name,ps,link){
   const h=re("define "+link+"i64 @"+symbol(name)+"\\("+ps.map(p=>"i64 %"+p).join(", ")+"\\)(?: !atto\\.source\\.routine_id\\.v1 ![0-9]+)? \\{");
   const starts=lines.map((l,i)=>h.test(l)?i:-1).filter(i=>i>=0);if(starts.length!==1)fail("unique definition "+name);
   const st=starts[0],end=lines.indexOf("}",st+1);if(end<0||end-st>1024)fail("function limit");
   const map=new Map();let b;
   for(const l of lines.slice(st+1,end)){const m=l.match(re("("+id+"):"));if(m){if(map.has(m[1]))fail("duplicate label");b=[];map.set(m[1],b);}else{if(!b)fail("entry");b.push(l);}}
   if(map.keys().next().value!=="entry")fail("entry");return map;
  }
  function interpret(map,isHelper){
   const defs=new Map(),slots=new Map(),seen=new Set(),trace=[],sizes=new WeakMap();
   const known=new Set(),get=x=>x.startsWith("%")?(defs.has(x)&&Array.isArray(defs.get(x))?defs.get(x):fail("undefined value")):literal(x);
   const def=(x,v)=>{if(known.has(x))fail("duplicate SSA");known.add(x);defs.set(x,v)};
   if(isHelper)for(const p of params)def("%"+p,P(p));
   const callRe=re("("+ssa+") = call i64 @"+symbol(helper)+"\\((.*)\\)");
   let label="entry",result=null;
   for(let count=0;count<128;count++){
    if(seen.has(label)||!map.has(label))fail("bad path");seen.add(label);
    const b=map.get(label);let successor=null;
    for(let i=0;i<b.length;i++){
     const line=b[i];let m;
     if((m=line.match(alloc))){if(known.has(m[1]))fail("duplicate slot");known.add(m[1]);slots.set(m[1],{live:isHelper,value:null,ended:false});trace.push(["alloc",m[1]]);}
     else if((m=line.match(life))){const s=slots.get(m[2]);if(isHelper||!s)fail("lifetime slot");if(m[1]==="start"){if(s.live||s.ended)fail("duplicate start");s.live=true;}else{if(!s.live||s.value===null)fail("invalid end");s.live=false;s.ended=true;}trace.push([m[1],m[2]]);}
     else if((m=line.match(store))){const s=slots.get(m[2]);if(!s||!s.live||s.value!==null)fail("invalid or repeated store");s.value=get(m[1]);trace.push(["store",m[2],s.value]);}
     else if((m=line.match(load))){const s=slots.get(m[2]);if(!s||!s.live||s.value===null)fail("uninitialized/retired read");const value=isHelper?s.value:V(m[2]);def(m[1],value);trace.push(["load",m[2]]);}
     else if((m=line.match(checked))){
      if(i+3!==b.length-1)fail("checked operation must terminate block");
      const x=b[i+1].match(extract),y=b[i+2].match(extract),br=b[i+3].match(branch);
      if(!x||!y||!br||x[2]!==m[1]||y[2]!==m[1]||x[3]!=="0"||y[3]!=="1"||br[1]!==y[1])fail("overflow guard");
      const a=get(m[3]),z=get(m[4]),size=1+(sizes.get(a)??1)+(sizes.get(z)??1);if(size>511)fail("expression limit");
      const op=O(m[2],a,z);sizes.set(op,size);def(m[1],null);def(x[1],op);def(y[1],null);trace.push(["op",op]);
      if(br[2]===br[3]||seen.has(br[2])||!eq(map.get(br[2]),["call void @llvm.trap()","unreachable"]))fail("overflow target");
      seen.add(br[2]);successor=br[3];break;
     }else if((m=line.match(callRe))){
      if(isHelper)fail("unexpected helper call");
      const args=m[2].split(", ").map(s=>{const a=s.match(re("i64 ("+arg+")"));if(!a)fail("argument type");return get(a[1]);});
      def(m[1],["call",...args]);trace.push(["call",...args]);
     }else if((m=line.match(ret))){if(i!==b.length-1)fail("return placement");result=get(m[1]);break;}
     else fail("unsupported instruction: "+line);
    }
    if(result)break;if(!successor)fail("missing successor");label=successor;
   }
   if(!result||seen.size!==map.size)fail("unvalidated control flow");return {result,trace,slots};
  }
  const guestResult=interpret(blocks(guest,[],"(?:internal |dso_local )?"),false);
  const helperResult=interpret(blocks(helper,params,"(?:internal |private )"),true);
  const localSlot=n=>"%"+n+".stack.owned";
  const term=e=>e[0]==="read"?V(localSlot(e[1])):e[0]==="lit"||e[0]==="param"?e:O(e[0],term(e[1]),term(e[2]));
  function expressionTrace(e,out,readSlot){
   if(e[0]==="lit")return;
   if(e[0]==="read"||e[0]==="param"){out.push(["load",readSlot(e[1])]);return;}
   expressionTrace(e[1],out,readSlot);expressionTrace(e[2],out,readSlot);out.push(["op",term(e)]);
  }
  const gt=[];
  for(const [n,e] of f.locals){expressionTrace(e,gt,localSlot);const slot=localSlot(n);gt.push(["alloc",slot],["start",slot],["store",slot,term(e)]);}
  for(const n of f.captures)gt.push(["load",localSlot(n)]);
  for(const e of f.args)expressionTrace(e,gt,localSlot);
  const call=["call",...f.captures.map(n=>V(localSlot(n))),...f.args.map(term)];gt.push(call);
  for(const [n] of [...f.locals].reverse())gt.push(["end",localSlot(n)]);
  if(!eq(gt,guestResult.trace)||!eq(call,guestResult.result))fail("guest capture provenance/evaluation/return mismatch");
  const hs=n=>"%"+n+".slot",ht=[];
  for(const p of params)ht.push(["alloc",hs(p)],["store",hs(p),P(p)]);
  expressionTrace(f.result,ht,hs);
  if(!eq(ht,helperResult.trace)||!eq(f.result,helperResult.result))fail("helper parameter/body mismatch");
  return {ok:true,fixture:key,guestEvents:gt.length,helperEvents:ht.length};
 }
 function selfTest(){
  const ir=`define internal i64 @helper(i64 %offset, i64 %x) {
entry:
 %offset.slot = alloca i64, align 8
 store i64 %offset, ptr %offset.slot, align 8
 %x.slot = alloca i64, align 8
 store i64 %x, ptr %x.slot, align 8
 %xv = load i64, ptr %x.slot, align 8
 %ov = load i64, ptr %offset.slot, align 8
 %p = call { i64, i1 } @llvm.sadd.with.overflow.i64(i64 %xv, i64 %ov)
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
 %offset.stack.owned = alloca i64, align 8
 call void @llvm.lifetime.start.p0(i64 8, ptr %offset.stack.owned)
 store i64 10, ptr %offset.stack.owned, align 8
 %capture = load i64, ptr %offset.stack.owned, align 8
 %r = call i64 @helper(i64 %capture, i64 32)
 call void @llvm.lifetime.end.p0(i64 8, ptr %offset.stack.owned)
 ret i64 %r
}`;
  const accepted=validate(ir,"offset","helper","guest");
  const mutations=[
   ["wrong-init",ir.replace("store i64 10","store i64 11")],
   ["wrong-capture",ir.replace("i64 %capture, i64 32","i64 10, i64 32")],
   ["swap",ir.replace("i64 %capture, i64 32","i64 32, i64 %capture")],
   ["early-end",ir.replace(" %capture = load"," call void @llvm.lifetime.end.p0(i64 8, ptr %offset.stack.owned)\n %capture = load")],
   ["no-init",ir.replace(" store i64 10, ptr %offset.stack.owned, align 8\n","")],
   ["write-after-init",ir.replace(" %capture = load"," store i64 10, ptr %offset.stack.owned, align 8\n %capture = load")],
   ["wrong-slot",ir.replace("load i64, ptr %offset.slot","load i64, ptr %x.slot")],
   ["wrong-overflow",ir.replace("br i1 %o","br i1 %v")],
   ["wrong-trap",ir.replace("call void @llvm.trap()","call void @other()")],
   ["lost-return",ir.replace("ret i64 %r","ret i64 42")],
   ["missing-end",ir.replace(" call void @llvm.lifetime.end.p0(i64 8, ptr %offset.stack.owned)\n","")],
   ["extra-call",ir.replace(" ret i64 %r"," call void @extra()\n ret i64 %r")]
  ];
  const rejected=mutations.map(([name,code])=>{try{validate(code,"offset","helper","guest");return {name,ok:false}}catch(e){return {name,ok:true,reason:e.message}}});
  // Generate well-formed reference instruction shapes for every declared
  // fixture, independently of the parser/validator trace implementation.
  // Actual compiler output must still pass the same gate.
  function referenceModule(f) {
   function emit(name,parameters,helperMode) {
    const lines=["define "+(helperMode?"internal ":"")+"i64 @"+name+"("+parameters.map(p=>"i64 %"+p).join(", ")+") {","entry:"];
    let serial=0;
    const next=()=>"%v"+serial++;
    const emitLine=x=>lines.push(" "+x);
    const address=n=>"%"+n+(helperMode?".slot":".stack.owned");
    const read=n=>{const v=next();emitLine(v+" = load i64, ptr "+address(n)+", align 8");return v;};
    const evalExpr=e=>{
     if(e[0]==="lit")return e[1];
     if(e[0]==="read"||e[0]==="param")return read(e[1]);
     const left=evalExpr(e[1]),right=evalExpr(e[2]),p=next(),v=next(),o=next(),tag=serial;
     emitLine(p+" = call { i64, i1 } @llvm.s"+e[0]+".with.overflow.i64(i64 "+left+", i64 "+right+")");
     emitLine(v+" = extractvalue { i64, i1 } "+p+", 0");
     emitLine(o+" = extractvalue { i64, i1 } "+p+", 1");
     emitLine("br i1 "+o+", label %trap"+tag+", label %ok"+tag);
     lines.push("trap"+tag+":"," call void @llvm.trap()"," unreachable","ok"+tag+":");
     return v;
    };
    if(helperMode){
     for(const n of parameters){emitLine(address(n)+" = alloca i64, align 8");emitLine("store i64 %"+n+", ptr "+address(n)+", align 8");}
     emitLine("ret i64 "+evalExpr(f.result));
    }else{
     for(const [n,e] of f.locals){const v=evalExpr(e);emitLine(address(n)+" = alloca i64, align 8");emitLine("call void @llvm.lifetime.start.p0(i64 8, ptr "+address(n)+")");emitLine("store i64 "+v+", ptr "+address(n)+", align 8");}
     const args=[...f.captures.map(read),...f.args.map(evalExpr)],v=next();
     emitLine(v+" = call i64 @helper("+args.map(a=>"i64 "+a).join(", ")+")");
     for(const [n] of [...f.locals].reverse())emitLine("call void @llvm.lifetime.end.p0(i64 8, ptr "+address(n)+")");
     emitLine("ret i64 "+v);
    }
    lines.push("}");return lines.join("\n");
   }
   return emit("helper",[...f.captures,...f.params],true)+"\n"+emit("guest",[],false);
  }
  const allFixtures=Object.entries(fixtures).map(([key,f])=>validate(referenceModule(f),key,"helper","guest"));
  if(rejected.some(x=>!x.ok))fail("escaped mutation");return {accepted,allFixtures,rejected};
 }
 return {validate,selfTest};
})();
if(process.argv.length===2) console.log(JSON.stringify(api.selfTest(),null,2));
else if(process.argv.length===5) console.log(JSON.stringify(api.validate(readFileSync(process.argv[2],'utf8'),process.argv[3],process.argv[4])));
else throw Error('usage: node verifier.mjs [module.ll fixture-id helper-symbol]');
