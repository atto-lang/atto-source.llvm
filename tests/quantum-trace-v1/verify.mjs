// Source-free deterministic trace oracle; host primitives only, not guest parity.
import {spawnSync} from 'node:child_process';
import assert from 'node:assert/strict';
const max=(1n<<63n)-1n, min=-(1n<<63n);
const command=process.argv.slice(2); assert.ok(command.length,'driver command required');
let total=0;
for(const limit of [128,129,511,512,513,65536]) {
 let seed=1729+limit, clock=0n,last=0n,start=0n,phase=0,count=0,due=false,pending=false,ack=false;
 const ops=[], expected=[];
 const next=n=>{seed=(Math.imul(seed,1664525)+1013904223)>>>0;return seed%n;};
 const elapsed=(now,base)=>now<base||now-base>max?max:now-base;
 function step(op,arg) {
  let result=-1;
  if(op==='B'){pending ||= !ack&&count>=limit;ack=false;start=clock;count=0;due=false;}
  else if(op==='A'){last=clock;due=false;pending=false;ack=true;}
  else if(op==='C')clock=arg;
  else if(op==='E'){count++;phase=(phase+1)%128;due=phase===0;result=Number(due);}
  else if(op==='P'){result=0;if(due){due=false;pending ||= Boolean(arg)||count>=limit||elapsed(clock,start)>=2000000n;result=Number(pending);}}
  else throw Error('unknown operation');
  ops.push(op+(arg===undefined?'':' '+arg));
  expected.push([result,Number(pending),Number(pending||(!ack&&count>=limit)),count,elapsed(clock,last)].join(' '));
 }
 const clocks=[min,max,0n,1999999n,2000000n,2000001n];
 step('B');
 for(let cycle=0;cycle<80;cycle++){
  step('C',clocks[next(clocks.length)]);step('B');
  const n=next(1100)+1;
  for(let j=0;j<n;j++){
   step('E');if(phase===0||next(20)===0){step('P',next(30)===0?1:0);step('P',1);}
   if(next(251)===0)step('B');if(next(251)===0)step('C',clocks[next(clocks.length)]);
  }
  if(cycle%3===0)step('A');
 }
 const run=spawnSync(command[0],[...command.slice(1),String(limit)],{input:ops.join('\n')+'\n',encoding:'utf8',maxBuffer:32*1024*1024,timeout:30000});
 if(run.error)throw run.error;assert.equal(run.status,0,run.stderr);
 const actual=run.stdout.trimEnd().split('\n');assert.equal(actual.length,expected.length,'trace length');
 for(let i=0;i<expected.length;i++)assert.equal(actual[i],expected[i],`threshold=${limit} operation=${i} ${ops[i]}`);
 total+=ops.length;console.log(`threshold=${limit} operations=${ops.length} PASS`);
}
console.log(`HOST_ONLY_TRACE_PARITY=PASS operations=${total}`);
