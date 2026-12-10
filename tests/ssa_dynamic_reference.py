#!/usr/bin/env python3
"""Runtime-input scalar diamond reference; not production Atto compilation."""
import ctypes
import itertools
import json
import pathlib
import subprocess
import sys
import tempfile

MASK = (1 << 64) - 1
VALUES = (0, 1, -1, 17, -19, -(1 << 63), (1 << 63) - 1, 0x123456789abcdef)
FLAGS = (0, 1, 2, -1, -(1 << 63), (1 << 63) - 1)
MODES = ('valid', 'invert_first', 'omit_phi', 'invert_second')

def signed(n):
    n &= MASK
    return n if n < 1 << 63 else n - (1 << 64)

def oracle(c, d, a, b):
    x, y = (a, b) if c & 1 else (b, a)
    return signed(x + y if d & 1 else x - y)

def fixtures():
    return [(c, d, a, b, oracle(c, d, a, b))
            for c, d, a, b in itertools.product(FLAGS, FLAGS, VALUES, VALUES)]

def expected_counts(rows):
    return [sum(oracle(c ^ 1, d, a, b) != e for c,d,a,b,e in rows),
            sum(signed((b if c & 1 else a) * (1 if d & 1 else -1)) != e for c,d,a,b,e in rows),
            sum(oracle(c, d ^ 1, a, b) != e for c,d,a,b,e in rows)]

def llvm(mode):
    first = 'no, label %yes' if mode == 'invert_first' else 'yes, label %no'
    second = 'sub, label %add' if mode == 'invert_second' else 'add, label %sub'
    x = '0' if mode == 'omit_phi' else '%x'
    return f'''define i64 @{mode}(i64 %c, i64 %d, i64 %a, i64 %b) {{
entry:
  %cbit = trunc i64 %c to i1
  br i1 %cbit, label %{first}
yes:
  br label %join
no:
  br label %join
join:
  %x = phi i64 [ %a, %yes ], [ %b, %no ]
  %y = phi i64 [ %b, %yes ], [ %a, %no ]
  %dbit = trunc i64 %d to i1
  br i1 %dbit, label %{second}
add:
  %sum = add i64 {x}, %y
  ret i64 %sum
sub:
  %diff = sub i64 {x}, %y
  ret i64 %diff
}}
'''

def java(mode):
    first = '==0' if mode == 'invert_first' else '!=0'
    second = '==0' if mode == 'invert_second' else '!=0'
    x = '0L' if mode == 'omit_phi' else 'x'
    return f'''static long {mode}(long c,long d,long a,long b) {{
 long x,y; if((c&1L){first}){{x=a;y=b;}}else{{x=b;y=a;}}
 return (d&1L){second} ? {x}+y : {x}-y;
}}'''

def uleb(n):
    assert n >= 0
    out = []
    while n >= 128:
        out.append((n & 127) | 128); n >>= 7
    return out + [n]

def vec(items):
    return uleb(len(items)) + [b for item in items for b in item]

def sec(i, data): return [i] + uleb(len(data)) + data

def wasm():
    # Params 0..3 are i64; locals 4,5 hold the two selected phi payloads.
    get = lambda n: [0x20, n]
    set_ = lambda n: [0x21, n]
    flag = lambda n: get(n) + [0x42,1,0x83,0xa7]  # i64.and, i32.wrap_i64
    bodies = []
    for mode in MODES:
        b = [1,2,0x7e] + flag(0)
        if mode == 'invert_first': b += [0x45]
        b += [4,0x40] + get(2)+set_(4)+get(3)+set_(5)+[5]+get(3)+set_(4)+get(2)+set_(5)+[11]
        b += flag(1)
        if mode == 'invert_second': b += [0x45]
        x = [0x42,0] if mode == 'omit_phi' else get(4)
        b += [4,0x7e]+x+get(5)+[0x7c,5]+x+get(5)+[0x7d,11,11]
        bodies.append(uleb(len(b))+b)
    exports = [uleb(len(n))+list(n.encode())+[0,i] for i,n in enumerate(MODES)]
    return bytes([0,97,115,109,1,0,0,0]+sec(1,[1,0x60,4,0x7e,0x7e,0x7e,0x7e,1,0x7e])+sec(3,[4,0,0,0,0])+sec(7,vec(exports))+sec(10,vec(bodies)))

