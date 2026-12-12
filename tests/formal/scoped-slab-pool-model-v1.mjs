// MODEL_ONLY: two slots, three nonzero generations, trusted single scheduler.
// Finite abstract admission model, not actual C++ or physical retirement proof.
function run(){
 const cap=3, slots=2;const init={g:[0,0],live:[0,0],free:[1,0]};
 const key=s=>JSON.stringify(s);
 const actions=[{kind:"acquire"}];for(let i=0;i<slots;i++)for(let gen=0;gen<=cap;gen++)for(let issuer=0;issuer<2;issuer++)actions.push({kind:"release",i,gen,issuer});
 function transition(s,a,mut){
  const n=JSON.parse(key(s));
  if(a.kind==="acquire"){
   if(!n.free.length)return [false,s];
   const i=n.free.pop();
   if(n.live[i]||n.g[i]===cap)return [false,s];
   n.g[i]++;n.live[i]=1;return [true,n];
  }
  if((mut!=="foreign"&&a.issuer!==0)||!n.live[a.i]||(mut!=="stale"&&n.g[a.i]!==a.gen))return [false,s];
  n.live[a.i]=0;if(n.g[a.i]<cap||mut==="exhaust")n.free.push(a.i);return [true,n];
 }
 function scan(mut){
  const seen=new Map([[key(init),init]]),queue=[init];let edges=0,ok=0,deny=0;
  for(let pos=0;pos<queue.length;pos++)for(const a of actions){
   const s=queue[pos],[yes,n]=transition(s,a,mut);edges++;
   const expected=a.kind==="acquire"?s.free.length>0:a.issuer===0&&s.live[a.i]===1&&a.gen===s.g[a.i];
   const bad= yes!==expected?"admission":!yes&&key(n)!==key(s)?"denial changed state":new Set(n.free).size!==n.free.length?"duplicate free":n.free.some(i=>n.live[i]||n.g[i]===cap)?"live or exhausted free":null;
   if(bad)return {bad,action:a,state:s,edges};
   if(yes)ok++;else deny++;
   if(!seen.has(key(n))){seen.set(key(n),n);queue.push(n);}
  }
  return {states:seen.size,edges,accepted:ok,denied:deny};
 }
 const baseline=scan("");if(baseline.bad)throw Error(baseline.bad);
 const controls={};for(const m of ["foreign","stale","exhaust"]){controls[m]=scan(m);if(!controls[m].bad)throw Error(m+" survived");}
 return {baseline,controls};
}
console.log(JSON.stringify(run()));
