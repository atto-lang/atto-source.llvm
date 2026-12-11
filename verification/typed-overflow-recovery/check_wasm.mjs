import {readFileSync} from 'node:fs';
import assert from 'node:assert/strict';
const {instance}=await WebAssembly.instantiate(readFileSync(process.argv[2]));
const {memory,atto_recover_i64,__heap_base}=instance.exports;
const out=Number(__heap_base.value), trace=out+8;
assert.equal(out%8,0);
const mem=new DataView(memory.buffer);
const lo=-(1n<<63n),hi=(1n<<63n)-1n;
const values=[lo,lo+1n,-65536n,-42n,-2n,-1n,0n,1n,2n,42n,65536n,hi-1n,hi];
const choices=[lo,73n,hi], counts=[0,0,0,0];
let digest=14695981039346656037n;
function hash(n){n=BigInt.asUintN(64,n);for(let i=0;i<8;i++){digest=BigInt.asUintN(64,(digest^(n&255n))*1099511628211n);n>>=8n;}}
for(const x of values)for(const y of values)for(const d of values)for(const fallback of choices)for(const prior of choices){
  let expected=prior,route=0,status=0;const magnitude=x<0n?-x:x;
  if(magnitude>hi){expected=fallback;route=9;counts[1]++;}
  else if(d===0n){status=2;route=3;counts[3]++;}
  else{const quotient=y/d;if(quotient>hi||quotient<lo){expected=fallback;route=11;counts[2]++;}else{expected=magnitude>quotient?magnitude:quotient;route=7;counts[0]++;}}
  mem.setBigInt64(out,prior,true);mem.setUint32(trace,0,true);
  const actual=atto_recover_i64(x,y,d,fallback,out,trace), value=mem.getBigInt64(out,true), t=mem.getUint32(trace,true);
  assert.deepEqual([actual,value,t],[status,expected,route]);
  for(const n of [x,y,d,fallback,prior,BigInt(actual),value,BigInt(t)])hash(n);
}
console.log(`normal=${counts[0]} abs_catch=${counts[1]} div_catch=${counts[2]} propagated=${counts[3]} digest=${digest.toString(16).padStart(16,'0')}`);
