// Narrow textual IR audit of the existing synchronous scalar defer fixture.
// Not a general LLVM verifier, transitive no-heap proof or suspended/recover lowering.
// LLVM opaque-pointer IR; fail closed on unexpected slot references.
import fs from "node:fs";
function audit(ir, expectedSlots=3) {
  const lines=ir.split(/\r?\n/);
  const ident=/%(?:"\$defer_capture_\d+\.arm\.stack"|\$defer_capture_\d+\.arm\.stack)(?![\w.$])/g;
  const slots=new Map();
  for(const line of lines){
    const refs=[...line.matchAll(ident)].map(x=>x[0]);
    if(!refs.length)continue;
    if(refs.length!==1)throw Error("ambiguous capture references: "+line);
    const id=refs[0], str=line.trim();
    if(!slots.has(id))slots.set(id,{alloc:0,store:0,load:0,start:0,end:0});
    const s=slots.get(id);
    // The fixture has straight-line registration and a single cleanup path.
    // This textual order check is not a general control-flow dominance proof.
    const advance=(op,prior)=>{
      if(s[op]!==0||prior&&s[prior]!==1||s.end!==0)throw Error("out-of-order capture "+op+": "+line);
      s[op]++;
    };
    // Only canonical scalar fixture instructions are accepted. Anchor the
    // operand and extent; comments, extra operands, array counts and
    // noncanonical lifetime sizes cannot stand in for an actual slot use.
    // LLVM may conservatively annotate the i64 access as align 4 even
    // though the slot itself is allocated at align 8. Keep the exact
    // operand and the restricted fixture's two supported access alignments.
    const suffix=[4,8].map(n=>", ptr "+id+", align "+n).find(x=>str.endsWith(x));
    const prefix=suffix?str.slice(0,-suffix.length):"";
    if(str===id+" = alloca i64, align 8"){advance("alloc",null);continue;}
    if(/^store i64 (?:-?\d+|%[-\w.$]+|%"[^"\\]+")$/.test(prefix)){advance("store","start");continue;}
    if(/^(?:%[-\w.$]+|%"[^"\\]+") = load i64$/.test(prefix)){advance("load","store");continue;}
    if(str==="call void @llvm.lifetime.start.p0(i64 8, ptr "+id+")"){advance("start","alloc");continue;}
    if(str==="call void @llvm.lifetime.end.p0(i64 8, ptr "+id+")"){advance("end","load");continue;}
    throw Error("unexpected capture use: "+line);
  }
  if(slots.size!==expectedSlots)throw Error("expected "+expectedSlots+" scalar capture slots; got "+slots.size);
  for(const [id,s] of slots)if(s.alloc!==1||s.store!==1||s.load!==1||s.start!==1||s.end!==1)throw Error("capture inventory "+id+" "+JSON.stringify(s));
  return {slots:slots.size};
}
function controls() {
  const valid=[1,2,3].map(i=>{const id=`%"$defer_capture_${i}.arm.stack"`;return `${id} = alloca i64, align 8\ncall void @llvm.lifetime.start.p0(i64 8, ptr ${id})\nstore i64 7, ptr ${id}, align 8\n%v${i} = load i64, ptr ${id}, align 8\ncall void @llvm.lifetime.end.p0(i64 8, ptr ${id})`;}).join("\n");
  audit(valid);
  const fourth=valid.split("\n").slice(0,5).join("\n").replaceAll("$defer_capture_1", "$defer_capture_4").replace("%v1", "%v4");
  audit(valid+"\n"+fourth,4);
  for(const [ir,count] of [[valid,4],[valid+"\n"+fourth,3]]){
    let rejected=false;try{audit(ir,count);}catch{rejected=true;}if(!rejected)throw Error("wrong slot count accepted");
  }
  let denied=0;
  for(const m of [valid.replace("alloca i64","call ptr @malloc(i64 8)"),valid+'\ncall void @escape(ptr %"$defer_capture_1.arm.stack")',valid.replace('store i64 7, ptr %"$defer_capture_1.arm.stack", align 8',''),valid.replace('call void @llvm.lifetime.end.p0(i64 8, ptr %"$defer_capture_2.arm.stack")','')]){
    try{audit(m);}catch{denied++;continue;}throw Error("mutation accepted");
  }
  const rows=valid.split("\n");
  for(const [a,b] of [[1,2],[2,3],[3,4]]){
    const changed=rows.slice();
    [changed[a],changed[b]]=[changed[b],changed[a]];
    try{audit(changed.join("\n"));}catch{denied++;continue;}throw Error("order mutation accepted");
  }
  const slot='%"$defer_capture_1.arm.stack"';
  const bad=[
    valid.replace("alloca i64, align 8","alloca i64, i64 100, align 8"),
    valid.replace("alloca i64, align 8","alloca i64, align 1"),
    valid.replace("lifetime.start.p0(i64 8","lifetime.start.p0(i64 1"),
    valid.replace("lifetime.end.p0(i64 8","lifetime.end.p0(i64 -1"),
    valid.replace("store i64 7, ptr "+slot+", align 8","store i64 7, ptr %other, align 8 ; ptr "+slot+","),
    valid.replace("load i64, ptr "+slot+", align 8","load i64, ptr %other, align 8 ; ptr "+slot+","),
    valid.replace("store i64 7","store i64 ptrtoint (ptr %other to i64)"),
    valid.replace("load i64, ptr "+slot+", align 8","load i64, ptr "+slot+", align 1"),
    valid.replace("store i64 7, ptr "+slot+", align 8","store i64 7, ptr "+slot+", align 8 ; extra"),
  ];
  for(const m of bad){try{audit(m);}catch{denied++;continue;}throw Error("shape mutation accepted");}
  audit(valid.replace("store i64 7","store i64 %arg").replace("%v1 = load",'%"quoted result" = load'));
  // Observed on actual LLVM 18 emitted IR on public carrier run 47367438847.
  audit(valid.replace(/(store i64 .+|= load i64, ptr .+), align 8/g,"$1, align 4"));
  audit(valid.replace("store i64 7, ptr "+slot+", align 8","store i64 %n.read, ptr "+slot+", align 4"));
  for(const n of [0,2,3,16]){
    try{audit(valid.replace("load i64, ptr "+slot+", align 8","load i64, ptr "+slot+", align "+n));}
    catch{denied++;continue;}throw Error("unsupported access alignment accepted");
  }
  if(denied!==20)throw Error("control inventory mismatch");
  return denied;
}
const denied=controls();
if(process.argv[2]==="--self-test"){console.log("DEFER_STACK_IR_CONTROLS_PASS denied="+denied);}
else {if(process.argv.length!==3&&!(process.argv.length===4&&process.argv[3]==="4"))throw Error("expected IR file and optional four-slot count");const result=audit(fs.readFileSync(process.argv[2],"utf8"),process.argv.length===4?4:3);console.log("DEFER_STACK_IR_PASS slots="+result.slots+" controls="+denied);}
