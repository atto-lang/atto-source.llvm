// Execute a Clang-generated Wasm reference. Not an Atto-compiled guest.
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
const {instance}=await WebAssembly.instantiate(await readFile(process.argv[2]));
const {scale_mul,scale_shift}=instance.exports;
const MIN=-2147483648n,MAX=2147483647n,BAD=-(1n<<63n);
let cases=0,admitted=0,denied=0;
function check(x,k){
  let value=k<=30?x*(1n<<BigInt(k)):BAD;
  if(value<MIN||value>MAX)value=BAD;
  assert.equal(scale_mul(Number(x),k),value);
  assert.equal(scale_shift(Number(x),k),value);
  cases++;if(value===BAD)denied++;else admitted++;
}
for(let k=0;k<=30;k++){
  const f=1n<<BigInt(k),lo=MIN/f,hi=MAX/f;
  for(let x=-32768n;x<=32767n;x++)check(x,k);
  for(const x of [MIN,MAX,lo-1n,lo,lo+1n,hi-1n,hi,hi+1n,-1n,0n,1n])
    if(x>=MIN&&x<=MAX)check(x,k);
  let state=0x4154544f;
  for(let i=0;i<4096;i++){
    state=(Math.imul(state,1664525)+1013904223)>>>0;
    check(BigInt(state|0),k);
  }
}
for(let k=31;k<64;k++){check(MIN,k);check(0n,k);check(MAX,k);}
check(0n,0xffffffff);
console.log(`I32_SCALE_WASM_REFERENCE_PASS cases=${cases} admitted=${admitted} denied=${denied}`);
