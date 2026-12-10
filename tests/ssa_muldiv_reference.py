#!/usr/bin/env python3
"""Independent checked i64 multiplication/division references. Not production Atto."""
import ctypes, itertools, json, subprocess, sys, tempfile
from pathlib import Path

LO, HI = -(1<<63), (1<<63)-1
V = (LO,LO+1,-3037000500,-3037000499,-19,-2,-1,0,1,2,17,3037000499,3037000500,HI-1,HI)
MODES = ('valid','wrapmul','clear')
G = 0x1122334455667788

def oracle(op,a,b,old):
    if op and b == 0: return (0,old)
    n = ((-1 if (a<0)!=(b<0) else 1)*(abs(a)//abs(b))) if op else a*b
    return (1,n) if LO<=n<=HI else (0,old)

def rows():
    return [(op,a,b,old,*oracle(op,a,b,old)) for op,a,b,old in itertools.product((0,1),V,V,(LO,0,HI))]

def llvm(mode):
    reject='store i64 0, ptr %out\n  ' if mode=='clear' else ''
    check='false' if mode=='wrapmul' else '%ov'
    return f'''define i32 @{mode}(i32 %op,i64 %a,i64 %b,ptr %out) {{
entry:
  %div = icmp ne i32 %op,0
  br i1 %div,label %d,label %m
m:
  %pair = call {{i64,i1}} @llvm.smul.with.overflow.i64(i64 %a,i64 %b)
  %mr = extractvalue {{i64,i1}} %pair,0
  %ov = extractvalue {{i64,i1}} %pair,1
  br i1 {check},label %reject,label %mc
mc:
  store i64 %mr,ptr %out
  ret i32 1
d:
  %zero = icmp eq i64 %b,0
  %min = icmp eq i64 %a,-9223372036854775808
  %neg = icmp eq i64 %b,-1
  %badpair = and i1 %min,%neg
  %bad = or i1 %zero,%badpair
  br i1 %bad,label %reject,label %dc
dc:
  %q = sdiv i64 %a,%b
  store i64 %q,ptr %out
  ret i32 1
reject:
  {reject}ret i32 0
}}
'''

def java(mode):
    mul='a*b' if mode=='wrapmul' else 'Math.multiplyExact(a,b)'
    reject='out[1]=0;' if mode=='clear' else ''
    return f'''static int {mode}(int op,long a,long b,long[] out){{
 if(op!=0 && (b==0 || (a==Long.MIN_VALUE && b==-1))){{{reject}return 0;}}
 try{{long r=op==0?{mul}:a/b;out[1]=r;return 1;}}catch(ArithmeticException e){{{reject}return 0;}}
}}'''

def uleb(n):
    out=[]
    while n>=128: out.append((n&127)|128);n>>=7
    return out+[n]
def sleb(n):
    out=[]
    while True:
        b=n&127;n>>=7;done=(n==0 and not b&64) or (n==-1 and b&64)
        out.append(b if done else b|128)
        if done:return out
def vec(items):return uleb(len(items))+[x for i in items for x in i]
def sec(i,b):return [i]+uleb(len(b))+b
def name(s):return uleb(len(s))+list(s.encode())
def wasm():
    g=lambda n:[0x20,n]; st=lambda n:[0x21,n]; k=lambda n:[0x42]+sleb(n)
    store=lambda v:[0x41,8]+v+[0x37,3,0]
    bodies=[]
    for mode in MODES:
        reject=([4,0x40]+(store(k(0)) if mode=='clear' else [])+[0x41,0,0x0f,11])
        # op, a, b; local 3 is result. All dangerous division is guarded.
        b=[1,1,0x7e]+g(0)+[4,0x40]
        b+=g(2)+[0x50]+g(1)+k(LO)+[0x51]+g(2)+k(-1)+[0x51,0x71,0x72]+reject
        b+=g(1)+g(2)+[0x7f]+st(3)+[5]
        b+=g(1)+g(2)+[0x7e]+st(3)
        if mode!='wrapmul':
            # a=0 is safe. r=MIN,a=-1 would trap in the quotient check.
            b+=g(1)+[0x50,0x45,4,0x40]
            b+=g(3)+k(LO)+[0x51]+g(1)+k(-1)+[0x51,0x71]+reject
            b+=g(3)+g(1)+[0x7f]+g(2)+[0x52]+reject+[11]
        b+=[11]+store(g(3))+[0x41,1,11]
        bodies.append(uleb(len(b))+b)
    exports=[name(m)+[0,i] for i,m in enumerate(MODES)]+[name('mem')+[2,0]]
    return bytes([0,97,115,109,1,0,0,0]+sec(1,[1,0x60,3,0x7f,0x7e,0x7e,1,0x7f])+sec(3,[3,0,0,0])+sec(5,[1,0,1])+sec(7,vec(exports))+sec(10,vec(bodies)))

def run(mode):
    data=rows();mul=sum(not ok and not op for op,a,b,old,ok,v in data);div=sum(not ok and op for op,a,b,old,ok,v in data);clear=sum(not ok and old!=0 for op,a,b,old,ok,v in data)
    def report(label,counts):
        if counts!=[0,mul,clear]:raise AssertionError((label,counts,mul,clear))
        print(json.dumps(dict(mode=label,cases=len(data),passed=len(data),mulReject=mul,divReject=div,mutants=counts[1:])),flush=True)
    with tempfile.TemporaryDirectory() as t:
        p=Path(t);(p/'cases.tsv').write_text('\n'.join(' '.join(map(str,r)) for r in data)+'\n')
        if mode in ('llvm','all'):
            ir=p/'ref.ll';ir.write_text('declare {i64,i1} @llvm.smul.with.overflow.i64(i64,i64)\n'+''.join(map(llvm,MODES)))
            for opt in ('-O0','-O2'):
                so=p/f'ref{opt}.so';subprocess.run(['clang','-Werror','-Wno-override-module',opt,'-shared','-fPIC',str(ir),'-o',str(so)],check=True,timeout=60)
                lib=ctypes.CDLL(str(so));counts=[]
                for m in MODES:
                    f=getattr(lib,m);f.argtypes=[ctypes.c_int32,ctypes.c_int64,ctypes.c_int64,ctypes.POINTER(ctypes.c_int64)];f.restype=ctypes.c_int32;bad=0
                    for op,a,b,old,ok,v in data:
                        out=(ctypes.c_int64*3)(G,old,-G);status=f(op,a,b,ctypes.cast(ctypes.byref(out,8),ctypes.POINTER(ctypes.c_int64)));bad+=(status,list(out))!=(ok,[G,v,-G])
                    counts.append(bad)
                report('llvm'+opt,counts)
            subprocess.run(['clang','--target=aarch64-linux-gnu','-Werror','-Wno-override-module','-O2','-c',str(ir),'-o',str(p/'arm.o')],check=True,timeout=60)
            assert int.from_bytes((p/'arm.o').read_bytes()[18:20],'little')==183
            print('AARCH64_COMPILED functions=3 not executed')
        if mode in ('java','all'):
            src='import java.nio.file.*; public class MulDivRef {\n'+'\n'.join(map(java,MODES))+'''
public static void main(String[] args) throws Exception {
 int[] n=new int[3];for(String s:Files.readAllLines(Path.of("cases.tsv"))){String[] f=s.split(" ");int op=Integer.parseInt(f[0]),ok=Integer.parseInt(f[4]);long a=Long.parseLong(f[1]),b=Long.parseLong(f[2]),old=Long.parseLong(f[3]),v=Long.parseLong(f[5]);
 for(int i=0;i<3;i++){long[] out={0x1122334455667788L,old,-0x1122334455667788L};int status=i==0?valid(op,a,b,out):i==1?wrapmul(op,a,b,out):clear(op,a,b,out);if(status!=ok||out[1]!=v||out[0]!=0x1122334455667788L||out[2]!=-0x1122334455667788L)n[i]++;}
 }for(int x:n)System.out.println(x);}}
'''
            (p/'MulDivRef.java').write_text(src);subprocess.run(['javac','-Xlint:all','-Werror','MulDivRef.java'],cwd=p,check=True,timeout=60)
            for flag in ('-Xint','-Xcomp'):report('java'+flag,list(map(int,subprocess.check_output(['java','-Xverify:all',flag,'MulDivRef'],cwd=p,text=True,timeout=90).split())))
        if mode in ('wasm','all'):
            (p/'ref.wasm').write_bytes(wasm());(p/'run.mjs').write_text('''import fs from 'node:fs';
const bytes=fs.readFileSync('ref.wasm');if(!WebAssembly.validate(bytes))throw Error('invalid');
const f=new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;const mem=new DataView(f.mem.buffer),g=0x1122334455667788n,n=[0,0,0];
for(const row of fs.readFileSync('cases.tsv','utf8').trim().split('\\n')){const [op,a,b,old,ok,v]=row.split(' ').map(BigInt);['valid','wrapmul','clear'].forEach((k,i)=>{mem.setBigInt64(0,g,true);mem.setBigInt64(8,old,true);mem.setBigInt64(16,-g,true);const s=f[k](Number(op),a,b);if(s!==Number(ok)||mem.getBigInt64(8,true)!==v||mem.getBigInt64(0,true)!==g||mem.getBigInt64(16,true)!==-g)n[i]++;});}console.log(JSON.stringify(n));''')
            report('wasm',json.loads(subprocess.check_output(['node','run.mjs'],cwd=p,text=True,timeout=60)))

if __name__=='__main__':
    assert len(sys.argv)==2 and sys.argv[1] in ('llvm','java','wasm','all')
    run(sys.argv[1])
