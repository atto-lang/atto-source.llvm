// Restricted textual LLVM CFG audit for the synchronous scalar defer fixture.
// Overapproximates conditional branches; no general LLVM parser or SSA verifier.
// All fixture captures must initialize and retire on every reachable return.
import fs from "node:fs";
import {cleanupSteps,registration} from "./native-defer-cleanup-node.mjs";
const PLAIN=["alloc","start","store","load","end"];
const REGISTERED=["alloc","start","store","register","link","unlink","load","end"];
function auditCfg(ir,expected=3){
  const capture=/%(?:"\$defer_capture_\d+\.arm\.stack"|\$defer_capture_\d+\.arm\.stack)(?![\w.$])/g;
  const functions=[];let fn=null,block=null;
  for(const raw of ir.split(/\r?\n/)){
    const line=raw.trim();
    if(!line||line.startsWith(";"))continue;
    if(/^define\b/.test(line)){
      if(fn||!line.endsWith("{"))throw Error("unsupported function header");
      fn={blocks:new Map(),name:line};block=null;continue;
    }
    if(!fn)continue;
    if(line==="}"){functions.push(fn);fn=null;block=null;continue;}
    const label=line.match(/^([A-Za-z0-9_.$-]+):(?:\s*;.*)?$/);
    if(label){if(fn.blocks.has(label[1]))throw Error("duplicate block");block=[];fn.blocks.set(label[1],block);continue;}
    if(!block){block=[];fn.blocks.set("$implicit_entry",block);}
    block.push(line);
  }
  if(fn)throw Error("unterminated function");
  let total=0,paths=0,returns=0,states=0;
  for(const fn of functions){
    const slots=new Set();
    for(const lines of fn.blocks.values())for(const line of lines)for(const m of line.matchAll(capture))slots.add(m[0]);
    if(!slots.size)continue;
    total+=slots.size;if(total>expected)throw Error("unexpected capture inventory");
    const ids=[...slots],entry=fn.blocks.keys().next().value;
    const compiled=new Map();
    const body=[...fn.blocks].flatMap(([name,lines])=>lines.map((line,j)=>({name,j,line})));
    const steps=new Map([...cleanupSteps(body.map(x=>x.line),capture.source)].map(([i,s])=>[body[i].name+":"+body[i].j,s]));
    const registered=new Set([...steps.values()].map(s=>s.id)),order=ids.map(id=>registered.has(id)?REGISTERED:PLAIN);
    for(const [name,lines] of fn.blocks){
      const ops=[];let next=null;
      for(let j=0;j<lines.length;j++){
        const line=lines[j],refs=[...line.matchAll(capture)].map(m=>m[0]),step=steps.get(name+":"+j);
        if(step)ops.push([ids.indexOf(step.id),step.op]);
        else if(refs.length){
          if(refs.length!==1)throw Error("ambiguous reference");
          const id=refs[0];let op;
          if(line.startsWith(id+" = alloca i64,")){op="alloc";if(name!==entry)throw Error("non-entry alloca");}
          else if(/^call void @llvm\.lifetime\.start\.p0\(/.test(line)&&line.includes("ptr "+id+")"))op="start";
          else if(/^store i64 .+, ptr /.test(line)&&line.includes("ptr "+id+","))op="store";
          else if(/^\S+ = load i64, ptr /.test(line)&&line.includes("ptr "+id+","))op="load";
          else if(/^call void @llvm\.lifetime\.end\.p0\(/.test(line)&&line.includes("ptr "+id+")"))op="end";
          else throw Error("unexpected capture use "+line);
          ops.push([ids.indexOf(id),op]);
        }
        if(/^(br|ret|switch|indirectbr|invoke|resume|unreachable|callbr|catchswitch|catchret|cleanupret)\b/.test(line)){
          if(j!==lines.length-1)throw Error("nonterminal terminator");
          const u=line.match(/^br label %([A-Za-z0-9_.$-]+)$/);
          const b=line.match(/^br i1 .+, label %([A-Za-z0-9_.$-]+), label %([A-Za-z0-9_.$-]+)$/);
          if(u)next=[u[1]];
          else if(b)next=[b[1],b[2]];
          else if(/^ret\b/.test(line))next=[];
          else throw Error("unsupported terminator "+line);
        }
      }
      if(next===null||next.some(x=>!fn.blocks.has(x)))throw Error("missing or unknown successor");
      compiled.set(name,{ops,next});
    }
    const queue=[[entry,ids.map(()=>0)]],seen=new Set(),visited=new Set();let localReturns=0;
    for(let i=0;i<queue.length;i++){
      const [name,before]=queue[i],key=name+":"+before.join(",");
      if(seen.has(key))continue;
      seen.add(key);visited.add(name);states++;
      if(states>100000)throw Error("state budget exhausted");
      const after=before.slice(),{ops,next}=compiled.get(name);
      for(const [id,op] of ops){if(order[id][after[id]]!==op)throw Error("invalid lifetime path at "+name+" capture "+ids[id]);after[id]++;}
      if(!next.length){if(after.some((x,i)=>x!==order[i].length))throw Error("return with incomplete capture");returns++;localReturns++;}
      for(const successor of next){paths++;queue.push([successor,after.slice()]);}
    }
    if(!localReturns)throw Error("no reachable return");
    for(const [name,b] of compiled)if(!visited.has(name)&&b.ops.length)throw Error("unreachable capture operation");
  }
  if(total!==expected)throw Error("capture count mismatch "+total);
  return {slots:total,states,edges:paths,returns};
}
function controls(){
  const id='%"$defer_capture_1.arm.stack"';
  const allocation=`${id} = alloca i64, align 8`;
  const start=`call void @llvm.lifetime.start.p0(i64 8, ptr ${id})`;
  const store=`store i64 7, ptr ${id}, align 8`;
  const load=`%v = load i64, ptr ${id}, align 8`;
  const end=`call void @llvm.lifetime.end.p0(i64 8, ptr ${id})`;
  const valid=`define i64 @main() {\nentry:\n${allocation}\n${start}\n${store}\nbr i1 %cond, label %left, label %right\nleft:\nbr label %cleanup\nright:\nbr label %cleanup\ncleanup:\n${load}\n${end}\nret i64 42\n}`;
  const report=auditCfg(valid,1);
  if(report.states!==4||report.edges!==4||report.returns!==1)throw Error("valid diamond mismatch");
  const mutants=[
    valid.replace(store+"\n","").replace("left:\n","left:\n"+store+"\n"),
    valid.replace("right:\nbr label %cleanup","right:\nret i64 42"),
    valid.replace("right:\n","right:\n"+end+"\n"),
    valid.replace("right:\nbr label %cleanup","right:\nbr label %entry"),
    valid.replace("right:\nbr label %cleanup","right:\nbr label %missing"),
    valid.replace("cleanup:\n","cleanup:\ncall void @escape(ptr "+id+")\n"),
    valid.replace("ret i64 42\n}","ret i64 42\ndead:\n"+load+"\nret i64 42\n}"),
    valid.replace(start+"\n"+store,store+"\n"+start)
  ];
  let denied=0;
  for(const x of mutants){try{auditCfg(x,1);}catch{denied++;continue;}throw Error("unsafe path accepted");}
  const reg=registration(id,1);
  const linked=valid.replace(store,store+"\n"+reg.link).replace(load,reg.unlink+"\n"+load);
  auditCfg(linked,1);
  for(const x of [
    linked.replace(reg.unlink+"\n",""),
    linked.replace(reg.unlink+"\n","").replace("left:\n","left:\n"+reg.unlink+"\n"),
    linked.replace(reg.unlink+"\n"+load,load+"\n"+reg.unlink),
    linked.replace("i32 0, i32 2","i32 0, i32 1"),
  ]){if(x===linked)throw Error("cleanup mutation changed nothing");try{auditCfg(x,1);}catch{denied++;continue;}throw Error("unsafe cleanup path accepted");}
  if(denied!==12)throw Error("negative inventory");
  return {denied,valid:report};
}
const result=controls();
if(process.argv[2]==="--self-test")console.log("DEFER_CFG_CONTROLS_PASS denied="+result.denied);
else {if(process.argv.length!==3)throw Error("expected IR file");console.log("DEFER_CFG_PASS "+JSON.stringify(auditCfg(fs.readFileSync(process.argv[2],"utf8"))));}
