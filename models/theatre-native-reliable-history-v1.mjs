// Candidate fixed-membership native host profile; do not infer read sequences or rejected receipt sequences.
function check_native_history(h,limit=200000){
  const invalid=why=>({status:"INVALID",why}), integer=x=>Number.isSafeInteger(x)&&x>=0;
  const fields=(x,ks)=>x!==null&&typeof x==="object"&&!Array.isArray(x)&&Object.keys(x).length===ks.length&&ks.every(k=>Object.prototype.hasOwnProperty.call(x,k));
  if(!fields(h,["profile","capacity","subscribers","operations"])||h.profile!=="native-reliable-fixed-membership-v1"||
    !integer(h.capacity)||h.capacity<1||h.capacity>16||!Array.isArray(h.subscribers)||h.subscribers.length>4||
    !Array.isArray(h.operations)||h.operations.length<1||h.operations.length>12||!integer(limit)||limit<1||limit>1000000)return invalid("bounds or profile");
  if(h.subscribers.some(x=>typeof x!=="string"||!/^[a-z][a-z0-9_]{0,31}$/.test(x))||new Set(h.subscribers).size!==h.subscribers.length)return invalid("subscribers");
  const ids=new Set(),times=new Set(),ops=h.operations,receipt=["subscribers","accepted","dropped","coalesced","backpressured","sequence"];
  for(const o of ops){
    if(!fields(o,["id","start","end","kind","arg","result"])||typeof o.id!=="string"||!o.id||o.id.length>64||ids.has(o.id)||
      !integer(o.start)||!integer(o.end)||o.start>=o.end||times.has(o.start)||times.has(o.end))return invalid("identity or interval");
    ids.add(o.id);times.add(o.start);times.add(o.end);
    if(o.kind==="publish"){
      if(!fields(o.arg,["value"])||typeof o.arg.value!=="string"||o.arg.value.length>128||!fields(o.result,receipt)||
        receipt.some(k=>k==="backpressured"?typeof o.result[k]!=="boolean":!integer(o.result[k])))return invalid("raw publish result");
    }else if(o.kind==="read"){
      if(!fields(o.arg,["subscriber"])||!h.subscribers.includes(o.arg.subscriber)||!fields(o.result,["present","value"])||
        typeof o.result.present!=="boolean"||typeof o.result.value!=="string"||o.result.value.length>128||(!o.result.present&&o.result.value!==""))return invalid("raw read result");
    }else return invalid("unsupported operation");
  }
  const count=h.subscribers.length,initial={seq:0,queues:h.subscribers.map(()=>[])};
  function apply(s,o){
    const n={seq:s.seq,queues:s.queues.map(q=>q.slice())};let expected;
    if(o.kind==="publish"){
      const full=n.queues.some(q=>q.length===h.capacity);
      expected={subscribers:count,accepted:full?0:count,dropped:0,coalesced:0,backpressured:full,sequence:full?0:++n.seq};
      if(!full)for(const q of n.queues)q.push(o.arg.value);
    }else{
      const q=n.queues[h.subscribers.indexOf(o.arg.subscriber)];
      expected=q.length?{present:true,value:q.shift()}:{present:false,value:""};
    }
    return Object.keys(expected).every(k=>expected[k]===o.result[k])?n:null;
  }
  const prereq=ops.map(o=>ops.reduce((m,p,j)=>p.end<o.start?m|(1<<j):m,0)),all=(1<<ops.length)-1;
  let explored=0,exhausted=false;const seen=new Set();
  function dfs(s,mask,path){
    if(mask===all)return path;
    const k=mask+":"+JSON.stringify(s);
    if(seen.has(k))return null;
    if(explored>=limit){exhausted=true;return null;}
    explored++;seen.add(k);
    for(let i=0;i<ops.length;i++)if(!(mask&(1<<i))&&(mask&prereq[i])===prereq[i]){
      const n=apply(s,ops[i]);if(n){const p=dfs(n,mask|(1<<i),[...path,ops[i].id]);if(p)return p;}
      if(exhausted)return null;
    }
    return null;
  }
  const witness=dfs(initial,0,[]);
  return witness?{status:"LINEARIZABLE",witness,explored}:{status:exhausted?"INCONCLUSIVE":"NONLINEARIZABLE",explored};
}
function native_tests(){
  const pub=(id,start,end,value,full,seq,accepted,subscribers=2)=>({id,start,end,kind:"publish",arg:{value},result:{subscribers,accepted,dropped:0,coalesced:0,backpressured:full,sequence:seq}});
  const read=(id,start,end,subscriber,present,value="")=>({id,start,end,kind:"read",arg:{subscriber},result:{present,value}});
  const h=(...operations)=>({profile:"native-reliable-fixed-membership-v1",capacity:1,subscribers:["a","b"],operations});
  const cases=[
    ["overlap",h(pub("p",0,5,"x",true,0,0),pub("q",1,4,"y",false,1,2),read("r",6,7,"a",true,"y")),"LINEARIZABLE"],
    ["partial fanout",h(pub("p",0,1,"x",false,1,2),read("r",2,3,"a",true,"x"),pub("q",4,5,"y",true,0,0),read("s",6,7,"a",true,"y")),"NONLINEARIZABLE"],
    ["full receipt sequence",h(pub("p",0,1,"x",false,1,2),pub("q",2,3,"y",true,1,0)),"NONLINEARIZABLE"],
    ["wrong accepted",h(pub("p",0,1,"x",false,1,1)),"NONLINEARIZABLE"],
    ["wrong subscribers",h(pub("p",0,1,"x",false,1,2,3)),"NONLINEARIZABLE"],
    ["duplicate",h(pub("p",0,1,"x",false,1,2),read("r",2,3,"a",true,"x"),read("s",4,5,"a",true,"x")),"NONLINEARIZABLE"],
    ["both receive",h(pub("p",0,1,"x",false,1,2),read("r",2,3,"a",true,"x"),read("s",4,5,"b",true,"x")),"LINEARIZABLE"],
    ["empty accepted advances",{...h(pub("p",0,1,"x",false,1,0,0),pub("q",2,3,"y",false,2,0,0)),subscribers:[]},"LINEARIZABLE"],
    ["empty rejection",{...h(pub("p",0,1,"x",true,0,0,0)),subscribers:[]},"NONLINEARIZABLE"],
    ["read metadata fabricated",h({...read("r",0,1,"a",false),result:{present:false,value:"",sequence:0}}),"INVALID"],
    ["stale unsupported",h({id:"u",start:0,end:1,kind:"unsubscribe",arg:{subscriber:"a"},result:{code:"OK"}}),"INVALID"],
    ["clock duplicate",h(pub("p",0,2,"x",false,1,2),pub("q",2,3,"y",true,0,0)),"INVALID"],
    ["silent sequence leak",h(pub("p",0,1,"x",false,1,2),pub("q",2,3,"y",true,0,0),read("r",4,5,"a",true,"x"),read("s",6,7,"b",true,"x"),pub("z",8,9,"z",false,3,2)),"NONLINEARIZABLE"]
  ];
  for(const [name,trace,status] of cases){const r=check_native_history(trace);if(r.status!==status)throw Error(name+" "+JSON.stringify(r));}
  if(check_native_history(cases[0][1],1).status!=="INCONCLUSIVE")throw Error("budget promoted");
  let combos=0;
  for(let n=2;n<=4;n++)for(let mask=0;mask<(1<<n);mask++){
    const trace=h(...Array.from({length:n},(_,i)=>{const ok=!!(mask&(1<<i));return pub("p"+i,i,n+i,"v"+i,!ok,ok?1:0,ok?2:0);}));
    const status=mask!==0&&(mask&(mask-1))===0?"LINEARIZABLE":"NONLINEARIZABLE";
    if(check_native_history(trace).status!==status)throw Error("overlap combination mismatch");combos++;
  }
  return {named:cases.length+1,combinations:combos,total:cases.length+1+combos,evidence:"SYNTHETIC_RAW_HOST_PROFILE_ONLY"};
}
export {check_native_history,native_tests};
