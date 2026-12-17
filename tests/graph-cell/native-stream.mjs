import assert from 'node:assert/strict';
import {verifyGraphCell} from './graph-cell-oracle.mjs';
const TOTAL=2097152+16;
// Fixed-size test-only receipt buffer, independent of guest output length.
const values=new Int16Array(TOTAL);
let count=0,mag=0,digits=0,negative=false;
for await(const chunk of process.stdin){
 for(const b of chunk){
  assert.ok(count<TOTAL,'excess output');
  if(b===45){assert.ok(!negative&&digits===0,'misplaced sign');negative=true;}
  else if(b>=48&&b<=57){
   assert.ok(digits<3&&(digits===0||mag!==0),'noncanonical decimal');
   mag=10*mag+b-48;digits++;assert.ok(mag<=129,'magnitude overflow');
  }else if(b===10){
   assert.ok(digits>0&&!(negative&&mag===0),'empty or negative zero');
   values[count++]=negative?-mag:mag;mag=digits=0;negative=false;
  }else throw Error('invalid output byte '+b);
 }
}
assert.ok(count===TOTAL&&digits===0&&!negative,'incomplete output');
let pos=0;const receipt=verifyGraphCell(()=>BigInt(values[pos++]));
assert.equal(pos,TOTAL);assert.deepEqual(receipt,{binaryInputs:65536,cells:2097152,rejected:16});
console.log('LLVM_GRAPH_STREAM_PASS '+JSON.stringify(receipt));
