// Narrow textual IR audit of the existing synchronous scalar defer fixture.
// Not a general LLVM verifier, transitive no-heap proof or suspended/recover lowering.
// LLVM opaque-pointer IR; fail closed on unexpected slot references.
import fs from "node:fs";
function audit(ir) {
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
    if(str.startsWith(id+" = alloca i64,")){s.alloc++;continue;}
    if(/^store i64 .+, ptr /.test(str)&&str.includes("ptr "+id+",")){s.store++;continue;}
    if(/^\S+ = load i64, ptr /.test(str)&&str.includes("ptr "+id+",")){s.load++;continue;}
    if(/^call void @llvm\.lifetime\.start\.p0\(/.test(str)&&str.includes("ptr "+id+")")){s.start++;continue;}
    if(/^call void @llvm\.lifetime\.end\.p0\(/.test(str)&&str.includes("ptr "+id+")")){s.end++;continue;}
    throw Error("unexpected capture use: "+line);
  }
  if(slots.size!==3)throw Error("expected three scalar capture slots; got "+slots.size);
  for(const [id,s] of slots)if(s.alloc!==1||s.store!==1||s.load!==1||s.start!==1||s.end!==1)throw Error("capture inventory "+id+" "+JSON.stringify(s));
  return {slots:slots.size};
}
function controls() {
  const valid=[1,2,3].map(i=>{const id=`%"$defer_capture_${i}.arm.stack"`;return `${id} = alloca i64, align 8\ncall void @llvm.lifetime.start.p0(i64 8, ptr ${id})\nstore i64 7, ptr ${id}, align 8\n%v${i} = load i64, ptr ${id}, align 8\ncall void @llvm.lifetime.end.p0(i64 8, ptr ${id})`;}).join("\n");
  audit(valid);
  let denied=0;
  for(const m of [valid.replace("alloca i64","call ptr @malloc(i64 8)"),valid+'\ncall void @escape(ptr %"$defer_capture_1.arm.stack")',valid.replace('store i64 7, ptr %"$defer_capture_1.arm.stack", align 8',''),valid.replace('call void @llvm.lifetime.end.p0(i64 8, ptr %"$defer_capture_2.arm.stack")','')]){
    try{audit(m);}catch{denied++;continue;}throw Error("mutation accepted");
  }
  if(denied!==4)throw Error("control inventory mismatch");
  return denied;
}
const denied=controls();
if(process.argv[2]==="--self-test"){console.log("DEFER_STACK_IR_CONTROLS_PASS denied="+denied);}
else {if(process.argv.length!==3)throw Error("expected IR file");const result=audit(fs.readFileSync(process.argv[2],"utf8"));console.log("DEFER_STACK_IR_PASS slots="+result.slots+" controls="+denied);}
