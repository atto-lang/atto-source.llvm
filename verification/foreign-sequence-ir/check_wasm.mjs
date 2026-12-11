import {readFileSync} from 'node:fs';
const {instance}=await WebAssembly.instantiate(readFileSync(process.argv[2]));
const {run_sequence,sequence_output,sequence_trace,sequence_commits}=instance.exports;
const lo=-(1n<<63n), hi=(1n<<63n)-1n;
const v=[lo,lo+1n,-65536n,-42n,-1n,0n,1n,42n,65536n,hi-1n,hi];
let count=0,failures=0;
for(const a of v)for(const b of v)for(const p of [lo,12345n,hi]) {
  const ok=a!==lo&&b!==lo;
  const x=a<0n?-a:a,y=b<0n?-b:b;
  const expected=ok?(x>y?x:y):p;
  const trace=a===lo?1:12;
  const result=run_sequence(a,b,p),out=sequence_output(),t=sequence_trace(),commits=sequence_commits();
  if(result!==Number(ok)||out!==expected||t!==trace||commits!==Number(ok))throw Error(`mismatch ${a},${b},${p}`);
  console.log(`${a},${b},${p},${result},${out},${t},${commits}`);
  count++;failures+=Number(!ok);
}
console.error(`cases=${count} failures=${failures}`);
