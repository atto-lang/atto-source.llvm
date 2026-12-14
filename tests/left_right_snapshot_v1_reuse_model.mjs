// Bounded SC abstraction of candidate #1741 with repeated slot reuse and late arrivals.
// Full-value copies are abstract; not a proof of C++ refinement or liveness.
function explore(n, reads, writes, mutant="none") {
  const initial={active:0,version:0,rep:[0,0],gate:-1,phase:0,pending:false,old:0,cursor:0,watch:false,observed:0,done:[0,0],r:Array.from({length:n},()=>[0,0,-1,-1])};
  const key=JSON.stringify, q=[{s:initial,parent:-1,op:"start"}],seen=new Set([key(initial)]);
  let edges=0,reused=0,late=0,complete=0,wait=0;
  for(let k=0;k<q.length;k++){
    const s=q[k].s, next=[];
    const add=(op,fn)=>{const t=JSON.parse(key(s));fn(t);next.push([op,t]);};
    for(let i=0;i<n;i++){
      const [ticket,phase,side]=s.r[i];
      if(phase===0&&ticket<2*reads)add("announce "+i,t=>{t.r[i][0]++;t.r[i][1]=1;});
      if(phase===1)add("select "+i,t=>{t.r[i][1]=2;t.r[i][2]=t.active;t.r[i][3]=t.version;});
      if(phase===0&&ticket<2*reads&&mutant==="late_announce")add("unannounced select "+i,t=>{t.r[i][1]=2;t.r[i][2]=t.active;t.r[i][3]=t.version;});
      if(phase===2)add("retire "+i,t=>{t.r[i][0]+=ticket%2===1?1:2;t.r[i][1]=0;t.r[i][2]=-1;t.r[i][3]=-1;});
    }
    for(let w=0;w<2;w++)if(s.gate===-1&&s.done[w]<writes&&(!s.pending||mutant==="ignore_pending"))add("admit "+w,t=>{t.gate=w;t.phase=1;});
    if(s.gate>=0&&s.gate<2&&s.phase===1)add("prepare",t=>{t.old=t.active;t.rep[1-t.active]=t.version+1;t.pending=true;t.cursor=0;t.watch=false;t.phase=2;});
    if(s.phase===2)add("flip",t=>{t.active=1-t.active;t.version++;t.done[t.gate]++;t.phase=3;});
    if(s.phase===3||s.phase===5)add("release gate",t=>{t.gate=-1;t.phase=0;});
    if(s.gate===-1&&s.pending)add("helper",t=>{t.gate=2;t.phase=4;});
    if(s.gate===2&&s.phase===4){
      if(s.cursor===n)add("repair",t=>{t.rep[t.old]=t.rep[1-t.old];t.pending=false;t.phase=5;});
      else if(!s.watch)add("observe",t=>{t.observed=t.r[t.cursor][0];t.watch=true;});
      else if(s.observed%2===0||s.observed!==s.r[s.cursor][0]||mutant==="skip_wait")add("advance",t=>{t.cursor++;t.watch=false;});
      else add("waiting",t=>{t.gate=-1;t.phase=0;});
    }
    if(!s.pending&&s.gate===-1&&s.done.every(x=>x===writes)&&s.r.every(r=>r[0]===2*reads&&r[1]===0))complete++;
    for(const [op,t] of next){
      edges++;if(op.startsWith("announce")){const i=Number(op.split(" ")[1]);if(s.r[i][0]>0)reused++;if(s.pending)late++;}
      if(op==="waiting")wait++;
      let bad=null;
      if(op.startsWith("admit")&&s.pending)bad="admitted before repair";
      if(t.rep[t.active]!==t.version)bad="wrong published snapshot";
      if(!t.pending&&t.gate===-1&&t.rep[0]!==t.rep[1])bad="idle replicas disagree";
      if(t.r.some(r=>r[1]===2&&t.rep[r[2]]!==r[3]))bad="live read overwritten";
      if(bad){const trace=[op];for(let j=k;j>=0;j=q[j].parent)trace.push(q[j].op);return {n,reads,writes,mutant,states:q.length,edges,bad,trace:trace.reverse()};}
      const id=key(t);if(!seen.has(id)){seen.add(id);q.push({s:t,parent:k,op});if(q.length>200000)throw Error("state bound");}
    }
  }
  return {n,reads,writes,mutant,states:q.length,edges,reused,late,complete,wait};
}
function verify(){
 const results=[[1,3,2],[2,2,1],[1,2,1]].map(x=>explore(...x));
 for(const r of results)if(r.bad||!r.reused||!r.late||!r.complete||!r.wait)throw Error(JSON.stringify(r));
 for(const m of ["late_announce","ignore_pending","skip_wait"]){const r=explore(1,2,1,m);if(!r.bad)throw Error("mutation survived "+m);results.push(r);}
 return results;
}
console.log(JSON.stringify(verify(),null,2));
