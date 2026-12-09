// Abstract level-readiness and partial-write conservation; not C++ equivalence.
// Abstract readiness wakes for any free unit; real POLLOUT thresholds may differ.
// Full charge retained until final success/failure; failed suffix is not delivered.
function verify(){
 function check(cap,len,mutant=""){
  const init={pipe:cap,offset:0,written:0,discarded:0,charge:len,phase:"run",open:true,receipt:0,retired:false,ready:false,dispatched:false};
  const key=s=>JSON.stringify(s),copy=s=>JSON.parse(key(s));
  const publish=s=>{if(s.retired&&s.receipt&&!s.dispatched)s.ready=true;};
  const settle=(s,ok)=>{s.phase="done";s.charge=0;s.discarded=len-s.offset;s.receipt=ok?1:2;publish(s);};
  const wake=s=>{if(s.phase==="wait")s.phase="run";};
  const edges=s=>{
   let e=[];const add=(label,f)=>{let t=copy(s);f(t);e.push([label,t]);};
   if(s.phase==="run"){
    if(!s.open)add("EPIPE",t=>settle(t,mutant==="failure-success"));
    else if(s.pipe===cap)add("EAGAIN",t=>{t.phase=mutant==="split-wait"?"prep":"wait";});
    else for(let k=1;k<=Math.min(cap-s.pipe,len-s.offset);k++)add("write "+k,t=>{
      t.pipe+=k;t.offset+=k;t.written+=k;
      if(t.offset===len)settle(t,true);
      else {if(mutant==="release-partial")t.charge-=k;if(mutant==="reset-offset")t.offset=0;}
    });
   }
   if(s.phase==="prep")add("register wait",t=>{t.phase="wait";});
   if(s.phase==="wait")add("spurious wake",t=>{t.phase="run";});
   if(s.open){
    for(let k=1;k<=s.pipe;k++)add("drain "+k,t=>{t.pipe-=k;if(mutant!=="omit-notify")wake(t);});
    add("close reader",t=>{t.open=false;wake(t);});
   }
   if(!s.retired)add("retire producer",t=>{t.retired=true;publish(t);});
   if(s.ready)add("dispatch",t=>{t.ready=false;t.dispatched=true;});
   return e;
  };
  const invariant=s=>{
   if(s.pipe<0||s.pipe>cap)return "pipe capacity";
   if(s.offset!==s.written||s.offset>len)return "prefix replay or offset mismatch";
   if(s.phase!=="done"&&(s.charge!==len||s.receipt!==0||s.discarded!==0))return "premature charge release";
   if(s.phase==="done"&&(s.charge!==0||s.written+s.discarded!==len||!s.receipt))return "terminal conservation";
   if(s.receipt===1&&s.written!==len)return "false successful delivery";
   if(s.phase==="wait"&&(!s.open||s.pipe<cap))return "missed level readiness";
   if(s.ready!==Boolean(s.receipt&&s.retired&&!s.dispatched))return "publication mismatch";
   if(s.dispatched&&(!s.retired||!s.receipt))return "early dispatch";
   return null;
  };
  const seen=new Set([key(init)]),todo=[[init,[]]];let transitions=0;
  for(let i=0;i<todo.length;i++){
   const [s,trace]=todo[i],error=invariant(s);if(error)return{error,trace,states:seen.size,transitions};
   for(const [op,t]of edges(s)){transitions++;const z=key(t);if(!seen.has(z)){seen.add(z);todo.push([t,[...trace,op]]);}}
  }
  return{states:seen.size,transitions};
 }
 const profiles=[];for(const cap of [1,2,3])for(const len of [1,2,3]){const r=check(cap,len);if(r.error)throw Error(JSON.stringify(r));profiles.push({cap,len,...r});}
 const controls=[];for(const mutant of ["split-wait","omit-notify","release-partial","reset-offset","failure-success"]){const r=check(2,3,mutant);if(!r.error)throw Error("undetected "+mutant);controls.push({mutant,...r});}
 return{profiles,controls};
}
console.log(JSON.stringify(verify(),null,2));
