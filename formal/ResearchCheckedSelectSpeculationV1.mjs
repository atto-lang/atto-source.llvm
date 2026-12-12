// Research draft: Validate lazy branch lowering against speculative checked arithmetic
// Alive2-inspired bounded check: complements checked arithmetic and scalar MIR proofs; model only, not actual LLVM IR validation.
// Host-only finite oracle; NOT guest/compiler/runtime evidence or a general proof.
// Run: node formal/ResearchCheckedSelectSpeculationV1.mjs
(function suite(){
 const check=(v,m)=>{if(!v)throw Error(m)};
 const div=(a,b)=>b===0||(a===-8&&b===-1)?null:Math.trunc(a/b);
 const lazy=(c,a,b)=>c?div(a,b):0;
 const eager=(c,a,b)=>{const x=div(a,b);return x===null?null:c?x:0;};
 let bad=0,guarded=0;for(let a=-8;a<=7;a++)for(let b=-8;b<=7;b++)for(const c of [false,true]){
  if(lazy(c,a,b)!==eager(c,a,b))bad++;
  if(c||div(a,b)!==null){check(lazy(c,a,b)===eager(c,a,b),"guarded lowering");guarded++;}
 }
 check(bad>0&&guarded>0,"mutation killed");check(lazy(false,1,0)===0&&eager(false,1,0)===null,"inactive failure");
})();
console.log("host model assertions passed");
