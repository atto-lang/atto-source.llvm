// MODEL_ONLY: single slot, two generations, two unique pins per incarnation.
// Scrub acknowledgment is abstract trusted evidence, not implemented by current pool.
// Denials stutter; no scheduler concurrency or raw pointer escape proof.
function verifyLifecycle(){
 const limit=2, pinLimit=2;
 const initial={g:0,phase:"free",issued:0,pins:0,dirty:false};
 const key=s=>JSON.stringify(s);
 const actions=[["acquire",0,0,0]];
 for(const op of ["pin","unpin","close","scrub","release","access"])for(let g=0;g<=limit;g++)for(let issuer=0;issuer<2;issuer++)for(let id=0;id<(op==="unpin"?pinLimit:1);id++)actions.push([op,g,issuer,id]);
 function next(s,a,mut){
  const [op,g,issuer,id]=a,n={...s};
  if(op==="acquire"){
   if(s.phase!=="free"||s.g===limit)return [false,s];
   return [true,{g:s.g+1,phase:"open",issued:0,pins:0,dirty:true}];
  }
  if(issuer!==0||(mut!=="stale"&&g!==s.g)||s.g===0)return [false,s];
  if(op==="pin"){
   if(s.phase!=="open"&&!(mut==="late-pin"&&s.phase==="closing"))return [false,s];
   if(s.issued===pinLimit)return [false,s];
   n.pins|=1<<n.issued;n.issued++;
  }else if(op==="unpin"){
   if(!["open","closing"].includes(s.phase)||(!(s.pins&(1<<id))&&mut!=="duplicate-unpin"))return [false,s];
   n.pins&=~(1<<id);
  }else if(op==="close"){
   if(s.phase!=="open")return [false,s];n.phase="closing";
  }else if(op==="scrub"){
   if(s.phase!=="closing"||(s.pins!==0&&mut!=="scrub-pinned"))return [false,s];
   n.phase="scrubbed";if(mut!=="skip-scrub")n.dirty=false;
  }else if(op==="release"){
   if(s.phase!=="scrubbed"&&!(mut==="early-release"&&s.phase==="closing"))return [false,s];
   n.phase=s.g===limit?"exhausted":"free";
  }else if(op==="access"){
   if(s.phase!=="open")return [false,s];
  }else throw Error("unknown");
  return [true,n];
 }
 function expected(s,[op,g,issuer,id]){
  if(op==="acquire")return s.phase==="free"&&s.g<limit;
  if(issuer!==0||g!==s.g||g===0)return false;
  switch(op){
   case "pin":return s.phase==="open"&&s.issued<pinLimit;
   case "unpin":return ["open","closing"].includes(s.phase)&&!!(s.pins&(1<<id));
   case "close":case "access":return s.phase==="open";
   case "scrub":return s.phase==="closing"&&s.pins===0;
   case "release":return s.phase==="scrubbed";
  }
 }
 function invariant(s){
  if(s.g<0||s.g>limit||s.issued<0||s.issued>pinLimit||s.pins>>s.issued)return "receipt bounds";
  if(["free","scrubbed","exhausted"].includes(s.phase)&&(s.dirty||s.pins))return "premature reclamation";
  if(s.phase==="free"&&s.g===limit)return "generation wrap";
  return null;
 }
 function scan(mut){
  const seen=new Set([key(initial)]),q=[initial];let edges=0,admitted=0,denied=0;
  for(let j=0;j<q.length;j++)for(const a of actions){
   const s=q[j],[ok,n]=next(s,a,mut);edges++;
   const bad=ok!==expected(s,a)?"admission":!ok&&key(n)!==key(s)?"denial stutter":invariant(n);
   if(bad)return {bad,action:a,state:s,edges};
   if(ok)admitted++;else denied++;
   if(!seen.has(key(n))){seen.add(key(n));q.push(n);}
  }
  return {states:seen.size,edges,admitted,denied};
 }
 const baseline=scan("");if(baseline.bad)throw Error(baseline.bad);
 const controls={};for(const m of ["stale","late-pin","duplicate-unpin","scrub-pinned","skip-scrub","early-release"]){controls[m]=scan(m);if(!controls[m].bad)throw Error("surviving "+m);}
 return {baseline,controls};
}
console.log(JSON.stringify(verifyLifecycle()));
