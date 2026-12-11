import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdtempSync,readFileSync,writeFileSync,existsSync,rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
import {createHash} from 'node:crypto';
const [compilerArg,fixtureArg]=process.argv.slice(2);assert.ok(compilerArg&&fixtureArg);
const compiler=resolve(compilerArg),fixtures=resolve(fixtureArg),tmp=mkdtempSync(join(tmpdir(),'atto-llvm-bool-'));
const input=join(tmp,'guest.atto'),ir=join(tmp,'guest.ll'),exe=join(tmp,'guest');
let runs=0,rejects=0,shared=0;
function run(cmd,args){const r=spawnSync(cmd,args,{encoding:'utf8',timeout:60000,maxBuffer:8*1024*1024});assert.ifError(r.error);assert.equal(r.signal,null);return r;}
function ok(cmd,args){const r=run(cmd,args);assert.equal(r.status,0,r.stderr);return r.stdout;}
function source(a,op,index=0,kind='bool'){return 'fnc selector(): int {return '+index+';} pub fnc main(): void {val Array<'+kind+'> slots = ['+a.join(',')+']; val int index = selector(); '+op+' '+a.map((_,i)=>'stdio.println(slots['+i+']);').join(' ')+' return;}';}
function oracle(a,d=false){const n=a.filter(Boolean).length;const b=[...Array(a.length-n).fill(false),...Array(n).fill(true)];return (d?b.reverse():b).join('\n')+'\n';}
function guest(s,expected,status=0,boolean=true){
 writeFileSync(input,s);ok(compiler,[input,'-o',ir,'--emit-llvm']);
 const text=readFileSync(ir,'utf8');assert.doesNotMatch(text,/\b(?:malloc|calloc|realloc|qsort)\b/);
 if(boolean){assert.match(text,/alloca i8, align 1/);assert.doesNotMatch(text,/alloca i64/);assert.match(text,/declare i32 @puts\(ptr\)/);}
 else assert.match(text,/alloca i64, align 8/);
 for(const level of ['-O0','-O2']){ok('clang',[level,ir,'-o',exe]);const r=run(exe,[]);assert.equal(r.status,status);assert.equal(r.stdout,expected);assert.equal(r.stderr,'');runs++;}
 rmSync(ir);rmSync(exe);
}
function reject(s){writeFileSync(input,s);const r=run(compiler,[input,'-o',ir,'--emit-llvm']);assert.notEqual(r.status,0);assert.ok(!existsSync(ir));rejects++;}
try{
 for(let n=1;n<=5;n++)for(let k=0;k<2**n;k++){const a=Array.from({length:n},(_,i)=>Boolean(k&(1<<i)));guest(source(a,'Boolean.sort(slots);'),oracle(a));guest(source(a,'slots.sort_desc();'),oracle(a,true));}
 const edge=Array.from({length:16},(_,i)=>i%2===0);guest(source(edge,'slots.sort();'),oracle(edge));
 for(const i of [0,1,2]){const a=[true,false,true],b=a.slice();b[i]=false;guest(source(a,'slots[index] = false; slots.sort(); slots.sort_desc();',i),oracle(b,true));}
 for(const i of ['-1','3','9223372036854775807','-9223372036854775808'])guest(source([true,false,true],'slots[index] = false; slots.sort();',i),'',10);
 guest(source([3,-1,2],'Integer.sort(slots);',0,'int'),'-1\n2\n3\n',0,false);
 for(const op of ['Integer.sort(slots);','Boolean.sort(pair);','Boolean.sort(slots,slots);','slots.sort(index);','slots[index] = 0;','slots[index] = -1;','slots.sort_by(index);'])reject(source([true,false],op));
 reject(source([0,true],'slots.sort();'));reject(source([true,0],'slots.sort();',0,'int'));
 reject(source([true,false],'slots.sort();').replace('val Array<bool> slots = [true,false]','const slots = tuple(true,false)'));
 reject(source(Array(17).fill(false),'slots.sort();'));
 for(const n of ['index','selector','slots'])reject(source([true,false],'Boolean.sort(slots);').replaceAll(new RegExp('\\b'+n+'\\b','g'),'Boolean'));
 for(const [id,sha,out] of [
 ['bounded-bool-static-ascending','de5ab2d921a396c3aa39594dd2d538895c78b682','false\nfalse\ntrue\ntrue\n'],
 ['bounded-bool-instance-descending','5e876edd4d639229ffa351d1154f268a0856fef4','true\ntrue\nfalse\nfalse\n'],
 ['bounded-bool-immutable-tuple-reject','339496f8a78c3c19f243f1a53cdb0326f39d4134',null]]){
  const b=readFileSync(join(fixtures,id+'.atto'));assert.equal(createHash('sha1').update('blob '+b.length+'\0').update(b).digest('hex'),sha);if(out===null)reject(b);else guest(b,out);shared++;
 }
 assert.deepEqual([runs,rejects,shared],[270,15,3]);
 console.log('LLVM_BOOLEAN_SORT_PASS native_runs='+runs+' rejects='+rejects+' shared_fixtures='+shared);
}finally{rmSync(tmp,{recursive:true,force:true});}
