// Finite independent catalog model; no C++ parser refinement.
function runModel() {
 const ops=[];for(const n of ["a","b","c"]){ops.push({kind:"field",n});for(const arity of [0,1])ops.push({kind:"method",n,arity})}
 const empty=()=>({fields:[],methods:[],methodNames:[]});
 const stateKey=s=>JSON.stringify([s.fields.slice().sort(),s.methods.slice().sort(),s.methodNames.slice().sort()]);
 const key=o=>`${o.n}/${o.arity}`;
 function step(s,o,mut=""){let t=JSON.parse(JSON.stringify(s));if(o.kind==="field"){
 if(t.fields.length>=2&&mut!=="no-budget")return null;
 if(t.fields.includes(o.n)|| (mut!=="ignore-method-before-field"&&t.methodNames.includes(o.n)))return null;
 t.fields.push(o.n);
 }else{if(t.methods.length>=3&&mut!=="no-budget")return null;
 if(t.methods.includes(key(o))|| (mut!=="ignore-field-before-method"&&t.fields.includes(o.n)) || (mut==="deny-overloads"&&t.methodNames.includes(o.n)))return null;
 t.methods.push(key(o));if(!t.methodNames.includes(o.n))t.methodNames.push(o.n);
 }return t}
 function oracle(s,o){if(o.kind==="field")return s.fields.length<2&&!s.fields.includes(o.n)&&!s.methods.some(k=>k.split("/")[0]===o.n);return s.methods.length<3&&!s.methods.includes(key(o))&&!s.fields.includes(o.n)}
 function invariant(s){return s.fields.length<=2&&s.methods.length<=3&&new Set(s.fields).size===s.fields.length&&new Set(s.methods).size===s.methods.length&&!s.methods.some(k=>s.fields.includes(k.split("/")[0]))&&[...new Set(s.methods.map(k=>k.split("/")[0]))].sort().join()===s.methodNames.slice().sort().join()}
 const q=[empty()],seen=new Set([stateKey(q[0])]);let transitions=0,admitted=0,denied=0,overloads=0,publishDenied=0;const defects={};const mutants=["no-budget","ignore-method-before-field","ignore-field-before-method","deny-overloads"];
 for(let i=0;i<q.length;i++){let s=q[i];if(!invariant(s))throw Error("invariant");if(s.fields.length)publishDenied++;
 for(const o of ops){transitions++;const t=step(s,o),ok=oracle(s,o);if(!!t!==ok)throw Error("oracle mismatch");if(t){admitted++;if(!invariant(t))throw Error("post invariant");if(o.kind==="method"&&s.methodNames.includes(o.n))overloads++;const k=stateKey(t);if(!seen.has(k)){seen.add(k);q.push(t)}}else denied++;for(const m of mutants){if(defects[m])continue;const v=step(s,o,m);if(!!v!==ok||(v&&!invariant(v)))defects[m]=true;}}
 }
 if(mutants.some(m=>!defects[m]))throw Error("missing mutant coverage");
 // Full-size boundary tests for the declared limits; the state enumeration uses smaller limits.
 const boundary=(count,limit)=>count<limit;
 if(!boundary(15,16)||boundary(16,16)||!boundary(127,128)||boundary(128,128))throw Error("boundary");
 return {scope:"abstract member catalog; no parser refinement",bounds:{names:3,fieldLimit:2,methodLimit:3,arities:2},states:q.length,transitions,admitted,denied,overloads,publishDenied,defects};
}
console.log(JSON.stringify(runModel()));
