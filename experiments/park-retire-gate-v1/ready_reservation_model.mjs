// Finite abstract model, not weak-memory or production proof.
function verify(){
 const run=(N,L,mutant="")=>{
 const init={slots:Array.from({length:N},()=>({serial:0,live:false,r:false,o:0})),q:[],sealed:false};
 const key=s=>JSON.stringify(s);
 const copy=s=>JSON.parse(key(s));
 const queue=(s,i)=>{const x=s.slots[i];if((x.r||mutant==="early")&&x.o&&(!s.q.includes(i)||mutant==="double"))s.q.push(i);};
 const transitions=s=>{
  let edges=[];const add=(name,f)=>{const t=copy(s);f(t);edges.push([name,t]);};
  if(!s.sealed)add("seal",t=>t.sealed=true);
  for(let i=0;i<N;i++){
   const x=s.slots[i];
   if(!s.sealed&&!x.live&&x.serial<L)add("reserve "+i,t=>{const y=t.slots[i];y.serial++;y.live=true;y.r=false;y.o=0;});
   if(x.live){
    if(!x.r)add("retire "+i,t=>{t.slots[i].r=true;if(mutant!=="miss")queue(t,i);});
    if(!x.o)for(const o of [1,2,3])add("complete "+i+" "+o,t=>{t.slots[i].o=o;queue(t,i);if(mutant==="release")t.slots[i].live=false;});
    if(mutant==="double"&&x.r&&x.o)add("duplicate "+i,t=>queue(t,i));
   }
  }
  if(s.q.length)add("dispatch",t=>{const i=t.q.shift(),x=t.slots[i];x.live=false;x.r=false;x.o=0;if(mutant==="aba")x.serial=0;});
  return edges;
 };
 const invariant=s=>{
  if(s.q.length>N||new Set(s.q).size!==s.q.length)return "queue capacity/uniqueness";
  if(s.q.length>s.slots.filter(x=>x.live).length)return "unbacked queue credit";
  for(let i=0;i<N;i++){
   const x=s.slots[i],queued=s.q.includes(i);
   if(queued!==Boolean(x.live&&x.r&&x.o))return "ready iff live, retired, settled";
   if(!x.live&&(x.r||x.o))return "released slot retains outstanding operation";
  }
  return null;
 };
 let seen=new Set([key(init)]),todo=[[init,[]]],count=0;
 for(let k=0;k<todo.length;k++){
  const [s,trace]=todo[k],err=invariant(s);if(err)return {error:err,trace,states:seen.size,transitions:count};
  for(const [op,t] of transitions(s)){
   count++;
   if(t.slots.some((x,i)=>x.serial<s.slots[i].serial))return {error:"serial monotonicity",trace:[...trace,op],states:seen.size,transitions:count};
   const z=key(t);if(!seen.has(z)){seen.add(z);todo.push([t,[...trace,op]]);}
  }
 }
 return {states:seen.size,transitions:count};
 };
 const profiles=[];for(const n of [1,2,3])for(const l of [1,2]){const r=run(n,l);if(r.error)throw Error(JSON.stringify(r));profiles.push({n,l,...r});}
 const controls=[];for(const mutant of ["early","double","miss","release","aba"]){const r=run(2,2,mutant);if(!r.error)throw Error("undetected "+mutant);controls.push({mutant,...r});}
 return {profiles,controls};
}
console.log(JSON.stringify(verify(), null, 2));
