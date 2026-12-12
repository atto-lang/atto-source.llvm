// Deterministic independent unsigned ledger oracle, not a guest-runtime proof.
const MAX=(1n<<64n)-1n, HALF=1n<<63n;
const edge=[0n,1n,2n,HALF-1n,HALF,HALF+1n,MAX-1n,MAX];
let seed=0x6d2b79f5;
function next(){seed^=seed<<13;seed^=seed>>>17;seed^=seed<<5;return seed>>>0;}
const pick=xs=>xs[next()%xs.length];
const full=()=> (BigInt(next())<<32n)|BigInt(next());
let accepted=0,denied=0,reclaimed=0,stale=0,foreign=0,steps=0;
for(let h=0;h<2048;h++){
 const cap=[h%4===0?MAX:pick(edge),h%4===1?full():pick(edge)],live=new Map();
 let used=[0n,0n];
 console.log(['B',...cap].join(' '));
 for(let k=0;k<32;k++){
  let type,mask=0,amount=[0n,0n],id=0,ok=false;
  if(k===0){type='R';mask=3;amount=cap.slice();}
  else if(k===1){type='R';mask=1;amount=[1n,0n];}
  else if(k===2){type='F';id=0;}
  else if(k===3||k===4){type='A';id=0;}
  else if(k===5){type='R';mask=1;amount=[0n,MAX];}
  else if(k===6){type='R';mask=2;amount=[MAX,0n];}
  else if(k===7){type='R';mask=3;}
  else if(k===8){type='A';id=5;}
  else if(k===9){type='R';mask=3;amount=cap.slice();}
  else if(k===10){type='A';id=5;}
  else if(k===11){type='A';id=6;}
  else if(k===12){type='R';mask=3;amount=cap.slice();}
  else if(k===13){type='A';id=0;}
  else if(next()%4<2){type='R';mask=next()%4;amount=cap.map((c,p)=>pick([...edge,full(),c,c-used[p]]));}
  else {type=next()%3===0?'F':'A';id=next()%k;}
  if(type==='R'){
   const debit=amount.map((x,p)=>mask&(1<<p)?x:0n);
   ok=mask!==0&&live.size<2&&debit.every((x,p)=>used[p]+x<=cap[p]);
   if(ok){live.set(k,debit);used=used.map((x,p)=>x+debit[p]);accepted++;}else denied++;
  }else if(type==='A'){
   ok=live.has(id);
   if(ok){const debit=live.get(id);live.delete(id);used=used.map((x,p)=>x-debit[p]);reclaimed++;}else stale++;
  }else foreign++;
  console.log([type,k,mask,...amount,id,Number(ok),...used].join(' '));steps++;
 }
}
if(steps!==65536||[accepted,denied,reclaimed,stale,foreign].some(x=>x===0))throw Error('incomplete coverage');
console.error(JSON.stringify({histories:2048,steps,accepted,denied,reclaimed,stale,foreign}));
