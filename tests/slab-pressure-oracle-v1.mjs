// HOST_ONLY. Canonical scalar slab pressure contract; no runtime attribution.
const MAX=9223372036854775807n;
export function checkedPressure(retired, live, committed, budget, reserved, objects) {
  if (typeof retired !== 'boolean') return null;
  const raw=[live,committed,budget,reserved,objects];
  if(raw.some(v=>typeof v!=='string'||v.length>19||!/^(0|[1-9][0-9]*)(?![\s\S])/.test(v))) return null;
  const [l,c,b,r,o]=raw.map(BigInt);
  if(retired||l>c||c>b||b>r||r>MAX||(l===0n)!==(o===0n)||o>l) return null;
  return Object.freeze(raw);
}
const values=['0','1','2','4096','8192','9007199254740993','9223372036854775807','18446744073709551615'];
let total=0,accepted=0;
for(const retired of [false,true])for(const l of values)for(const c of values)for(const b of values)for(const r of values)for(const o of values){
  const result=checkedPressure(retired,l,c,b,r,o);total++;if(result){accepted++;process.stdout.write(result.join(',')+'\n');}
}
if(total!==65536||accepted!==336)throw Error(`${total}/${accepted}`);
for(const v of ['','00','+1','-1','1\n','1e2',' 1','1.0',1,null,'9'.repeat(10000)])if(checkedPressure(false,v,'1','1','1','1')!==null)throw Error('malformed');
console.error(`JS_PRESSURE_PASS ${total} ${accepted} ${total-accepted} 11 malformed`);
