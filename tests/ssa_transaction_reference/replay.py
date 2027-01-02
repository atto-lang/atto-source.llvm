#!/usr/bin/env python3
"""Reproducible cross-runtime transaction reference. No production compiler claims."""
import ctypes as C,itertools,json,subprocess as S,tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parent
LO,HI=-(1<<63),(1<<63)-1
V=(LO,LO+1,-3037000500,-3037000499,-2,-1,0,1,2,3037000499,3037000500,HI-1,HI)
G=0x1122334455667788
rows=[]; first=late=earlymut=clearmut=0
for a,b,c,p,q in itertools.product(V,V,V,(LO,0,HI),(LO,0,HI)):
 x=a*b
 if not LO<=x<=HI: first+=1;ok=0;x,y=p,q
 elif c==0 or (x==LO and c==-1):
  late+=1;earlymut+=x!=p;clearmut+=q!=0;ok=0;x,y=p,q
 else:ok=1;y=(-1 if (x<0)!=(c<0) else 1)*(abs(x)//abs(c))
 rows.append((a,b,c,p,q,ok,x,y))
expected=[len(rows),0,earlymut,clearmut]
def report(mode,observed):
 assert observed==expected,(mode,observed,expected)
 print(json.dumps(dict(mode=mode,cases=len(rows),first_reject=first,late_reject=late,passed=len(rows),mutants=observed[2:])),flush=True)
def cmd(args,**kw):return S.run(args,check=True,timeout=90,**kw)
with tempfile.TemporaryDirectory() as td:
 p=Path(td);data=p/'cases.tsv';data.write_text(''.join(' '.join(map(str,r))+'\n' for r in rows))
 for opt in ('-O0','-O2'):
  so=p/f'lib{opt}.so';cmd(['clang','-std=c11','-Wall','-Wextra','-Werror',opt,'-shared','-fPIC',str(ROOT/'transaction.c'),'-o',str(so)])
  f=C.CDLL(str(so)).transact;f.argtypes=[C.c_int64]*3+[C.POINTER(C.c_int64),C.c_int];f.restype=C.c_int
  bad=[0,0,0]
  for a,b,c,p0,q0,ok,x,y in rows:
   for m in range(3):
    out=(C.c_int64*4)(G,p0,q0,-G);r=f(a,b,c,C.cast(C.byref(out,8),C.POINTER(C.c_int64)),m);bad[m]+=(r,list(out))!=(ok,[G,x,y,-G])
  report('LLVM'+opt,[len(rows)]+bad)
 cmd(['javac','-Xlint:all','-Werror','-d',td,str(ROOT/'Transaction.java')])
 for flag in ('-Xint','-Xcomp'):
  report('JVM'+flag,list(map(int,S.check_output(['java','-Xverify:all',flag,'-cp',td,'Transaction',str(data)],timeout=90,text=True).split())))
 cmd(['clang','--target=wasm32','-O2','-nostdlib','-Wl,--no-entry','-Wl,--export=run','-Wl,--export=buffer','-Wl,--export-memory',str(ROOT/'transaction.c'),'-o',str(p/'ref.wasm')])
 (p/'run.mjs').write_text('''import fs from 'node:fs';
const bytes=fs.readFileSync('ref.wasm');if(!WebAssembly.validate(bytes))throw Error('invalid');
const f=new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports,view=new DataView(f.memory.buffer),base=f.buffer(),g=0x1122334455667788n;let total=0,bad=[0,0,0];
for(const line of fs.readFileSync('cases.tsv','utf8').trim().split('\\n')){const [a,b,c,p,q,ok,x,y]=line.split(' ').map(BigInt);for(let m=0;m<3;m++){[g,p,q,-g].forEach((v,i)=>view.setBigInt64(base+i*8,v,true));let s=f.run(a,b,c,m);if(s!==Number(ok)||[g,x,y,-g].some((v,i)=>view.getBigInt64(base+i*8,true)!==v))bad[m]++;}total++;}console.log(JSON.stringify([total,...bad]));''')
 report('Wasm',json.loads(S.check_output(['node','run.mjs'],cwd=td,text=True,timeout=60)))
 cmd(['clang','--target=aarch64-linux-gnu','-O2','-ffreestanding','-c',str(ROOT/'transaction.c'),'-o',str(p/'arm.o')]);assert int.from_bytes((p/'arm.o').read_bytes()[18:20],'little')==183
 print('AARCH64 cross-compiled; not executed')