def run(mode):
    rows=fixtures(); expected=expected_counts(rows)
    with tempfile.TemporaryDirectory() as temp:
        p=pathlib.Path(temp)
        (p/'cases.tsv').write_text('\n'.join(' '.join(map(str,r)) for r in rows)+'\n')
        def report(label, counts):
            assert counts == [0]+expected, (label,counts,expected)
            print(json.dumps({'mode':label,'cases':len(rows),'passed':len(rows),'mutants':counts[1:]}))
        if mode in ('llvm','all'):
            (p/'ref.ll').write_text(''.join(map(llvm,MODES)))
            for opt in ('-O0','-O2'):
                so=p/f'ref{opt}.so'
                subprocess.run(['clang','-Werror','-Wno-override-module',opt,'-shared','-fPIC',str(p/'ref.ll'),'-o',str(so)],check=True)
                lib=ctypes.CDLL(str(so)); counts=[]
                for m in MODES:
                    f=getattr(lib,m);f.argtypes=[ctypes.c_int64]*4;f.restype=ctypes.c_int64
                    counts.append(sum(f(c,d,a,b)!=e for c,d,a,b,e in rows))
                report('llvm'+opt,counts)
            subprocess.run(['clang','--target=aarch64-linux-gnu','-Werror','-Wno-override-module','-O2','-c',str(p/'ref.ll'),'-o',str(p/'ref.arm.o')],check=True)
            assert int.from_bytes((p/'ref.arm.o').read_bytes()[18:20],'little')==183
            print('AARCH64_COMPILED functions=4 not executed')
        if mode in ('java','all'):
            src='import java.nio.file.*; public class DynamicRef {\n'+ '\n'.join(map(java,MODES)) + '''
 public static void main(String[] args) throws Exception {
 int[] n=new int[4]; for(String s:Files.readAllLines(Path.of("cases.tsv"))) {
 String[] f=s.split(" ");long c=Long.parseLong(f[0]),d=Long.parseLong(f[1]),a=Long.parseLong(f[2]),b=Long.parseLong(f[3]),e=Long.parseLong(f[4]);
 long[] out={valid(c,d,a,b),invert_first(c,d,a,b),omit_phi(c,d,a,b),invert_second(c,d,a,b)};
 for(int i=0;i<4;i++)if(out[i]!=e)n[i]++;
 } for(int x:n)System.out.println(x); }
}'''
            (p/'DynamicRef.java').write_text(src)
            subprocess.run(['javac','-Xlint:all','-Werror','DynamicRef.java'],cwd=p,check=True)
            for flag in ('-Xint','-Xcomp'):
                out=subprocess.check_output(['java','-Xverify:all',flag,'DynamicRef'],cwd=p,text=True,timeout=90)
                report('java'+flag,list(map(int,out.split())))
        if mode in ('wasm','all'):
            (p/'ref.wasm').write_bytes(wasm())
            (p/'run.mjs').write_text('''import fs from 'node:fs';
const bytes=fs.readFileSync('ref.wasm');if(!WebAssembly.validate(bytes))throw Error('invalid');
const f=new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
const names=['valid','invert_first','omit_phi','invert_second'];const n=[0,0,0,0];
for(const row of fs.readFileSync('cases.tsv','utf8').trim().split('\\n')){const [c,d,a,b,e]=row.split(' ').map(BigInt);names.forEach((k,i)=>{if(f[k](c,d,a,b)!==e)n[i]++;});}console.log(JSON.stringify(n));''')
            report('wasm',json.loads(subprocess.check_output(['node','run.mjs'],cwd=p,text=True)))

if __name__=='__main__':
    assert len(sys.argv)==2 and sys.argv[1] in ('llvm','java','wasm','all')
    run(sys.argv[1])
