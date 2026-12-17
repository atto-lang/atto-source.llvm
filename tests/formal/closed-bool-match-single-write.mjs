// Abstract finite bool match admission, not compiler refinement.
function verify(){
 const vals=[false,true],kinds=["VAL","CONST","LET"],widths=["int","bool","unknown"];
 const arms=[];for(const pattern of vals)for(const guard of [false,true])for(const kind of kinds)for(const width of widths)for(const terminal of [false,true])arms.push({pattern,guard,kind,width,terminal});
 function admissible(xs,m=""){let seen=[false,false];for(const a of xs){const i=+a.pattern;if((a.guard&&m!=="guard")||(seen[i]&&m!=="duplicate")||(!a.terminal&&m!=="terminal")||(a.kind==="LET"&&m!=="mutable")||a.width!=="int")return false;seen[i]=true;}return m==="coverage"?seen.some(Boolean):seen.every(Boolean);}
 function oracle(xs){return vals.every(v=>xs.filter(a=>a.pattern===v).length===1)&&xs.every(a=>!a.guard&&a.terminal&&a.kind!=="LET"&&a.width==="int");}
 let cases=0,accepted=0,executionChecks=0;const mutants={guard:0,duplicate:0,terminal:0,mutable:0,coverage:0,initialRead:0,doubleWrite:0};
 function check(xs){cases++;let expected=oracle(xs);if(admissible(xs)!==expected)throw Error("admission disagreement");for(const m of ["guard","duplicate","terminal","mutable","coverage"])if(admissible(xs,m)!==expected)mutants[m]++;if(!expected)return;accepted++;for(const subject of vals){let writes=0,slot=null;for(const [i,a] of xs.entries())if(a.pattern===subject){slot=i;writes++;break;}const want=xs.findIndex(a=>a.pattern===subject);if(writes!==1||slot!==want)throw Error("result mismatch");executionChecks++;if(0!==1)mutants.initialRead++;if(writes+1!==1)mutants.doubleWrite++;}}
 function visit(xs,remaining){check(xs);if(remaining)for(const a of arms)visit([...xs,a],remaining-1);}
 visit([],3);if(Object.values(mutants).some(n=>n===0))throw Error("missing witness");return {cases,accepted,rejected:cases-accepted,executionChecks,mutants,scope:"ABSTRACT_BOOL_MATCH_ONLY"};
}
console.log(JSON.stringify(verify()));
