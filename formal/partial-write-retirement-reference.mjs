// Draft standalone bounded reference, not production runtime evidence.
// Run: node formal/partial-write-retirement-reference.mjs
// Scope: test(native): model scatter/gather partial-write buffer retirement.
// Reconcile with existing contracts and connect to real runtime/guest traces before promotion.
const run = function(assert){function step(s,n){if(!Number.isInteger(n)||n<0||n>s.reduce((a,b)=>a+b,0))throw Error("invalid write");let left=n;return s.map(v=>{const used=Math.min(v,left);left-=used;return v-used})}let cases=0;for(let a=1;a<=4;a++)for(let b=1;b<=4;b++)for(let n=0;n<=a+b;n++){const s=step([a,b],n);assert(s[0]+s[1]===a+b-n,"byte conservation");assert(s[0]===0||s[1]===b,"prefix order");assert(s.every(x=>x>=0),"nonnegative");for(let k=0;k<=a+b-n;k++){assert(JSON.stringify(step(s,k))===JSON.stringify(step([a,b],n+k)),"partition independence");cases++}}assert(step([3,2],1)[0]===2,"partial segment must remain retained");assert(step([3,2],1)[0]!==0,"negative control: release on any completion");return {cases}};
console.log(JSON.stringify(run((ok,msg)=>{if(!ok)throw new Error(msg)})));
