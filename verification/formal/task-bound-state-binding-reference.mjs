// Abstract three-task queue/binding lifecycle. Not implementation refinement.
function verify(){
 const initial={slots:[0,0,0],mode:[0,0,0],binding:[false,false,false],queue:[],closed:false,exhausted:false};
 const actions=[["seal",0],["exhaust",0]];
 for(let i=0;i<3;i++) for(const k of ["read","write","start","end","release"])actions.push([k,i]);
 function transition(s,[k,i],mutant=""){
  const n={...s,slots:[...s.slots],mode:[...s.mode],binding:[...s.binding],queue:[...s.queue]};
  const clear=(j,fail=false)=>{n.slots[j]=0;n.mode[j]=0;if(!(fail&&mutant==="leakedFailure"))n.binding[j]=false;};
  const active=()=>n.slots.map((x,j)=>x>=2?j:-1).filter(x=>x>=0);
  function promote(){
   if(n.closed||n.exhausted)return;
   while(n.queue.length){
    const j=n.queue[0],a=active();
    if(a.some(x=>n.mode[x]===2)||n.mode[j]===2&&a.length)return;
    n.queue.shift();n.slots[j]=2;
   }
  }
  if(k==="seal"){
   n.closed=true;n.queue=[];
   for(let j=0;j<3;j++)if(n.slots[j]===1||n.slots[j]===2||mutant==="revokeRunning"&&n.slots[j]===3)clear(j);
  }else if(k==="exhaust"){
   // Abstract terminal promotion failure, only when a queued writer is eligible.
   if(!n.closed&&!n.exhausted&&!active().length&&n.queue.length&&n.mode[n.queue[0]]===2){
    n.exhausted=true;for(const j of n.queue)clear(j,true);n.queue=[];
   }
  }else if(k==="read"||k==="write"){
   if(!n.closed&&!n.exhausted&&n.slots[i]===0){
    n.mode[i]=k==="read"?1:2;n.binding[i]=true;n.slots[i]=1;n.queue.push(i);promote();
   }
  }else if(k==="start"&&!n.closed&&n.slots[i]===2)n.slots[i]=3;
  else if(k==="end"&&n.slots[i]===3)n.slots[i]=2;
  else if(k==="release"&&(n.slots[i]===1||n.slots[i]===2||mutant==="releaseRunning"&&n.slots[i]===3)){
   if(n.slots[i]===1)n.queue=n.queue.filter(x=>x!==i);
   clear(i);
   if(mutant==="skipPromotion"){} else if(!n.closed&&!n.exhausted&&!active().length&&n.queue.length&&n.mode[n.queue[0]]===2){
    // Branch nondeterminism via an explicit action would be redundant: use
    // a separate action below to choose terminal exhaustion vs promotion.
    // Here normal promotion is always taken.
    promote();
   }else promote();
  }
  return n;
 }
 // Actual promotion exhaustion is a nondeterministic outcome of a release.
 function successors(s,a,m){
  const n=transition(s,a,m),out=[n];const [k,i]=a;
  if(k==="release"&&s.slots[i]===2&&!s.closed&&!s.exhausted){
   const active=s.slots.filter(x=>x>=2).length;
   if(active===1&&s.queue.length&&s.mode[s.queue[0]]===2){
    const q={...s,slots:[...s.slots],mode:[...s.mode],binding:[...s.binding],queue:[],exhausted:true};
    q.slots[i]=0;q.mode[i]=0;q.binding[i]=false;
    for(const j of s.queue){q.slots[j]=0;q.mode[j]=0;if(m!=="leakedFailure")q.binding[j]=false;}
    out.push(q);
   }
  }return out;
 }
 function invariant(s,a,n){
  const active=n.slots.map((x,i)=>x>=2?i:-1).filter(x=>x>=0);
  if(active.some(i=>n.mode[i]===2)&&active.length!==1)return "writer exclusion";
  if(n.slots.some((x,i)=>(x!==0)!==n.binding[i]))return "binding/ticket bijection";
  if(n.slots.some((x,i)=>(x===1)!==n.queue.includes(i)))return "queue bijection";
  if(n.closed&&n.queue.length)return "sealed queue";
  if(n.exhausted&&n.queue.length)return "exhausted queue";
  if(s.closed&&!n.closed)return "STOP monotonicity";
  if(s.slots.some((x,i)=>x===3&&n.slots[i]!==3&&!(a[0]==="end"&&a[1]===i)))return "running ticket revoked before end";
  if(!n.closed&&!n.exhausted&&n.queue.length&&!active.length)return "stranded eligible waiter";
  return "";
 }
 function explore(m=""){
  const queue=[{s:initial,trace:[]}],seen=new Set([JSON.stringify(initial)]);let transitions=0,exhaustions=0;
  for(let at=0;at<queue.length;at++){
   const {s,trace}=queue[at];for(const a of actions)for(const n of successors(s,a,m)){
    transitions++;if(!s.exhausted&&n.exhausted)exhaustions++;
    const why=invariant(s,a,n);if(why)return {why,trace:[...trace,a]};
    const key=JSON.stringify(n);if(!seen.has(key)){seen.add(key);queue.push({s:n,trace:[...trace,a]});}
   }
  }return {states:seen.size,transitions,exhaustions};
 }
 const ref=explore();if(ref.why||!ref.exhaustions)throw Error(JSON.stringify(ref));
 const mutants={};for(const m of ["leakedFailure","releaseRunning","revokeRunning","skipPromotion"]){mutants[m]=explore(m);if(!mutants[m].why)throw Error("undetected "+m);}
 return {ref,mutants};
}
console.log(JSON.stringify(verify()));
