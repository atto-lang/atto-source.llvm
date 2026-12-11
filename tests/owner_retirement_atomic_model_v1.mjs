// Abstract two-owner/two-scope retirement model; not C++ refinement.
function explore(mutant) {
  const initial={phase:0,scopes:0,open:3,registered:3,direct:0,leases:[0,0]};
  const key=s=>JSON.stringify(s);
  const seen=new Set([key(initial)]), queue=[initial];
  let transitions=0, denied=0;
  for(let i=0;i<queue.length;i++){
    const s=queue[i];
    let violation=null;
    function emit(op,change){
      const n=JSON.parse(key(s)); change(n); transitions++;
      if(op==="denied"){denied++;if(key(n)!==key(s))violation="non-atomic denial";}
      if((n.direct&~n.open)!==0||n.leases.some(x=>x!==0&&(x&n.scopes)===0))violation="live lease lost its owner or scope";
      if(n.phase===2&&(n.scopes||n.open||n.registered||n.direct||n.leases.some(Boolean)))violation="premature retirement";
      if(n.phase<s.phase)violation="reactivation";
      const k=key(n);if(!seen.has(k)){seen.add(k);queue.push(n);}
    }
    for(const bit of [1,2]){
      if(s.phase===0&&!(s.scopes&bit))emit("enter",n=>n.scopes|=bit);
      if((s.scopes&bit)&&(!s.leases.includes(bit)||mutant==="exit"))emit("exit",n=>n.scopes&=~bit);
      const owner=bit===1?0:1;
      if((s.open&bit)&&!(s.direct&bit))emit("direct",n=>n.direct|=bit);
      if(s.direct&bit)emit("release-direct",n=>n.direct&=~bit);
      if(s.leases[owner])emit("release-registry",n=>n.leases[owner]=0);
      if(s.phase===0&&(s.open&bit)&&!s.leases[owner])for(const scope of [1,2])if(s.scopes&scope)emit("acquire",n=>n.leases[owner]=scope);
    }
    if(s.phase===0)emit("begin",n=>n.phase=1);
    if(s.phase===1){
      if(mutant==="reactivate")emit("bad-reactivate",n=>n.phase=0);
      const ready=(!s.scopes||mutant==="scope")&&!s.leases.some(Boolean)&&(!s.direct||mutant==="pin");
      if(ready)emit("finish",n=>{n.phase=2;n.open=0;n.registered=0;});
      else emit("denied",n=>{if(mutant==="partial"&&!s.scopes&&!s.leases.some(Boolean)){for(const b of [1,2]){if(s.direct&b)break;n.open&=~b;n.registered&=~b;}}});
    }
    if(violation)return {safe:false,states:seen.size,transitions,denied,violation};
  }
  return {safe:true,states:seen.size,transitions,denied};
}
const results=Object.fromEntries(['none','partial','pin','scope','exit','reactivate'].map(m=>[m,explore(m)]));
console.log(JSON.stringify(results));
if(!results.none.safe||Object.entries(results).some(([m,v])=>m!=='none'&&v.safe))process.exit(1);
