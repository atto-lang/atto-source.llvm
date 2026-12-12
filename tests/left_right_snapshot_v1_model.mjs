// Bounded sequentially consistent protocol abstraction: one reader lease per slot,
// two publishers and a trusted repair helper, abstract full-value copies.
// Does not prove C++ refinement, memory ordering, scheduler integration or fairness.
function explore(N,limit,mutant="none"){
 const initial={a:0,v:0,rep:[0,0],owner:-1,op:0,pending:false,old:0,cursor:0,watch:false,obs:-1,done:[0,0],r:Array.from({length:N},()=>[0,-1,-1])};
 const nodes=[{s:initial,p:-1,op:"start"}],seen=new Set([JSON.stringify(initial)]);let edges=0,helpers=0,conflicts=0,completed=0;
 for(let k=0;k<nodes.length;k++){
  const s=nodes[k].s,next=[];const add=(op,f)=>{const t=JSON.parse(JSON.stringify(s));f(t);next.push([op,t]);};
  for(let i=0;i<N;i++){
   const [ticket,side]=s.r[i];
   if(ticket===0)add("announce "+i,t=>{t.r[i]=[1,-1,-1];});
   if(ticket===1&&side===-1)add("read side "+i,t=>{t.r[i][1]=t.a;t.r[i][2]=t.rep[t.a];});
   if(side>=0)add("retire "+i,t=>{t.r[i]=[2,-1,-1];});
  }
  for(let w=0;w<2;w++){
   if(s.owner===-1&&s.done[w]<limit&&(!s.pending||mutant==="ignore_pending"))add("acquire publish "+w,t=>{t.owner=w;t.op=1;});
   if(s.owner!==-1&&s.owner!==w)add("busy publisher "+w,t=>{if(mutant==="steal_gate")t.owner=w;});
  }
  if(s.owner>=0&&s.owner<2&&s.op===1)add("prepare",t=>{t.old=t.a;t.rep[1-t.a]=t.v+1;t.cursor=0;t.watch=false;t.pending=true;t.op=2;});
  if(s.owner>=0&&s.owner<2&&s.op===2)add("flip",t=>{t.a=1-t.a;t.v++;t.done[t.owner]++;t.op=3;});
  if(s.op===3)add("release publisher",t=>{t.owner=-1;t.op=0;});
  if(s.owner===-1&&s.pending)add("acquire helper",t=>{t.owner=2;t.op=4;});
  if(s.owner===2&&s.op===4){
   if(s.cursor===N)add("repair",t=>{t.rep[t.old]=t.rep[1-t.old];t.pending=false;t.op=5;});
   else if(!s.watch)add("observe "+s.cursor,t=>{t.obs=t.r[t.cursor][0];t.watch=true;});
   else if(s.obs%2===0||s.obs!==s.r[s.cursor][0]||mutant==="skip_wait")add("advance",t=>{t.cursor++;t.watch=false;});
   else add("return waiting",t=>{t.owner=-1;t.op=0;});
  }
  if(s.op===5)add("release helper",t=>{t.owner=-1;t.op=0;});
  if(!s.pending&&s.owner===-1&&s.done.every(x=>x===limit))completed++;
  for(const [op,t] of next){
   edges++;if(op==="acquire helper")helpers++;if(op.startsWith("busy"))conflicts++;
   let bad=null;
   if(s.owner!==-1&&t.owner!==-1&&s.owner!==t.owner)bad="writer gate stolen";
   if(op.startsWith("acquire publish")&&s.pending)bad="publication admitted before replica repair";
   if(t.rep[t.a]!==t.v)bad="active replica changed without publication";
   if(t.owner===-1&&!t.pending&&t.rep[0]!==t.rep[1])bad="idle replicas disagree";
   if(t.r.some(([ticket,side,value])=>side>=0&&t.rep[side]!==value))bad="live snapshot changed";
   if(bad){const trace=[op];for(let j=k;j>=0;j=nodes[j].p)trace.push(nodes[j].op);return {N,limit,mutant,states:nodes.length,edges,bad,trace:trace.reverse()};}
   const key=JSON.stringify(t);if(!seen.has(key)){seen.add(key);nodes.push({s:t,p:k,op});if(nodes.length>250000)throw Error("bound");}
  }
 }
 return {N,limit,mutant,states:nodes.length,edges,helpers,conflicts,completed};
}
function run(){const r=[[1,1],[2,1],[1,2]].map(a=>explore(...a));for(const x of r)if(x.bad||!x.helpers||!x.conflicts||!x.completed)throw Error(JSON.stringify(x));for(const m of ["ignore_pending","steal_gate","skip_wait"]){const x=explore(1,1,m);if(!x.bad)throw Error("mutant survived "+m);r.push(x);}return r;}
console.log(JSON.stringify(run(),null,2));
