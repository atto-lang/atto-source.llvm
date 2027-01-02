// MODEL_ONLY: two slots, at most two pins per slot, one charge unit per live block; atomic serialized lifecycle. No generation, native code or liveness proof.
function run(mutation="none"){
 const initial=[1,0,0,0,0,0], queue=[initial], seen=new Set([initial.join(",")]);
 let edges=0, snapshots=0, admitted=0;
 function snapshot(s){
   const [open,p0,n0,p1,n1,charge]=s;
   const live=Number(p0===1)+Number(p1===1),drain=Number(p0===2)+Number(p1===2);
   if(!open&&!live&&!drain)return {phase:"retired",pressure:mutation==="retired-zero"?0:null};
   return {phase:open?"open":"draining",pressure:charge-(mutation==="omit-draining"?drain:0),live,drain};
 }
 for(let at=0;at<queue.length;at++){
  const s=queue[at], [open,p0,n0,p1,n1,charge]=s;
  const live=Number(p0===1)+Number(p1===1),drain=Number(p0===2)+Number(p1===2);
  const v=snapshot(s);snapshots++;
  if(charge!==live+drain || (!open&&live) || [p0,p1].some((p,i)=>p===0&&s[2+2*i]!==0))return {bad:"charge or phase conservation",edges,snapshots};
  if(v.phase==="retired" ? v.pressure!==null : v.pressure!==live+drain)return {bad:"snapshot accounting",edges,snapshots};
  for(const op of ["allocate","acquire","release","destroy","stop","observe"])for(let i=0;i<2;i++){
   edges++; const t=s.slice(), p=1+2*i,n=p+1;
   const reclaim=j=>{t[j]=0;t[j+1]=0;t[5]--;};
   let ok=false;
   if(op==="allocate"&&t[0]&&t[p]===0){t[p]=1;t[5]++;ok=true;}
   if(op==="acquire"&&t[0]&&t[p]===1&&t[n]<2){t[n]++;ok=true;}
   if(op==="release"&&t[n]>0){t[n]--;if(!t[n]&&t[p]===2)reclaim(p);ok=true;}
   if(op==="destroy"&&t[0]&&t[p]===1){t[p]=2;if(!t[n]||mutation==="early-release")reclaim(p);ok=true;}
   if(op==="stop"&&t[0]){t[0]=0;for(const j of [1,3]){if(t[j]===1)t[j]=2;if(t[j]===2&&(!t[j+1]||mutation==="early-release"))reclaim(j);}ok=true;}
   if(op==="observe"){snapshot(t);ok=true;}
   if(ok)admitted++;
   if((op==="destroy"||op==="stop")&&[1,3].some(j=>s[j+1]>0&&(t[j+1]!==s[j+1]||t[j]===0)))return {bad:"pin lost",edges,snapshots};
   if(!ok&&t.join(",")!==s.join(","))return {bad:"denial stutter",edges,snapshots};
   const key=t.join(",");if(!seen.has(key)){seen.add(key);queue.push(t);}
  }
 }
 return {states:seen.size,edges,snapshots,admitted};
}
const baseline=run(), mutations=['retired-zero','omit-draining','early-release'].map(m=>({m,...run(m)}));if(baseline.bad||mutations.some(m=>!m.bad))throw Error('model failure');
console.log('TEMPORAL_MEMORY_MODEL_PASS',JSON.stringify({baseline,mutations}));
