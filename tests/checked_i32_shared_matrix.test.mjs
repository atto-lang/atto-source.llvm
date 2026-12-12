import test from 'node:test';
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {loadMatrix,executeMatrix} from './checked_i32_shared_matrix.mjs';
const bytes=readFileSync(new URL('./fixtures/checked-i32-guard-boundary-matrix-v1.json',import.meta.url));
test('canonical shared fixture admits 12 cases and 15 vectors',()=>{
 const m=loadMatrix(bytes);assert.equal(m.cases.length*m.vectors.length,180);
});
test('all expected runtime and static admitted values independently match BigInt oracle',()=>{
 const m=loadMatrix(bytes),lo=-2147483648n,hi=2147483647n;
 const sq=x=>x*x;
 const oracles={
  'square-safe':x=>x>=-46340n&&x<=46340n?sq(x):0n,
  'square-overflow':x=>x>=-46341n&&x<=46341n?sq(x):0n,
  'dead-and':()=>0n,'dead-or':()=>1n,'contradiction':()=>0n,
  'mixed-or-and':x=>x<0n?1n:0n,'mixed-and-or':x=>x<0n?1n:0n,
  'positive-max-factor':x=>x===1n?hi:0n,
  'negative-min-factor-overflow':x=>x>=-1n&&x<=1n?x*lo:0n,
  'nonnegative-min-factor':x=>x===1n?lo:0n,
  'split-zero-factor':()=>0n,'interior-exclusion-square':x=>x===-1n||x===1n?1n:0n,
 };
 let values=0,traps=0;
 for(const c of m.cases)for(let i=0;i<m.vectors.length;i++){
  const v=oracles[c.id](BigInt(m.vectors[i]));
  const expected=v<lo||v>hi?'CHECKED_OVERFLOW':Number(v);
  assert.equal(c.expected[i],expected,`${c.id} ${m.vectors[i]}`);
  if(expected==='CHECKED_OVERFLOW')traps++;else values+=c.staticAdmission==='ADMIT'?2:1;
 }
 assert.deepEqual([values,traps],[327,3]);
});
test('rejects fixture mutations including source, results, profile, order and trailing bytes',()=>{
 for(const change of [m=>m.cases[0].source+=' ',m=>m.cases[0].expected[0]=1,m=>m.cases[1].staticAdmission='ADMIT',m=>m.vectors.reverse(),m=>m.cases.pop()]){
  const m=JSON.parse(bytes);change(m);assert.throws(()=>loadMatrix(Buffer.from(JSON.stringify(m))),/blob mismatch/);
 }
 assert.throws(()=>loadMatrix(Buffer.concat([bytes,Buffer.from(' ')])),/blob mismatch/);
});
test('missing compiler cannot produce a passing guest receipt',()=>{
 assert.throws(()=>executeMatrix('/definitely-absent-atto-compiler','clang'),/ENOENT/);
});
