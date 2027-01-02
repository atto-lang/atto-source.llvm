// Finite host reference, not compiler execution or a general proof.
// Run: node tests/checked_branch_const_reference.mjs
// Compare exact BigInt arithmetic to independent overflow guards, then
// check branch selection, including unselected traps and mutation controls.
function verifyCheckedBranchConst() {
  const MIN=-(1n<<63n), MAX=(1n<<63n)-1n;
  const values=[MIN,MIN+1n,-4294967296n,-2n,-1n,0n,1n,2n,4294967296n,MAX-1n,MAX];
  const ops=["add","sub","mul"], trap="overflow";
  const tagged=x=>"value:"+x.toString();
  function exact(op,a,b){return op==="add"?a+b:op==="sub"?a-b:a*b;}
  function oracle(op,a,b){const n=exact(op,a,b);return n<MIN||n>MAX?trap:tagged(n);}
  function guarded(op,a,b){
    if(op==="add"){
      if((b>0n&&a>MAX-b)||(b<0n&&a<MIN-b))return trap;
      return tagged(a+b);
    }
    if(op==="sub"){
      if((b>0n&&a<MIN+b)||(b<0n&&a>MAX+b))return trap;
      return tagged(a-b);
    }
    if(a===0n||b===0n)return tagged(0n);
    const negative=(a<0n)!==(b<0n), aa=a<0n?-a:a, bb=b<0n?-b:b;
    const bound=negative?-MIN:MAX;
    if(aa>bound/bb)return trap;
    return tagged(a*b);
  }
  const arms=[];
  for(const op of ops)for(const a of values)for(const b of values){
    const expected=oracle(op,a,b), lowered=guarded(op,a,b);
    if(expected!==lowered)throw Error("arithmetic guard disagrees: "+[op,a,b]);
    arms.push({op,a,b,expected,lowered,wrapped:tagged(BigInt.asIntN(64,exact(op,a,b)))});
  }
  const mutants={eager_unselected_trap:0,wrapped_overflow:0,reversed_branch:0};
  let comparisons=0,selectedTraps=0,unselectedOnlyTraps=0;
  for(const a of arms)for(const b of arms)for(const cond of [false,true]){
    const selected=cond?a:b,other=cond?b:a;
    const reference=oracle(selected.op,selected.a,selected.b);
    const lower=cond?a.lowered:b.lowered;
    if(reference!==lower)throw Error("selection disagreement");
    comparisons++;
    if(reference===trap)selectedTraps++;
    if(reference!==trap&&other.expected===trap)unselectedOnlyTraps++;
    const eager=a.lowered===trap||b.lowered===trap?trap:lower;
    if(eager!==reference)mutants.eager_unselected_trap++;
    if(selected.wrapped!==reference)mutants.wrapped_overflow++;
    if(other.lowered!==reference)mutants.reversed_branch++;
  }
  if(arms.length!==363||comparisons!==263538||unselectedOnlyTraps===0||
     Object.values(mutants).some(x=>x===0))throw Error("incomplete corpus or ineffective mutation");
  return {arithmetic_cases:arms.length,branch_comparisons:comparisons,selected_traps:selectedTraps,unselected_only_traps:unselectedOnlyTraps,disagreements:0,mutants};
}
console.log(JSON.stringify(verifyCheckedBranchConst()));
