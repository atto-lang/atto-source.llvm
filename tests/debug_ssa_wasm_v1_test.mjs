// Hand-authored SSA witness compiled to actual Wasm; not an Atto compiler receipt.
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
const module = await WebAssembly.compile(await readFile(process.argv[2]));
const imports = WebAssembly.Module.imports(module).map(x => `${x.module}.${x.name}:${x.kind}`).sort();
assert.deepEqual(imports,['env.debug_emit:function','env.test_operand:function']);
const sites = [1,1,3,1,1,2];
let authorized=true, closed=false, attempts=0, evaluations=0;
const queue=[];
const {exports: guest} = await WebAssembly.instantiate(module,{env:{
  debug_emit(site,kind,bits) {
    ++attempts;
    assert.equal(sites[site],kind); assert.equal(typeof bits,'bigint');
    if(kind===2) assert.ok(bits===0n||bits===1n);
    if(kind===3) assert.equal(bits,0n);
    if(authorized&&!closed&&queue.length<2) queue.push([site,kind,bits]);
  },
  test_operand(bits) { ++evaluations; return bits; }
}});
const drain = expected => assert.deepEqual(queue.splice(0),expected);
assert.equal(guest.dbg_nested(),42n); assert.equal(evaluations,1); assert.equal(attempts,2);
drain([[0,1,21n],[1,1,42n]]);
assert.equal(guest.dbg_branch(0),42n); assert.equal(evaluations,1); assert.equal(attempts,2); drain([]);
assert.equal(guest.dbg_branch(1),7n); assert.equal(evaluations,2); drain([[3,1,7n]]);
guest.dbg_location(); drain([[2,3,0n]]);
const min=-(1n<<63n), max=(1n<<63n)-1n;
assert.equal(guest.dbg_checked_add(min,0n),min); drain([[4,1,min]]);
assert.equal(guest.dbg_bool(0),0); assert.equal(guest.dbg_bool(9),1); drain([[5,2,0n],[5,2,1n]]);
let prior=attempts;
assert.throws(()=>guest.dbg_checked_add(max,1n),WebAssembly.RuntimeError);
assert.throws(()=>guest.dbg_checked_add(min,-1n),WebAssembly.RuntimeError);
assert.equal(attempts,prior); drain([]);
authorized=false; assert.equal(guest.dbg_nested(),42n); assert.equal(evaluations,3); assert.equal(attempts,prior+2); drain([]);
authorized=true; guest.dbg_location(); guest.dbg_location(); prior=attempts;
assert.equal(guest.dbg_nested(),42n); assert.equal(evaluations,4); assert.equal(attempts,prior+2); drain([[2,3,0n],[2,3,0n]]);
closed=true; prior=attempts;
assert.equal(guest.dbg_nested(),42n); assert.equal(evaluations,5); assert.equal(attempts,prior+2); drain([]);
console.log('Wasm SSA witness: nested, once-only, branches, traps, scalar width, denied/full/closed PASS');
