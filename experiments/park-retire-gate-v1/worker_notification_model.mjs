// Finite serialized wakeup abstraction. Seal here assumes no remaining unpublished reservations.
// Not a proof of C++ condition_variable or fairness.
function verify(){
 function check(workers,capacity,mode=""){
 const initial={w:Array(workers).fill("A"),q:0,produced:0,done:0,sealed:false};
 const key=s=>JSON.stringify(s),copy=s=>JSON.parse(key(s));
 const wake=(s,all)=>{for(let i=0;i<workers;i++)if(s.w[i]==="S"){s.w[i]="A";if(!all)break;}};
 const terminal=s=>s.sealed&&s.q===0;
 const edges=s=>{
 const e=[];const add=(label,f)=>{const t=copy(s);f(t);e.push([label,t]);};
 if(!s.sealed&&s.produced<capacity)add("publish",t=>{t.produced++;t.q++;if(mode!=="omit-publish-notify")wake(t,false);});
 if(!s.sealed)add("seal",t=>{t.sealed=true;if(mode!=="omit-seal-notify")wake(t,true);});
 for(let i=0;i<workers;i++){
 if(s.w[i]==="A"){
 if(s.q>0)add("dispatch "+i,t=>{t.q--;t.done++;if(terminal(t)&&mode!=="omit-final-notify")wake(t,true);});
 else if(terminal(s))add("exit "+i,t=>t.w[i]="X");
 else add("wait "+i,t=>t.w[i]=mode==="split-wait"?"P":"S");
 }
 if(s.w[i]==="P")add("sleep "+i,t=>t.w[i]="S");
 // A spurious wake cannot consume anything without rechecking.
 if(s.w[i]==="S")add("spurious "+i,t=>t.w[i]="A");
 }
 return e;
 };
 const seen=new Set([key(initial)]),todo=[[initial,[]]];let transitions=0;
 for(let k=0;k<todo.length;k++){
 const [s,trace]=todo[k];
 let err=null;
 if(s.done+s.q!==s.produced||s.q<0||s.q>capacity)err="conservation";
 if(s.q>0&&s.w.every(x=>x==="S"||x==="X"))err="work stranded without required notification";
 if(terminal(s)&&s.w.includes("S"))err="shutdown stranded without required notification";
 if(err)return{error:err,trace,states:seen.size,transitions};
 for(const [label,t]of edges(s)){transitions++;const z=key(t);if(!seen.has(z)){seen.add(z);todo.push([t,[...trace,label]]);}}
 }
 return{states:seen.size,transitions};
 }
 const profiles=[];for(const w of [1,2,3])for(const c of [1,2,3]){const r=check(w,c);if(r.error)throw Error(JSON.stringify(r));profiles.push({workers:w,capacity:c,...r});}
 const controls=[];for(const mode of ["split-wait","omit-publish-notify","omit-seal-notify"]){const r=check(2,2,mode);if(!r.error)throw Error("undetected "+mode);controls.push({mode,...r});}
 return{profiles,controls};
}
console.log(JSON.stringify(verify(),null,2));
