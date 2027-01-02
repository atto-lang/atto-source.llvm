#!/usr/bin/env python3
"""Standalone checked i64 reference, not production Atto lowering."""
import ctypes
import itertools
import json
from pathlib import Path
import subprocess
import sys
import tempfile

LO, HI = -(1 << 63), (1 << 63) - 1
VALUES = (LO, LO+1, -19, -2, -1, 0, 1, 2, 17, HI-1, HI)
MODES = ('valid', 'wrap', 'zero')
GUARDS = (0x1122334455667788, -0x1122334455667788)

def cases():
    rows = []
    for op,a,b,old in itertools.product((0,1),VALUES,VALUES,(LO,0,HI)):
        n = a-b if op else a+b
        ok = int(LO <= n <= HI)
        rows.append((op,a,b,old,ok,n if ok else old))
    return rows

def llvm(mode):
    reject = 'store i64 0, ptr %out\n  ' if mode=='zero' else ''
    test = 'false' if mode=='wrap' else '%overflow'
    return f'''define i32 @{mode}(i32 %op, i64 %a, i64 %b, ptr %out) {{
entry:
  %sub = icmp ne i32 %op, 0
  br i1 %sub, label %s, label %a1
s:
  %sr = call {{i64,i1}} @llvm.ssub.with.overflow.i64(i64 %a, i64 %b)
  br label %join
a1:
  %ar = call {{i64,i1}} @llvm.sadd.with.overflow.i64(i64 %a, i64 %b)
  br label %join
join:
  %pair = phi {{i64,i1}} [ %sr, %s ], [ %ar, %a1 ]
  %r = extractvalue {{i64,i1}} %pair, 0
  %overflow = extractvalue {{i64,i1}} %pair, 1
  br i1 {test}, label %reject, label %commit
reject:
  {reject}ret i32 0
commit:
  store i64 %r, ptr %out
  ret i32 1
}}
'''

def java(mode):
    if mode=='wrap': body='out[1]=op==0?a+b:a-b;return 1;'
    else:
        reject='out[1]=0;' if mode=='zero' else ''
        body=f'try {{long r=op==0?Math.addExact(a,b):Math.subtractExact(a,b);out[1]=r;return 1;}} catch(ArithmeticException e){{{reject}return 0;}}'
    return f'static int {mode}(int op,long a,long b,long[] out){{{body}}}'

def uleb(n):
    out=[]
    while n>=128: out.append((n&127)|128);n>>=7
    return out+[n]

def vec(items): return uleb(len(items))+[x for item in items for x in item]
def sec(i,b): return [i]+uleb(len(b))+b
def name(s): return uleb(len(s))+list(s.encode())

def wasm():
    # op:i32, a/b:i64, result:i64, overflow:i32; memory slot at offset 8.
    g=lambda n:[0x20,n]
    st=lambda n:[0x21,n]
    store=lambda v:[0x41,8]+v+[0x37,3,0]
    bodies=[]
    for mode in MODES:
        b=[2,1,0x7e,1,0x7f]+g(0)+[4,0x40]
        # sub: (a^b)&(a^r) < 0; add: (a^r)&(b^r) < 0
        b+=g(1)+g(2)+[0x7d]+st(3)+g(1)+g(2)+[0x85]+g(1)+g(3)+[0x85,0x83,0x42,0,0x53]+st(4)+[5]
        b+=g(1)+g(2)+[0x7c]+st(3)+g(1)+g(3)+[0x85]+g(2)+g(3)+[0x85,0x83,0x42,0,0x53]+st(4)+[11]
        b+=([0x41,0] if mode=='wrap' else g(4))+[4,0x7f]
        if mode=='zero': b+=store([0x42,0])
        b+=[0x41,0,5]+store(g(3))+[0x41,1,11,11]
        bodies.append(uleb(len(b))+b)
    exports=[name(m)+[0,i] for i,m in enumerate(MODES)]+[name('mem')+[2,0]]
    return bytes([0,97,115,109,1,0,0,0]+sec(1,[1,0x60,3,0x7f,0x7e,0x7e,1,0x7f])+sec(3,[3,0,0,0])+sec(5,[1,0,1])+sec(7,vec(exports))+sec(10,vec(bodies)))

