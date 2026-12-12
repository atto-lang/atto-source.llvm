// Bounded abstract reference for independent owner close and atomic domain retirement.
// Trusted host counts, not native allocation, ABI refinement or concurrent memory ordering.
function verify(){
 const assert=(x,m)=>{if(!x)throw Error(m)};
 const clone=s=>JSON.parse(JSON.stringify(s)), key=JSON.stringify;
 const capacities=[4,7], maxReaders=2;
 const actions=[{kind:"begin"},{kind:"retire"}];
 for(let i=0;i<2;i++){
  for(const kind of ["read","write","releaseRead","releaseWrite","close","closeQuiescent"])actions.push({kind,i});
  for(let count=0;count<=3;count++)actions.push({kind:"closeExact",i,count});
 }
 function walk(mutant=""){
  const init={phase:0,owners:capacities.map(n=>({closed:false,r:0,w:false,backing:n,registered:true}))};
  const states=[init],seen=new Set([key(init)]);
  let transitions=0,denials=0;
  const coverage={nonfinal:0,lastClosed:0,openRelease:0,pinnedClose:0,deniedRetirement:0,retired:0,wrongCount:0};
  function step(s,a){
   const t=clone(s),o=t.owners[a.i??0],p=s.owners[a.i??0];
   const count=x=>x.r+Number(x.w);
   const reclaim=(x,last=false)=>{
    if(x.closed&&(count(x)===0||mutant==="earlyFree")){
     if(!(last&&mutant==="lastLeak"))x.backing=0;
    }else if(last&&mutant==="openFree"&&count(x)===0)x.backing=0;
   };
   const seal=x=>{x.closed=true;reclaim(x)};
   let accepted=false;
   if(a.kind==="begin"&&s.phase===0){t.phase=1;accepted=true}
   if(a.kind==="retire"&&s.phase===1){
    if(s.owners.every(x=>count(x)===0)){
     for(const x of t.owners){seal(x);x.registered=false}
     t.phase=2;accepted=true;coverage.retired++;
    }else{
     coverage.deniedRetirement++;
     if(mutant==="partialRetire")for(const x of t.owners){if(count(x))break;seal(x);x.registered=false}
    }
   }
   if(a.kind==="read"&&(!o.closed||mutant==="closedAdmission")&&!o.w&&o.r<maxReaders){o.r++;accepted=true}
   if(a.kind==="write"&&!o.closed&&count(o)===0){o.w=true;accepted=true}
   if(a.kind==="releaseRead"&&o.r){o.r--;reclaim(o,true);accepted=true}
   if(a.kind==="releaseWrite"&&o.w){o.w=false;reclaim(o,true);accepted=true}
   if(a.kind==="close"){seal(o);accepted=true}
   if(a.kind==="closeQuiescent"&&!count(o)){seal(o);accepted=true}
   if(a.kind==="closeExact"){
    if(count(o)===a.count||mutant==="ignoreCount"){seal(o);accepted=true}
    else coverage.wrongCount++;
    if(accepted)assert(count(p)===a.count,"exact close count");
   }
   if(!accepted)assert(key(s)===key(t),"denial atomicity");
   if(accepted&&(a.kind==="read"||a.kind==="write"))assert(!p.closed,"closed admission");
   if(accepted&&a.i!==undefined&&a.kind.startsWith("close")&&count(p))coverage.pinnedClose++;
   if(accepted&&a.kind.startsWith("release")){
    if(p.closed&&count(o))coverage.nonfinal++;
    if(p.closed&&!count(o))coverage.lastClosed++;
    if(!p.closed)coverage.openRelease++;
   }
   assert(t.phase>=s.phase,"domain monotonicity");
   for(let i=0;i<2;i++){
    const x=t.owners[i],old=s.owners[i];
    assert(x.r>=0&&x.r<=maxReaders&&(!x.w||!x.r),"lease exclusion");
    assert(!old.closed||x.closed,"owner monotonicity");
    assert(x.backing===(x.closed&&!count(x)?0:capacities[i]),"backing lifetime");
    if(a.i!==undefined&&i!==a.i)assert(key(x)===key(old),"sibling isolation");
    if(t.phase===2)assert(x.closed&&!count(x)&&!x.registered&&x.backing===0,"retirement quiescence");
   }
   return {t,accepted};
  }
  for(let k=0;k<states.length;k++)for(const a of actions){
   const {t,accepted}=step(states[k],a);transitions++;if(!accepted)denials++;
   const id=key(t);if(!seen.has(id)){seen.add(id);states.push(t);assert(states.length<10000,"state budget")}
  }
  if(!mutant)for(const [name,n] of Object.entries(coverage))assert(n>0,"uncovered "+name);
  return {states:states.length,transitions,denials,coverage};
 }
 const positive=walk(),controls={};
 for(const [m,want] of [["earlyFree","backing lifetime"],["lastLeak","backing lifetime"],["openFree","backing lifetime"],["partialRetire","denial atomicity"],["closedAdmission","closed admission"],["ignoreCount","exact close count"]]){
  let got;try{walk(m)}catch(e){got=e.message}assert(got===want,`${m}: ${got} != ${want}`);controls[m]=got;
 }
 return {scope:"ABSTRACT_TWO_OWNER_BACKING_RETIREMENT_ONLY",positive,controls};
}
console.log(JSON.stringify(verify(), null, 2));
