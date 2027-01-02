import assert from 'node:assert/strict';
import {expectedCells} from './graph-cell-oracle.mjs';
// The guest prints one ordered digest per 256 masks, then 16 rejected inputs.
const BLOCKS=256, REJECTED=16, PRIME=2147483647n;
let text='';
for await(const chunk of process.stdin){text+=chunk;assert.ok(text.length<=8192,'excess output');}
assert.ok(text.endsWith('\n'),'incomplete output');
const lines=text.slice(0,-1).split('\n');
assert.equal(lines.length,BLOCKS+REJECTED,'incomplete output');
for(const line of lines)assert.match(line,/^(?:0|-?[1-9][0-9]{0,9})$/,'noncanonical decimal');
let cells=0,h=0n;const digests=[];
for(const {value} of expectedCells()){
 h=(h*1000003n+BigInt(value)+130n)%PRIME;
 if(++cells%8192===0){digests.push(h.toString());h=0n;}
}
assert.equal(digests.length,BLOCKS);
for(let i=0;i<BLOCKS;i++)assert.equal(lines[i],digests[i],`digest of masks ${i*256}..${i*256+255}`);
for(let i=0;i<REJECTED;i++)assert.equal(lines[BLOCKS+i],'-129',`rejected input ${i}`);
console.log('LLVM_GRAPH_STREAM_PASS '+JSON.stringify({binaryInputs:65536,cells,rejected:REJECTED}));
