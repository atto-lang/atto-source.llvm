#!/usr/bin/env python3
"""Bounded cyclic phi reference, not production Atto compiler output."""
import ctypes as C, itertools, json, subprocess as S, sys, tempfile
from pathlib import Path
LO,HI=-(1<<63),(1<<63)-1
V=(LO,LO+1,-19,-1,0,1,17,HI)
N=(-1,LO,HI,65,0,1,2,3,4,5,6,7,8,31,32,63,64)
G=0x1122334455667788
OLD=(41,-53,67)
MODES=('valid','sequential','extra')
def oracle(n,a,b,c):
    if not 0<=n<=64:return (0,*OLD)
    t=(a,b,c); return (1,*(t[n%3:]+t[:n%3]))
def rows():return [(n,a,b,c,*oracle(n,a,b,c)) for n,a,b,c in itertools.product(N,V,V,V)]
def llvm(m):
    last='%y' if m=='sequential' else '%x'
    pred='ule' if m=='extra' else 'ult'
    return f'''define i32 @{m}(i64 %n,i64 %a,i64 %b,i64 %c,ptr %out) {{
entry:
  %ok = icmp ule i64 %n,64
  br i1 %ok,label %loop,label %reject
loop:
  %i = phi i64 [0,%entry],[%next,%body]
  %x = phi i64 [%a,%entry],[%y,%body]
  %y = phi i64 [%b,%entry],[%z,%body]
  %z = phi i64 [%c,%entry],[{last},%body]
  %more = icmp {pred} i64 %i,%n
  br i1 %more,label %body,label %commit
body:
  %next = add i64 %i,1
  br label %loop
commit:
  %p1 = getelementptr i64,ptr %out,i64 1
  %p2 = getelementptr i64,ptr %out,i64 2
  store i64 %x,ptr %out
  store i64 %y,ptr %p1
  store i64 %z,ptr %p2
  ret i32 1
reject:
  ret i32 0
}}
'''
def java(m):
    tail='x' if m=='sequential' else 't'
    pred='<=' if m=='extra' else '<'
    return f'''static int {m}(long n,long x,long y,long z,long[] out){{
 if(n<0||n>64)return 0;
 for(long i=0;i{pred}n;i++){{long t=x;x=y;y=z;z={tail};}}
 out[1]=x;out[2]=y;out[3]=z;return 1;
}}'''
def u(n):
    out=[]
    while n>=128:out.append((n&127)|128);n>>=7
    return out+[n]
def s(n):
    out=[]
    while True:
        b=n&127;n>>=7;done=(n==0 and not b&64) or (n==-1 and b&64)
        out.append(b if done else b|128)
        if done:return out
def vec(items):return u(len(items))+[b for item in items for b in item]
def sec(i,b):return [i]+u(len(b))+b
def name(n):return u(len(n))+list(n.encode())
def wasm():
    # i64 params n,x,y,z. Locals i=4 and temporary=5. Unsigned bound rejects negatives.
    g=lambda i:[0x20,i]; st=lambda i:[0x21,i]; k=lambda i:[0x42]+s(i)
    bodies=[]
    for m in MODES:
        b=[1,2,0x7e]+g(0)+k(64)+[0x56,4,0x40,0x41,0,0x0f,11] # i64.gt_u
        b += [2,0x40,3,0x40]+g(4)+g(0)+[0x56 if m=='extra' else 0x5a,0x0d,1] # gt_u / ge_u, br_if exit
        b += g(1)+st(5)+g(2)+st(1)+g(3)+st(2)+g(1 if m=='sequential' else 5)+st(3)
        b += g(4)+k(1)+[0x7c]+st(4)+[0x0c,0,11,11]
        for off,i in [(8,1),(16,2),(24,3)]: b += [0x41,off]+g(i)+[0x37,3,0]
        b += [0x41,1,11]; bodies.append(u(len(b))+b)
    ex=[name(m)+[0,i] for i,m in enumerate(MODES)]+[name('mem')+[2,0]]
    return bytes([0,97,115,109,1,0,0,0]+sec(1,[1,0x60,4,0x7e,0x7e,0x7e,0x7e,1,0x7f])+sec(3,[3,0,0,0])+sec(5,[1,0,1])+sec(7,vec(ex))+sec(10,vec(bodies)))
