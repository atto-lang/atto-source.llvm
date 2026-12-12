// Bounded abstract serialized model, one record per producer; not implementation equivalence.
function verify(){
 function check(n,mutant=""){
 const init={phase:Array(n).fill(0),out:Array(n).fill(0),ret:Array(n).fill(false),record:-1,active:false,pending:[],ready:[],accepted:[],written:[],dropped:[],failed:false,sealed:false};
 const key=s=>JSON.stringify(s),copy=s=>JSON.parse(key(s));
 const publish=(s,i)=>{if((s.ret[i]||mutant==="early")&&s.out[i]&&s.phase[i]===1){s.phase[i]=2;s.ready.push(i);}};
 const settle=(s,i,o)=>{s.out[i]=o;publish(s,i);};
 const promote=s=>{if(s.record===-1&&!s.failed&&!s.sealed&&s.pending.length&&mutant!=="miss"){let i=s.pending.shift();s.record=i;s.accepted.push(i);settle(s,i,1);}};
 const edges=s=>{
 const e=[];const add=(label,f)=>{let t=copy(s);f(t);e.push([label,t]);};
 for(let i=0;i<n;i++){
 if(!s.phase[i]&&!s.failed&&!s.sealed){
 if(s.record===-1&&(!s.pending.length||mutant==="barge"))add("immediate "+i,t=>{t.record=i;t.phase[i]=3;t.out[i]=1;t.accepted.push(i);});
 else if(s.pending.length<2&&s.phase.filter(p=>p===1||p===2).length<2)add("park "+i,t=>{t.phase[i]=1;t.pending.push(i);});
 }
 if(s.phase[i]===1&&!s.ret[i])add("retire "+i,t=>{t.ret[i]=true;publish(t,i);});
 if(s.pending.includes(i))add("cancel "+i,t=>{t.pending.splice(t.pending.indexOf(i),1);settle(t,i,2);promote(t);});
 }
 if(s.record!==-1&&!s.active&&!s.failed)add("take",t=>{t.active=true;if(mutant==="free-active"){t.record=-1;promote(t);}});
 if(s.active){
 add("sink success",t=>{t.written.push(t.record);t.record=-1;t.active=false;promote(t);});
 add("sink failure",t=>{t.dropped.push(t.record);t.record=-1;t.active=false;t.failed=true;for(const i of t.pending.splice(0))settle(t,i,3);});
 }
 if(s.ready.length)add("dispatch",t=>{const i=t.ready.shift();t.phase[i]=3;});
 if(!s.sealed)add("seal",t=>{t.sealed=true;for(const i of t.pending.splice(0))settle(t,i,3);});
 return e;
 };
 const invariant=s=>{
 if(s.active&&s.record===-1)return "active record lost its charge";
 if(s.phase.filter(x=>x===1||x===2).length>2||s.pending.length>2)return "reservation budget";
 if(s.record===-1&&!s.failed&&!s.sealed&&s.pending.length)return "capacity stranded";
 for(const a of [s.accepted,s.written,s.dropped,s.pending,s.ready])if(new Set(a).size!==a.length)return "duplicate";
 const accounted=[...s.written,...s.dropped,...(s.record===-1?[]:[s.record])];
 if(accounted.length!==s.accepted.length||accounted.some((v,i)=>v!==s.accepted[i]))return "accepted conservation/FIFO";
 for(let i=0;i<n;i++){
 if(s.accepted.includes(i)!==(s.out[i]===1))return "admission monotonicity";
 if(s.pending.includes(i)!==(s.phase[i]===1&&!s.out[i]))return "pending ownership";
 if(s.ready.includes(i)!==(s.phase[i]===2))return "queue ownership";
 if(s.phase[i]===2&&(!s.ret[i]||!s.out[i]))return "premature publication";
 if(s.phase[i]===1&&s.ret[i]&&s.out[i])return "lost publication";
 }
 return null;
 };
 const seen=new Set([key(init)]),todo=[[init,[]]];let transitions=0;
 for(let k=0;k<todo.length;k++){
 const [s,trace]=todo[k],error=invariant(s);if(error)return{error,trace,states:seen.size,transitions};
 for(const [op,t]of edges(s)){transitions++;const z=key(t);if(!seen.has(z)){seen.add(z);todo.push([t,[...trace,op]]);}}
 }
 return{states:seen.size,transitions};
 }
 const profiles=[1,2,3].map(n=>{let r=check(n);if(r.error)throw Error(JSON.stringify(r));return{producers:n,...r};});
 const controls=["early","miss","free-active"].map(m=>{let r=check(3,m);if(!r.error)throw Error("undetected "+m);return{mutant:m,...r};});
 return{profiles,controls};
}
console.log(JSON.stringify(verify(),null,2));
