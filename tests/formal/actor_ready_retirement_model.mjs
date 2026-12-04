// Bounded specification model for #787 forward-port. Not a C/C++ implementation proof.
// Run: node tests/formal/actor_ready_retirement_model.mjs
function checkModel(mutant = "none") {
  // One recycled address, two nonreusable actor incarnations, two host observers.
  // Every transition abstracts one operation protected by the group mutex.
  const init = {id:0,next:1,phase:"empty",ctor:false,stop:false,claim:false,done:false,pins:[0,0]};
  const queue = [{s:init,trace:[]}], seen = new Set([JSON.stringify(init)]);
  let transitions = 0, recycled = false, readyObserved = false, cancelledObserved = false;
  function edges(s) {
    const out=[];
    function add(label,patch={},bad=""){out.push({label,s:{...s,...patch},bad});}
    if(s.phase==="empty" && s.next<=2) add("spawn "+s.next,{id:s.next,next:s.next+1,phase:"pending",ctor:false,stop:false,claim:false,done:false});
    if(s.phase==="pending"&&!s.stop) add("begin constructor",{phase:"initializing"});
    if(s.phase==="initializing"&&!s.ctor&&!s.stop) add("constructor returned",{ctor:true});
    if(s.phase==="initializing"&&!s.stop&&(s.ctor||mutant==="early-ready")) add("publish READY",{phase:"ready"},s.ctor?"":"READY before constructor return");
    if(s.phase!=="empty"&&!s.stop) add("request STOP",{stop:true,phase:s.phase==="ready"?"ready":"cancelled"});
    if(s.stop&&!s.claim&&s.phase!=="empty") add("claim join",{claim:true});
    if(s.claim&&mutant==="double-join") add("second join claim",{},"duplicate physical join");
    if(s.stop&&!s.done&&s.phase!=="empty") add("physical DONE",{done:true});
    for(let i=0;i<2;i++){
      if(!s.pins[i]&&s.phase!=="empty"&&(!s.claim||mutant==="late-pin")){
        for(let presented=1;presented<s.next;presented++){
          if(presented===s.id||mutant==="address-only"){
            const pins=[...s.pins];pins[i]=presented;
            add("observer "+i+" admits id "+presented,{pins},presented!==s.id?"stale incarnation admitted":s.claim?"observer admitted after join claim":"");
          }
        }
      }
      if(s.pins[i]&&(s.phase==="ready"||s.phase==="cancelled")){
        const pins=[...s.pins];pins[i]=0;
        add("observer "+i+" returns "+s.phase,{pins},s.pins[i]!==s.id?"observer reads different incarnation":s.phase==="ready"&&!s.ctor?"false READY":"");
      }
    }
    if(s.claim&&s.done&&s.phase!=="empty"&&(s.pins.every(x=>x===0)||mutant==="no-drain"))
      add("retire "+s.id,{id:0,phase:"empty",ctor:false,stop:false,claim:false,done:false},s.pins.some(Boolean)?"physical retirement with live observers":"");
    return out;
  }
  for(let j=0;j<queue.length;j++){
    const {s,trace}=queue[j];
    if(s.id===2) recycled=true;
    for(const e of edges(s)){
      transitions++;
      const t=[...trace,e.label];
      if(e.bad)return {mutant,states:seen.size,transitions,violation:e.bad,trace:t};
      if(e.label.endsWith("returns ready"))readyObserved=true;
      if(e.label.endsWith("returns cancelled"))cancelledObserved=true;
      const k=JSON.stringify(e.s);
      if(!seen.has(k)){seen.add(k);queue.push({s:e.s,trace:t});}
    }
  }
  return {mutant,states:seen.size,transitions,violation:null,recycled,readyObserved,cancelledObserved};
}
function run() {
  const results=["none","address-only","no-drain","late-pin","early-ready","double-join"].map(checkModel);
  if(results[0].violation||!results[0].recycled||!results[0].readyObserved||!results[0].cancelledObserved||results.slice(1).some(r=>!r.violation))throw Error("model or mutation coverage failed");
  return results;
}
console.log(JSON.stringify(run(), null, 2));