def run(mode):
    data=rows(); rejected=sum(not r[4] for r in data)
    def mutated(n,a,b,c,m):
        if not 0<=n<=64:return (0,*OLD)
        for _ in range(n+(m=='extra')):a,b,c=b,c,b if m=='sequential' else a
        return (1,a,b,c)
    expected=[0]+[sum(mutated(*r[:4],m)!=tuple(r[4:]) for r in data) for m in MODES[1:]]
    def report(label,bad):
        assert bad==expected,(label,bad,expected)
        print(json.dumps(dict(mode=label,cases=len(data),passed=len(data),rejected=rejected,mutants=bad[1:])),flush=True)
    with tempfile.TemporaryDirectory() as t:
        p=Path(t);(p/'cases.tsv').write_text(''.join(' '.join(map(str,r))+'\n' for r in data))
        if mode in ('llvm','all'):
            ir=p/'ref.ll';ir.write_text(''.join(map(llvm,MODES)))
            for opt in ('-O0','-O2'):
                so=p/f'ref{opt}.so';S.run(['clang','-Werror','-Wno-override-module',opt,'-shared','-fPIC',str(ir),'-o',str(so)],check=True,timeout=60)
                lib=C.CDLL(str(so));bad=[]
                for m in MODES:
                    f=getattr(lib,m);f.argtypes=[C.c_int64]*4+[C.POINTER(C.c_int64)];f.restype=C.c_int32;errors=0
                    for n,a,b,c,ok,x,y,z in data:
                        out=(C.c_int64*5)(G,*OLD,-G);r=f(n,a,b,c,C.cast(C.byref(out,8),C.POINTER(C.c_int64)));errors+=(r,list(out))!=(ok,[G,x,y,z,-G])
                    bad.append(errors)
                report('LLVM'+opt,bad)
            S.run(['clang','--target=aarch64-linux-gnu','-Werror','-Wno-override-module','-O2','-c',str(ir),'-o',str(p/'arm.o')],check=True,timeout=60)
            assert int.from_bytes((p/'arm.o').read_bytes()[18:20],'little')==183
            print('AARCH64 cross-compiled; not executed')
        if mode in ('java','all'):
            src='import java.nio.file.*;public class LoopRef {\n'+'\n'.join(map(java,MODES))+'''
public static void main(String[] args)throws Exception {
 int[] bad=new int[3];for(String line:Files.readAllLines(Path.of("cases.tsv"))){String[] f=line.split(" ");long[] r=new long[8];for(int i=0;i<8;i++)r[i]=Long.parseLong(f[i]);
 for(int m=0;m<3;m++){long[] out={0x1122334455667788L,41,-53,67,-0x1122334455667788L};int s=m==0?valid(r[0],r[1],r[2],r[3],out):m==1?sequential(r[0],r[1],r[2],r[3],out):extra(r[0],r[1],r[2],r[3],out);if(s!=r[4]||out[0]!=0x1122334455667788L||out[1]!=r[5]||out[2]!=r[6]||out[3]!=r[7]||out[4]!=-0x1122334455667788L)bad[m]++;}}
 for(int x:bad)System.out.println(x);}}
'''
            (p/'LoopRef.java').write_text(src);S.run(['javac','-Xlint:all','-Werror','LoopRef.java'],cwd=p,check=True,timeout=60)
            for opt in ('-Xint','-Xcomp'):report('JVM'+opt,list(map(int,S.check_output(['java','-Xverify:all',opt,'LoopRef'],cwd=p,text=True,timeout=90).split())))
        if mode in ('wasm','all'):
            (p/'ref.wasm').write_bytes(wasm());(p/'run.mjs').write_text('''import fs from 'node:fs';const bytes=fs.readFileSync('ref.wasm');if(!WebAssembly.validate(bytes))throw Error('invalid');const f=new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports,v=new DataView(f.mem.buffer),g=0x1122334455667788n,bad=[0,0,0];
for(const line of fs.readFileSync('cases.tsv','utf8').trim().split('\\n')){const [n,a,b,c,ok,x,y,z]=line.split(' ').map(BigInt);['valid','sequential','extra'].forEach((m,i)=>{[g,41n,-53n,67n,-g].forEach((val,j)=>v.setBigInt64(8*j,val,true));const s=f[m](n,a,b,c);if(s!==Number(ok)||[g,x,y,z,-g].some((val,j)=>v.getBigInt64(8*j,true)!==val))bad[i]++;});}console.log(JSON.stringify(bad));''')
            report('Wasm',json.loads(S.check_output(['node','run.mjs'],cwd=p,text=True,timeout=60)))
if __name__=='__main__':
    assert len(sys.argv)==2 and sys.argv[1] in ('all','llvm','java','wasm')
    run(sys.argv[1])
