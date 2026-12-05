// Research prototype; NOT normative or guest evidence.
// Alive2 (PLDI 2021), https://doi.org/10.1145/3453483.3454030
// Complement atto-source.llvm#899 and legacy oreslang-source.llvm#727 scalar IR work: a small independent rewrite validator; no LLVM optimization pass enabled.
// Run: node research/2026-12/checked-rewrite-validation.mjs
function test(){
 const assert=(v,m)=>{if(!v)throw Error(m)};
 const check=(n,w)=>{const limit=2**(w-1);if(n< -limit||n>=limit)throw Error("overflow");return n};
 const add=(a,b,w)=>check(a+b,w),mul=(a,b,w)=>check(a*b,w);
 const obs=f=>{try{return ["return",f()]}catch(e){if(e.message!=="overflow")throw e;return ["panic","overflow"]}};
 let cases=0,unsafe=0;for(let w=3;w<=8;w++)for(let x=-(2**(w-1));x<2**(w-1);x++){
  const a=obs(()=>add(mul(x,2,w),mul(x,2,w),w));const b=obs(()=>mul(x,4,w));assert(JSON.stringify(a)===JSON.stringify(b),"bounded doubling rewrite");
  const c=obs(()=>mul(add(x,1,w),0,w));const d=obs(()=>0);if(JSON.stringify(c)!==JSON.stringify(d))unsafe++;
  cases++;
 }
 assert(unsafe===6,"must observe overflow before multiply by zero");
 return {cases,unsafe_counterexamples:unsafe,scope:"signed widths 3..8; scalar result or overflow only, not LLVM poison or full MIR"};
}
console.log(JSON.stringify(test()));
