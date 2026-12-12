// Shared signed-i64 corpus: seven cuts, six arm orders, eleven subjects.
// Expected results are direct comparisons, not interval normalization.
import assert from 'node:assert/strict';
import {mkdtemp, readFile, writeFile, rm} from 'node:fs/promises';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const MIN = -(1n << 63n), MAX = (1n << 63n) - 1n;
const cuts = [MIN+1n,-4294967297n,-1n,0n,1n,4294967297n,MAX-1n];
const subjects = [MIN,MIN+1n,-4294967297n,-4294967296n,-1n,0n,1n,4294967296n,4294967297n,MAX-1n,MAX];
const orders = [[0,1,2],[0,2,1],[1,0,2],[1,2,0],[2,0,1],[2,1,0]];
const ops = ['Below','Exactly','Above'];
const decl = 'define enum P as Below(int limit) -> on < limit Exactly(int x) -> on x Above(int limit) -> on > limit end ';
const classify = (x, cut) => x < cut ? 0n : x === cut ? 1n : 2n;
function guest(cut, order, values) {
  const arms = order.map(i => `P.${ops[i]}(${cut}) -> ${i}`).join(', ');
  const terms = values.map((x,i) => `(classify(${x}) * ${3n**BigInt(i)})`);
  const source = decl + `fnc classify(int x): int { return match<int> x over ${arms} end; } pub fnc main(): int { return ${terms.join(' + ')}; }`;
  const expected = values.reduce((sum,x,i) => sum + classify(x,cut)*3n**BigInt(i),0n);
  return {source, expected};
}
function run(command, args, expectedStatus, label) {
  const result = spawnSync(command,args,{encoding:'utf8',timeout:30000,maxBuffer:4*1024*1024});
  assert.ifError(result.error);
  assert.equal(result.signal,null,label);
  assert.equal(result.status,expectedStatus,`${label}: ${result.stderr}`);
  return result;
}

const compiler=process.env.ATTO_LLVM_COMPILER || 'target/release/atto-llvm';
const clang=process.env.CLANG || 'clang';
// Five ternary digits fit the unsigned process-exit byte: 3^5-1 = 242.
// Keep expected exit values in range, and separately check full-width equality
// in guest code before returning the sentinel 42.
const chunks=[subjects.slice(0,5),subjects.slice(5,10),subjects.slice(10)];
const dir=await mkdtemp(join(tmpdir(),'atto-named-range-native-'));
let programs=0, checks=0;
try {
  for (const cut of cuts) for (const order of orders) for (const values of chunks) {
    const {source,expected}=guest(cut,order,values);
    assert.ok(expected>=0n && expected<=242n);
    const input=join(dir,programs+'.atto'), ir=join(dir,programs+'.ll'), repeat=join(dir,programs+'-repeat.ll');
    // Do not rely on the OS's low-eight-bit exit code as a full-width oracle.
    const guarded = source.replace('pub fnc main(): int { return ', 'fnc actual(): int { return ') +
      ` pub fnc main(): int { return match<int> actual() over on ${expected} -> 42, on _ -> 0 end; }`;
    await writeFile(input,guarded);
    run(compiler,[input,'-o',ir,'--emit-llvm'],0,source);
    run(compiler,[input,'-o',repeat,'--emit-llvm'],0,source);
    assert.deepEqual(await readFile(ir),await readFile(repeat),'nondeterministic IR');
    for (const opt of ['-O0','-O2']) {
      const executable=join(dir,programs+opt);
      run(clang,['-x','ir',opt,'-o',executable,ir],0,source);
      const executed=run(executable,[],42,`${opt}: ${source}`);
      assert.equal(executed.stdout,'',source);
      assert.equal(executed.stderr,'',source);
      checks+=values.length;
    }
    programs++;
  }
  assert.equal(programs,126); assert.equal(checks,924);
  console.log('NAMED_RANGE_NATIVE_GUEST_PASS programs=126 comparisons=924 profiles=O0,O2');
} finally { await rm(dir,{recursive:true,force:true}); }