def run(mode):
    rows=cases(); reject=sum(not r[4] for r in rows); zero=sum(not r[4] and r[3]!=0 for r in rows)
    def report(label,counts):
        assert counts==[0,reject,zero],(label,counts,reject,zero)
        print(json.dumps(dict(mode=label,cases=len(rows),passed=len(rows),overflow=reject,mutants=counts[1:])))
    with tempfile.TemporaryDirectory() as tmp:
        p=Path(tmp);(p/'cases.tsv').write_text('\n'.join(' '.join(map(str,r)) for r in rows)+'\n')
        if mode in ('llvm','all'):
            declarations='declare {i64,i1} @llvm.sadd.with.overflow.i64(i64,i64)\ndeclare {i64,i1} @llvm.ssub.with.overflow.i64(i64,i64)\n'
            ir=p/'ref.ll';ir.write_text(declarations+''.join(map(llvm,MODES)))
            for opt in ('-O0','-O2'):
                so=p/f'ref{opt}.so';subprocess.run(['clang','-Werror','-Wno-override-module',opt,'-shared','-fPIC',str(ir),'-o',str(so)],check=True,timeout=60)
                lib=ctypes.CDLL(str(so));counts=[]
                for m in MODES:
                    f=getattr(lib,m);f.argtypes=[ctypes.c_int32,ctypes.c_int64,ctypes.c_int64,ctypes.POINTER(ctypes.c_int64)];f.restype=ctypes.c_int32
                    bad=0
                    for op,a,b,old,ok,value in rows:
                        out=(ctypes.c_int64*3)(GUARDS[0],old,GUARDS[1]);ptr=ctypes.cast(ctypes.byref(out,8),ctypes.POINTER(ctypes.c_int64));status=f(op,a,b,ptr)
                        bad+=(status,list(out))!=(ok,[GUARDS[0],value,GUARDS[1]])
                    counts.append(bad)
                report('llvm'+opt,counts)
            subprocess.run(['clang','--target=aarch64-linux-gnu','-Werror','-Wno-override-module','-O2','-c',str(ir),'-o',str(p/'arm.o')],check=True,timeout=60)
            assert int.from_bytes((p/'arm.o').read_bytes()[18:20],'little')==183
            print('AARCH64_COMPILED functions=3 not executed')
        if mode in ('java','all'):
            src='import java.nio.file.*; public class CheckedRef {\n'+'\n'.join(map(java,MODES))+'''
public static void main(String[] args) throws Exception {
 int[] n=new int[3];for(String s:Files.readAllLines(Path.of("cases.tsv"))){String[] f=s.split(" ");int op=Integer.parseInt(f[0]),ok=Integer.parseInt(f[4]);long a=Long.parseLong(f[1]),b=Long.parseLong(f[2]),old=Long.parseLong(f[3]),value=Long.parseLong(f[5]);
 for(int i=0;i<3;i++){long[] out={0x1122334455667788L,old,-0x1122334455667788L};int status=i==0?valid(op,a,b,out):i==1?wrap(op,a,b,out):zero(op,a,b,out);if(status!=ok||out[1]!=value||out[0]!=0x1122334455667788L||out[2]!=-0x1122334455667788L)n[i]++;}
 }for(int x:n)System.out.println(x);}}
'''
            (p/'CheckedRef.java').write_text(src);subprocess.run(['javac','-Xlint:all','-Werror','CheckedRef.java'],cwd=p,check=True,timeout=60)
            for flag in ('-Xint','-Xcomp'):
                report('java'+flag,list(map(int,subprocess.check_output(['java','-Xverify:all',flag,'CheckedRef'],cwd=p,text=True,timeout=90).split())))
        if mode in ('wasm','all'):
            (p/'ref.wasm').write_bytes(wasm());(p/'run.mjs').write_text('''import fs from 'node:fs';
const bytes=fs.readFileSync('ref.wasm');if(!WebAssembly.validate(bytes))throw Error('invalid');
const f=new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;const mem=new DataView(f.mem.buffer);const g=0x1122334455667788n,n=[0,0,0];
for(const row of fs.readFileSync('cases.tsv','utf8').trim().split('\\n')){const [op,a,b,old,ok,value]=row.split(' ').map(BigInt);['valid','wrap','zero'].forEach((k,i)=>{mem.setBigInt64(0,g,true);mem.setBigInt64(8,old,true);mem.setBigInt64(16,-g,true);const s=f[k](Number(op),a,b);if(s!==Number(ok)||mem.getBigInt64(8,true)!==value||mem.getBigInt64(0,true)!==g||mem.getBigInt64(16,true)!==-g)n[i]++;});}console.log(JSON.stringify(n));''')
            report('wasm',json.loads(subprocess.check_output(['node','run.mjs'],cwd=p,text=True,timeout=60)))

if __name__=='__main__':
    assert len(sys.argv)==2 and sys.argv[1] in ('llvm','java','wasm','all')
    run(sys.argv[1])
