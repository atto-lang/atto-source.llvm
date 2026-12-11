// Actual Atto source -> LLVM IR -> native guest qualification.
import assert from 'node:assert/strict';
import {writeFileSync,mkdtempSync,rmSync} from 'node:fs';
import {spawnSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join,resolve} from 'node:path';
const compiler=resolve(process.argv[2]??'build/oreslang-llvmc'),clang=process.argv[3]??'clang';
const dir=mkdtempSync(join(tmpdir(),'atto-i32-scale-'));
const MIN=-2147483648n,MAX=2147483647n;
const normal='--experimental-static-checked-i32-v1',optimized='--experimental-static-checked-i32-scale-v1';
const source=(lo,hi,expr)=>`pub fnc main(i32 x): i32 { do if x >= ${lo} && x <= ${hi} then return ${expr}; else return 0; fi }`;
function run(exe,args){const r=spawnSync(exe,args,{encoding:'utf8',timeout:30000,maxBuffer:4*1024*1024});assert.ifError(r.error);return r;}
function ok(r,label){assert.equal(r.signal,null,label);assert.equal(r.status,0,label+' '+r.stderr);return r.stdout;}
const src=join(dir,'guest.atto'),observer=join(dir,'observer.c');
let modules=0,values=0,denials=0,retained=0;
function ir(code,flag){writeFileSync(src,code);return ok(run(compiler,[flag,src]),flag);}
function native(code,id,opt){
    const ll=join(dir,id+'.ll'),obj=join(dir,id+'.o'),renamed=join(dir,id+'-renamed.o'),exe=join(dir,id);
    writeFileSync(ll,code);
    ok(run(clang,[opt,'-Wno-override-module','-x','ir','-c',ll,'-o',obj]),id);
    ok(run('objcopy',['--redefine-sym','main=atto_guard_guest',obj,renamed]),id);
    ok(run(clang,['-std=c11','-Wall','-Wextra','-Werror',observer,renamed,'-o',exe]),id);
    return exe;
}
try {
    writeFileSync(observer,`#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
extern int32_t atto_guard_guest(int32_t);
int main(int argc,char**argv){
 if(argc!=2)return 65;
 char* end;errno=0;intmax_t n=strtoimax(argv[1],&end,10);
 if(errno||end==argv[1]||*end||n<INT32_MIN||n>INT32_MAX)return 65;
 printf("%" PRId32 "\\n",atto_guard_guest((int32_t)n));return 0;
}
`);
    for(let k=1n;k<=30n;k++){
        const m=1n<<k,lo=MIN/m,hi=MAX/m;
        for(const expr of [`x * ${m}`,`${m} * x`]){
            const code=source(lo,hi,expr),a=ir(code,normal),b=ir(code,optimized);modules+=2;
            assert.match(a,/llvm\.smul\.with\.overflow\.i32/);
            assert.doesNotMatch(a,/\bshl i32/);
            assert.match(b,new RegExp('shl i32 [^,]+, '+k+'\\b'));
            assert.match(b,/scale\.trap/);assert.match(b,/llvm\.trap/);
            assert.doesNotMatch(b,/\bshl (?:nsw|nuw)/);
            for(const opt of ['-O0','-O2']){
                const f=native(a,'normal',opt),g=native(b,'optimized',opt);
                for(const x of new Set([MIN,MAX,lo-1n,lo,lo+1n,hi-1n,hi,hi+1n,-1n,0n,1n])){
                    const expected=(x>=lo&&x<=hi?x*m:0n)+'\n';
                    assert.equal(ok(run(f,[String(x)]),'normal guest'),expected);
                    assert.equal(ok(run(g,[String(x)]),'optimized guest'),expected);values++;
                }
            }
            for(const [l,h] of [[lo-1n,hi],[lo,hi+1n]]){
                writeFileSync(src,source(l,h,expr));
                const r=run(compiler,[optimized,src]);
                assert.equal(r.signal,null);assert.equal(r.status,1);assert.equal(r.stdout,'');
                assert.match(r.stderr,/E_CHECKED_I32_UNPROVEN/);denials++;
            }
        }
    }
    for(const expr of ['x * 0','x * 1','x * 3','x * -3','(x + 1) * 2']){
        const code=source(-10n,10n,expr);
        assert.equal(ir(code,normal),ir(code,optimized));retained++;
    }
    const dead='pub fnc main(i32 x): i32 { do if x < -2147483648 then return x * 2; else return 0; fi }';
    assert.equal(ir(dead,normal),ir(dead,optimized));retained++;
    assert.deepEqual([modules,denials,retained],[120,120,6]);assert.ok(values>0);
    console.log(`LLVM_I32_SCALE_EMISSION_PASS modules=${modules} values=${values} static_denials=${denials} retained=${retained}`);
    let negativeModules=0,negativeValues=0,negativeDenials=0;
    for(let k=0n;k<=31n;k++){
        const m=1n<<k,f=-m,lo=-(MAX/m),hi=(-MIN/m)>MAX?MAX:(-MIN/m);
        for(const expr of ['x * '+f,f+' * x']){
            const code=source(lo,hi,expr),a=ir(code,normal),b=ir(code,optimized);negativeModules+=2;
            assert.match(a,/llvm\.smul\.with\.overflow\.i32/);
            if(k>0n)assert.match(b,new RegExp('shl i32 [^,]+, '+k+'\\b'));
            assert.match(b,/\bsub i32 0,/);assert.match(b,/scale\.trap/);
            assert.doesNotMatch(b,/\b(?:shl|sub) (?:nsw|nuw)/);
            for(const opt of ['-O0','-O2']){
                const normalExe=native(a,'negative-normal',opt),optimizedExe=native(b,'negative-optimized',opt);
                for(const x of new Set([MIN,MAX,lo-1n,lo,lo+1n,hi-1n,hi,hi+1n,-1n,0n,1n])){
                    if(x<MIN||x>MAX)continue;
                    const expected=(x>=lo&&x<=hi?x*f:0n)+'\n';
                    assert.equal(ok(run(normalExe,[String(x)]),'negative normal guest'),expected);
                    assert.equal(ok(run(optimizedExe,[String(x)]),'negative optimized guest'),expected);negativeValues++;
                }
            }
            for(const [l,h] of [[lo-1n,hi],[lo,hi+1n]]){
                if(l<MIN||h>MAX)continue;
                writeFileSync(src,source(l,h,expr));
                for(const flag of [normal,optimized]){
                    const r=run(compiler,[flag,src]);
                    assert.equal(r.signal,null);assert.equal(r.status,1);assert.equal(r.stdout,'');
                    assert.match(r.stderr,/E_CHECKED_I32_UNPROVEN/);
                }
                negativeDenials++;
            }
        }
    }
    assert.deepEqual([negativeModules,negativeValues,negativeDenials],[128,1364,126]);
    console.log('LLVM_I32_NEGATIVE_SCALE_EMISSION_PASS modules='+negativeModules+' values='+negativeValues+' static_denials='+negativeDenials);
} finally {rmSync(dir,{recursive:true,force:true});}
