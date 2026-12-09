import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
const m=new WebAssembly.Module(readFileSync(process.argv[2]));
assert.deepEqual(WebAssembly.Module.imports(m),[]);
const {exports:e}=new WebAssembly.Instance(m);
const out=Number(e.__heap_base.value);
assert.equal(out%8,0);
assert(out+8<=e.memory.buffer.byteLength);
const mem=new DataView(e.memory.buffer);
const lo=-(1n<<63n),hi=(1n<<63n)-1n;
const edges=[lo,lo+1n,-3037000500n,-3037000499n,-2n,-1n,0n,1n,2n,3037000499n,3037000500n,hi-1n,hi];
const sentinels=[lo,73n,hi],counts=[0,0,0,0];
for(const a of edges)for(const b of edges)for(const d of edges)for(const prior of sentinels){
    const product=a*b;
    let expected=prior,rc=0,route=0;
    if(product<lo||product>hi){expected=73n;route=1;}
    else if(d===0n){rc=2;route=2;}
    else{const q=product/d;if(q<lo||q>hi){expected=73n;route=3;}else expected=q;}
    mem.setBigInt64(out,prior,true);
    const actual=e.oreslang_scalar_entry(a,b,d,0n,out);
    assert.deepEqual([actual,mem.getBigInt64(out,true)],[rc,expected]);
    counts[route]++;
}
assert.deepEqual(counts,[3558,2730,297,6]);
console.log('WASM_RECOVERY_ORACLE_PASS calls=6591 normal=3558 mul_catch=2730 propagated=297 div_catch=6');
