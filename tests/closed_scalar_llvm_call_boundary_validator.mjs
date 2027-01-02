// Restricted caller/host ABI validator; separate helper validation and LLVM verification required.
import { readFileSync } from 'node:fs';
const api = (function callBoundaryVerifier(){
 const fail=s=>{throw Error(s)};
 const name=/^[A-Za-z0-9$._-]+$/;
 const symbol=s=>{if(!name.test(s))fail("invalid symbol");return "(?:\""+s.replace(/[.*+?^${}()|[\]\\]/g,"\\$&")+"\"|"+s.replace(/[.*+?^${}()|[\]\\]/g,"\\$&")+")";};
 const ssa="%[A-Za-z0-9$._-]+";
 function body(ir,n,type,linkage){
  if(typeof ir!=="string"||ir.length>1000000)fail("IR size");
  const lines=ir.split(/\r?\n/).map(s=>s.replace(/;.*$/,"").trim()).filter(Boolean);
  // Admit only the known scalar linkage and one optional source identity
  // metadata attachment. Arbitrary attributes are not assumed harmless.
  const head=new RegExp("^define "+linkage+type+" @"+symbol(n)+"\\(\\)(?: !atto\\.source\\.routine_id\\.v1 ![0-9]+)? \\{$");
  const starts=lines.map((v,i)=>head.test(v)?i:-1).filter(i=>i>=0);
  if(starts.length!==1)fail("unique scalar definition: "+n);
  const start=starts[0],end=lines.indexOf("}",start+1);
  if(end<0||end-start>16)fail("scalar definition size");
  const b=lines.slice(start+1,end);
  if(b[0]!=="entry:")fail("single explicit entry required");
  return b.slice(1);
 }
 const call=(l,n)=>l?.match(new RegExp("^("+ssa+") = call i64 @"+symbol(n)+"\\(\\)$"));
 function validate(ir,guest,helper){
  if(new Set(["main",guest,helper]).size!==3)fail("distinct identities required");
  const g=body(ir,guest,"i64","(?:internal |dso_local )?");
  if(g.length!==2)fail("guest caller shape");
  const c=call(g[0],helper);
  if(!c||g[1]!=="ret i64 "+c[1])fail("guest must return exact helper result");
  const h=body(ir,"main","i32","(?:dso_local )?").map(x=>x);
  return validateHost(h,guest);
 }
 function validateHost(h,guest){
  if(h.length!==5&&h.length!==6)fail("host caller shape");
  const c=call(h[0],guest);if(!c)fail("host must call exact guest");
  const ids=new Set([c[1]]);
  const define=(m)=>{if(!m||ids.has(m[1]))fail("missing/duplicate SSA definition");ids.add(m[1]);return m[1];};
  let i=1;
  const cmp=h[i++].match(new RegExp("^("+ssa+") = icmp ule i64 ("+ssa+"), 255$"));
  let condition=define(cmp);if(cmp[2]!==c[1])fail("range guard must check full guest result");
  if(h.length===6){
   const and=h[i++].match(new RegExp("^("+ssa+") = and i1 ("+ssa+"), true$"));
   const next=define(and);if(and[2]!==condition)fail("range guard lost");condition=next;
  }
  const trunc=h[i++].match(new RegExp("^("+ssa+") = trunc i64 ("+ssa+") to i32$"));
  const narrowed=define(trunc);if(trunc[2]!==c[1])fail("truncation must use checked guest result");
  const sel=h[i++].match(new RegExp("^("+ssa+") = select i1 ("+ssa+"), i32 ("+ssa+"), i32 1$"));
  const status=define(sel);if(sel[2]!==condition||sel[3]!==narrowed)fail("invalid select operands");
  if(h[i]!=="ret i32 "+status)fail("wrong final process status");
  return {ok:true,guestCalls:1,helperCalls:1,range:[0,255],invalidStatus:1};
 }
 function selfTest(){
  const ir=`define internal i64 @helper() {
entry:
  ret i64 42
}
define internal i64 @guest() {
entry:
  %x = call i64 @helper()
  ret i64 %x
}
define i32 @main() {
entry:
  %v = call i64 @guest()
  %ok = icmp ule i64 %v, 255
  %n = trunc i64 %v to i32
  %status = select i1 %ok, i32 %n, i32 1
  ret i32 %status
}`;
  const withAnd=ir.replace("  %n = trunc","  %ok2 = and i1 %ok, true\n  %n = trunc").replace("select i1 %ok,","select i1 %ok2,");
  const external=ir.replace("define internal i64 @guest()","define i64 @guest() !atto.source.routine_id.v1 !0");
  const positives=[validate(ir,"guest","helper"),validate(withAnd,"guest","helper"),validate(external,"guest","helper")];
  const mutants=[
   ["wrong-target",ir.replace("call i64 @helper()","call i64 @other()")],
   ["unused-return",ir.replace("ret i64 %x","ret i64 42")],
   ["double-call",ir.replace("ret i64 %x","%y = call i64 @helper()\n  ret i64 %x")],
   ["wrong-host-target",ir.replace("call i64 @guest()","call i64 @helper()")],
   ["signed-check",ir.replace("icmp ule","icmp sle")],
   ["wide-status-range",ir.replace("%v, 255","%v, 256")],
   ["wrong-fallback",ir.replace("i32 %n, i32 1","i32 %n, i32 0")],
   ["wrong-return",ir.replace("ret i32 %status","ret i32 %n")],
   ["unchecked-status",ir.replace("select i1 %ok","select i1 true")],
   ["extra-host-call",ir.replace("  %n = trunc","  call void @extra()\n  %n = trunc")],
   ["wrong-guard-and",withAnd.replace("and i1 %ok, true","and i1 %ok, false")]
  ];
  const rejections=mutants.map(([n,s])=>{try{validate(s,"guest","helper");return {n,rejected:false}}catch(e){return {n,rejected:true,why:e.message}}});
  if(rejections.some(r=>!r.rejected))fail("mutation not detected");
  return {positive:positives.length,mutants:rejections.length,rejections};
 }
 return {validate,selfTest};
})();
if (process.argv.length===2) console.log(JSON.stringify(api.selfTest(),null,2));
else if(process.argv.length===5) console.log(JSON.stringify(api.validate(readFileSync(process.argv[2],'utf8'),process.argv[3],process.argv[4])));
else throw Error('usage: node validator.mjs [module.ll guest-symbol helper-symbol]');
