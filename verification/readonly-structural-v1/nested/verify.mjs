import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
let count=0;
for(const line of readFileSync('cases.tsv','utf8').trim().split('\n')){
 const [trace,want,snapshot]=line.split('\t');const moved=[false,false],stack=[];let ok;
 for(const op of trace.split(',')){
  ok=false;
  if(op==='E'){if(stack.length<2){stack.push([[0,false],[0,false]]);ok=true}continue}
  if(op==='X'||op==='A'){if(stack.length){stack.pop();ok=true}continue}
  if(!stack.length)continue;
  const o=Number(op[1])%2,k=op[0],top=stack.at(-1)[o];
  if(moved[o]||stack.some(f=>f[o][1]))continue;
  if('MT'.includes(k)&&stack.some(f=>f[o][0]))continue;
  if(k==='P'){if(top[0]===2)continue;top[0]++}else if(k==='M')top[1]=true;else if(k==='T')moved[o]=true;
  ok=true;
 }
 let n=stack.length;for(const m of moved)n=n*2+Number(m);for(let f=0;f<2;f++)for(let o=0;o<2;o++){const [p,x]=stack[f]?.[o]??[0,false];n=(n*3+p)*2+Number(x)}
 assert.equal(Number(ok),Number(want));assert.equal(n,Number(snapshot));count++;
}
console.log(`Node transition comparisons=${count} PASS`);
