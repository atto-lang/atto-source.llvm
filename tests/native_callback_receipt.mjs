// Bounded offline callback receipts, not scheduler-decision replay or authentication.
// A receipt may match only a same-source, same-binary, same-scenario observation.
// CLI captures actual native test harness callbacks; do not infer complete runtime traces.
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import assert from 'node:assert/strict';
import { pathToFileURL } from 'node:url';
const CAP=512, BYTES=65536, MAX_U64=(1n<<64n)-1n;
const canonical=/^(0|[1-9][0-9]{0,19})$/;
function decimal(s,max){
  if(!canonical.test(s)||BigInt(s)>max)throw Error('noncanonical or out-of-range integer');
  return BigInt(s);
}
export function parseReceipt(text){
  if(typeof text!=='string'||Buffer.byteLength(text)>BYTES||!text.endsWith('\n')||text.includes('\r'))throw Error('framing');
  const rows=text.slice(0,-1).split('\n');
  const [version,backend,subject,policy,source,tree,binary,scenario,...extra]=rows.shift().split('\t');
  if(extra.length||version!=='atto-callback-receipt-v1'||backend!=='llvm'||subject!=='runtime_host'||policy!=='round-robin-1'||!(/^[0-9a-f]{40}$/).test(source)||!(/^[0-9a-f]{40}$/).test(tree)||!(/^[0-9a-f]{64}$/).test(binary)||!['0','1'].includes(scenario))throw Error('identity');
  if(rows.length<2||rows.length>CAP+1)throw Error('event count');
  const end=rows.pop().split('\t');
  if(end.length!==2||end[0]!=='END'||decimal(end[1],BigInt(CAP))!==BigInt(rows.length))throw Error('missing or inconsistent terminal receipt');
  const events=rows.map((row,i)=>{
    const fields=row.split('\t');
    if(fields.length!==4||decimal(fields[0],BigInt(CAP))!==BigInt(i))throw Error('ordinal');
    const kind=Number(decimal(fields[1],5n)),slot=Number(decimal(fields[2],1n));
    const payload=decimal(fields[3],MAX_U64);
    if(kind<1)throw Error('unknown event');
    return {kind,slot,payload};
  });
  // Independent scenario invariants, not a model of all internal decisions.
  const stop=scenario==='1';let first=false,peer=false,later=false,ordinary=0,handoffs=0,stopped=false,cancel=false,clean=false;
  for(const {kind,slot,payload} of events){
    if(kind===1){
      if(slot===1&&payload===3n&&!peer)peer=true;
      else if(slot===0&&payload===1n&&!first)first=true;
      else if(slot===0&&payload===2n&&!stop&&first&&peer&&handoffs===128&&!later)later=true;
      else throw Error('unexpected DATA');
    }else if(kind===2){
      if(slot!==0||!first||stopped||later)throw Error('invalid TASK');
      if(payload===1000n){if(ordinary!==8||++handoffs>(stop?1:128))throw Error('handoff');}
      else if(handoffs!==0||ordinary>=8||payload!==BigInt(++ordinary))throw Error('ordinary task sequence');
    }else if(kind===5){
      if(slot!==0||payload!==0n||!stop||stopped||handoffs!==1)throw Error('STOP');
      stopped=true;
    }else if(kind===3){
      if(slot!==0||payload!==1000n||!stop||!stopped||cancel)throw Error('cancel');
      cancel=true;
    }else if(kind===4){
      if(slot!==0||payload!==0n||!stop||!stopped||clean)throw Error('cleanup');
      clean=true;
    }
  }
  if(!first||!peer||ordinary!==8||handoffs!==(stop?1:128)||later===stop||stopped!==stop||cancel!==stop||clean!==stop)throw Error('incomplete scenario');
  return {identity:[version,backend,subject,policy,source,tree,binary,scenario].join('\t'),rows,events};
}
export function compareReceipts(expected,observed){
  let a,b;
  try{a=parseReceipt(expected);}catch(e){return {status:'INVALID_EXPECTED',reason:e.message};}
  try{b=parseReceipt(observed);}catch(e){return {status:'INVALID_OBSERVED',reason:e.message};}
  if(a.identity!==b.identity)return {status:'IDENTITY_MISMATCH'};
  for(let i=0;i<Math.max(a.rows.length,b.rows.length);i++)
    if(a.rows[i]!==b.rows[i])return {status:'DIVERGED',ordinal:i};
  return {status:'MATCH_OBSERVED_CALLBACKS',events:a.rows.length,provenance:'unverified',runtime_trace_complete:false};
}
function capture(binary,source,tree,digest,scenario){
  const r=spawnSync(binary,['--trace',scenario],{encoding:'utf8',timeout:30000,maxBuffer:BYTES});
  if(r.error||r.status!==0||r.signal||r.stderr)throw Error('native capture failed: '+r.stderr);
  return ['atto-callback-receipt-v1','llvm','runtime_host','round-robin-1',source,tree,digest,scenario].join('\t')+'\n'+r.stdout;
}
function main(){
  const [binary,source,tree]=process.argv.slice(2);
  if(process.argv.length!==5)throw Error('usage: native_callback_receipt.mjs BINARY SOURCE_SHA TREE_SHA');
  const digest=createHash('sha256').update(readFileSync(binary)).digest('hex');
  let matched=0,controls=0;
  for(const scenario of ['0','1']){
    const a=capture(binary,source,tree,digest,scenario), b=capture(binary,source,tree,digest,scenario);
    const receipt=parseReceipt(a),result=compareReceipts(a,b);
    assert.equal(result.status,'MATCH_OBSERVED_CALLBACKS');
    assert.equal(result.events,scenario==='0'?139:14); matched+=result.events;
    const rows=a.slice(0,-1).split('\n'),join=x=>x.join('\n')+'\n';
    const deny=(candidate,status='INVALID_OBSERVED')=>{assert.equal(compareReceipts(a,candidate).status,status);controls++};
    deny(join(rows.slice(0,-1)));
    deny(join([...rows.slice(0,-1),'END\t0']));
    deny(a.replace(/\n0\t/,'\n00\t'));
    deny(a.replace(/\n0\t[1-5]\t/,'\n0\t6\t'));
    deny(a.replace(/\n0\t([1-5])\t[01]\t/,'\n0\t$1\t2\t'));
    deny(a.replace(/\n0\t([1-5])\t([01])\t[0-9]+/,'\n0\t$1\t$2\t18446744073709551616'));
    deny(a.replace(/\n0\t([1-5])\t([01])\t[0-9]+/,'\n0\t$1\t$2\t0'));
    const identity=[...rows];identity[0]=identity[0].replace(digest,digest==='a'.repeat(64)?'b'.repeat(64):'a'.repeat(64));deny(join(identity),'IDENTITY_MISMATCH');
    // Peer delivery may commute with independent initial DATA in the
    // abstraction. A valid reordered observation must still diverge.
    const changed=[...rows];const peer=receipt.events.findIndex(e=>e.kind===1&&e.slot===1);
    assert(peer>=0);
    const moved=changed.splice(peer+1,1)[0];changed.splice(peer===0?2:1,0,moved);
    for(let i=1;i<changed.length-1;i++)changed[i]=String(i-1)+changed[i].slice(changed[i].indexOf('\t'));
    deny(join(changed),'DIVERGED');
    console.log(JSON.stringify({scenario,events:result.events,status:result.status,artifact_sha256:digest,provenance:'unverified',runtime_trace_complete:false}));
  }
  console.log('NATIVE_CALLBACK_RECEIPT_PASS events='+matched+' controls='+controls);
}
if(process.argv[1]&&import.meta.url===pathToFileURL(process.argv[1]).href)main();
