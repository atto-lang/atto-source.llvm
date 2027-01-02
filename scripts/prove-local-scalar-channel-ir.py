#!/usr/bin/env python3
"""Symbolic transition refinement of actual emitted scalar FIFO helper IR.

Closed instruction subset, sequential initialized private ring, valid cap 1..16.
No claim about source completeness, LLVM optimizer, concurrency or pointer ABI.
"""
import argparse
import ctypes
import ctypes.util
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

FIELDS = ('cells', 'head', 'tail', 'count', 'closed')
TYPES = {'cells': '(Array (_ BitVec 64) (_ BitVec 64))', 'head': '(_ BitVec 64)',
         'tail': '(_ BitVec 64)', 'count': '(_ BitVec 64)', 'closed': 'Bool'}
HELPERS = {'try_send': 'i8', 'try_read': '{ i8, i64 }', 'close_ring': 'void'}

def bv(n, width=64): return f'(_ bv{int(n) % (1 << width)} {width})'
def call(op, *args): return '(' + ' '.join((op, *args)) + ')'
def eq(a,b): return call('=', a,b)
def neg(a): return call('not',a)
def either(a,b,c): return call('ite',a,b,c)
def nxt(i, cap): return either(eq(i,bv(cap-1)),bv(0),call('bvadd',i,bv(1)))

def invariant(m, cap):
    h,t,n,c = (m[k] for k in FIELDS[1:])
    return call('and', call('bvult',h,bv(cap)),call('bvult',t,bv(cap)),
                call('bvule',n,bv(cap)),eq(t,call('bvurem',call('bvadd',h,n),bv(cap))))

def blocks(ir, name):
    params = {'try_send': 'ptr %ring, i64 %cap, i64 %value',
              'try_read': 'ptr %ring, i64 %cap', 'close_ring': 'ptr %ring'}[name]
    header = f'define internal {HELPERS[name]} @{name}({params}) {{\n'
    if ir.count(header)!=1: raise ValueError('helper signature drift: '+name)
    body=ir.split(header)[1].split('\n}',1)[0]
    result={}; label=None
    for line in body.splitlines():
        line=line.strip()
        if re.fullmatch(r'[a-z_]+:',line):
            label=line[:-1]
            if label in result: raise ValueError('duplicate block')
            result[label]=[]
        elif line:
            if label is None: raise ValueError('missing block label')
            result[label].append(line)
    if 'entry' not in result: raise ValueError('missing entry')
    return result

def paths(ir, name, cap):
    cfg=blocks(ir,name); seen=set(); out=[]
    def visit(label, env, mem, conditions, safety, visited):
        if label in visited or label not in cfg: raise ValueError('invalid/cyclic CFG')
        seen.add(label); visited=visited|{label}; env=dict(env); mem=dict(mem)
        conditions=list(conditions); safety=list(safety)
        def operand(s,ty):
            if s.startswith('%'):
                value=env[s]
                if value[0]!=ty: raise ValueError('operand type mismatch: '+s)
                return value[1]
            if ty=='i1' and s in ('true','false'): return s
            if ty in ('i8','i64') and re.fullmatch(r'-?\d+',s): return bv(s,int(ty[1:]))
            raise ValueError('unsupported operand: '+s)
        def pointer(s):
            field,index=operand(s,'ptr')
            if field=='cells': safety.append(call('bvult',index,bv(cap)))
            return field,index
        def bind(var,ty,val):
            if var in env: raise ValueError('duplicate SSA definition')
            env[var]=(ty,val)
        for i,line in enumerate(cfg[label]):
            def match(p): return re.fullmatch(p,line)
            def terminal():
                if i!=len(cfg[label])-1: raise ValueError('instructions after terminator')
            if m:=match(r'(%\w+) = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 ([1-4])'):
                bind(m[1],'ptr',(FIELDS[int(m[2])],None))
            elif m:=match(r'(%\w+) = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 0, i64 (\S+)'):
                ix=operand(m[2],'i64'); safety.append(call('bvult',ix,bv(cap))); bind(m[1],'ptr',('cells',ix))
            elif m:=match(r'(%\w+) = load (i1|i64), ptr (%\w+), align (1|8)'):
                f,ix=pointer(m[3]); ty='i1' if f=='closed' else 'i64'
                if (m[2],m[4])!=(ty,'1' if ty=='i1' else '8'): raise ValueError('load type/alignment')
                bind(m[1],ty,call('select',mem[f],ix) if ix is not None else mem[f])
            elif m:=match(r'store (i1|i64) (\S+), ptr (%\w+), align (1|8)'):
                f,ix=pointer(m[3]); ty='i1' if f=='closed' else 'i64'
                if (m[1],m[4])!=(ty,'1' if ty=='i1' else '8'): raise ValueError('store type/alignment')
                v=operand(m[2],ty);mem[f]=call('store',mem[f],ix,v) if ix is not None else v
            elif m:=match(r'(%\w+) = (add|sub|urem) i64 (\S+), (\S+)'):
                a,b=operand(m[3],'i64'),operand(m[4],'i64'); op={'add':'bvadd','sub':'bvsub','urem':'bvurem'}[m[2]]
                if m[2]=='urem': safety.append(neg(eq(b,bv(0))))
                bind(m[1],'i64',call(op,a,b))
            elif m:=match(r'(%\w+) = icmp eq (i8|i64) (\S+), (\S+)'):
                bind(m[1],'i1',eq(operand(m[3],m[2]),operand(m[4],m[2])))
            elif m:=match(r'(%\w+) = select i1 (\S+), i8 (\S+), i8 (\S+)'):
                bind(m[1],'i8',either(operand(m[2],'i1'),operand(m[3],'i8'),operand(m[4],'i8')))
            elif m:=match(r'(%\w+) = insertvalue \{ i8, i64 \} zeroinitializer, (i8|i64) (\S+), ([01])'):
                idx=int(m[4]); ty=('i8','i64')[idx]
                if m[2]!=ty: raise ValueError('insertvalue type')
                v=[bv(0,8),bv(0)]; v[idx]=operand(m[3],ty);bind(m[1],'pair',tuple(v))
            elif m:=match(r'br i1 (\S+), label %([a-z_]+), label %([a-z_]+)'):
                terminal();cond=operand(m[1],'i1');visit(m[2],env,mem,conditions+[cond],safety,visited);visit(m[3],env,mem,conditions+[neg(cond)],safety,visited);return
            elif m:=match(r'ret i8 (\S+)'):
                terminal()
                if name!='try_send': raise ValueError('return type')
                out.append((conditions,safety,mem,(operand(m[1],'i8'),)));return
            elif m:=match(r'ret \{ i8, i64 \} (%\w+)'):
                terminal()
                if name!='try_read': raise ValueError('return type')
                out.append((conditions,safety,mem,operand(m[1],'pair')));return
            elif line=='ret void':
                terminal()
                if name!='close_ring': raise ValueError('return type')
                out.append((conditions,safety,mem,()));return
            else: raise ValueError('unmodeled IR: '+line)
        raise ValueError('missing terminator')
    visit('entry',{'%cap':('i64',bv(cap)), **({'%value':('i64','payload')} if name=='try_send' else {})},dict(zip(FIELDS,FIELDS)),[],[],set())
    if seen!=set(cfg): raise ValueError('unreachable blocks')
    return out

def oracle(name,cap):
    m=dict(zip(FIELDS,FIELDS)); h,t,n,c=(m[k] for k in FIELDS[1:]); out=()
    if name=='try_send':
        full=eq(n,bv(cap)); admit=call('and',neg(c),neg(full))
        m['cells']=either(admit,call('store','cells',t,'payload'),'cells')
        m['tail']=either(admit,nxt(t,cap),t);m['count']=either(admit,call('bvadd',n,bv(1)),n)
        out=(either(c,bv(2,8),either(full,bv(1,8),bv(0,8))),)
    elif name=='try_read':
        empty=eq(n,bv(0));m['head']=either(empty,h,nxt(h,cap));m['count']=either(empty,n,call('bvsub',n,bv(1)))
        out=(either(empty,either(c,bv(2,8),bv(1,8)),bv(0,8)),either(empty,bv(0),call('select','cells',h)))
    elif name=='close_ring': m['closed']='true'
    else: raise ValueError(name)
    return m,out

def query(ir,name,cap):
    old=dict(zip(FIELDS,FIELDS)); expected,ret=oracle(name,cap); ps=paths(ir,name,cap)
    bad=[]; guards=[]
    for cond,safety,mem,out in ps:
        guard=call('and',*cond) if cond else 'true';guards.append(guard)
        checks=[*safety,invariant(mem,cap),*(eq(mem[k],expected[k]) for k in FIELDS),*(eq(a,b) for a,b in zip(out,ret,strict=True))]
        bad.append(call('and',guard,neg(call('and',*checks))))
    # Every input must hit a terminal, and no two symbolic paths may overlap.
    bad.append(neg(call('or',*guards)))
    bad.extend(call('and',a,b) for i,a in enumerate(guards) for b in guards[i+1:])
    decls='\n'.join(f'(declare-const {k} {v})' for k,v in TYPES.items())
    return '(set-logic QF_AUFBV)\n(set-option :timeout 10000)\n'+decls+'\n(declare-const payload (_ BitVec 64))\n'+f'(assert {invariant(old,cap)})\n(assert {call("or",*bad)})\n(check-sat)\n'

class Solver:
    def __init__(self):
        self.exe=shutil.which('z3'); self.lib=None
        if not self.exe:
            path=ctypes.util.find_library('z3')
            if not path: raise RuntimeError('Z3 executable or shared library required')
            z=self.lib=ctypes.CDLL(path)
            for name,args,ret in [('Z3_mk_config',[],ctypes.c_void_p),('Z3_mk_context',[ctypes.c_void_p],ctypes.c_void_p),('Z3_del_config',[ctypes.c_void_p],None),('Z3_del_context',[ctypes.c_void_p],None),('Z3_eval_smtlib2_string',[ctypes.c_void_p,ctypes.c_char_p],ctypes.c_char_p)]:
                fn=getattr(z,name);fn.argtypes=args;fn.restype=ret
    def check(self,smt):
        if self.exe:
            result=subprocess.run([self.exe,'-in','-smt2'],input=smt,text=True,capture_output=True,timeout=15,check=True).stdout.strip()
        else:
            z=self.lib; cfg=z.Z3_mk_config(); ctx=z.Z3_mk_context(cfg);z.Z3_del_config(cfg)
            try: result=z.Z3_eval_smtlib2_string(ctx,smt.encode()).decode().strip()
            finally: z.Z3_del_context(ctx)
        if result not in ('sat','unsat'): raise RuntimeError('solver did not decide: '+result)
        return result

def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('--compiler',type=Path,required=True);p.add_argument('--verifier',choices=('llvm-tools','llvmlite'),default='llvm-tools');args=p.parse_args()
    with tempfile.TemporaryDirectory() as d:
        src=Path(d)/'probe.atto';src.write_text('pub suspends fnc main(): int using io, suspend { return 42; }\n')
        r=subprocess.run([str(args.compiler.resolve(strict=True)),'--local-scalar-channel-ir-v1',str(src)],capture_output=True,text=True,timeout=10,check=True)
        if r.stderr or not r.stdout: raise RuntimeError('compiler did not produce clean IR')
        ir=r.stdout
        ll=Path(d)/'probe.ll'; ll.write_text(ir)
        if args.verifier=='llvmlite':
            import llvmlite.binding as llvm
            llvm.parse_assembly(ir).verify()
        else:
            bc=Path(d)/'probe.bc'
            subprocess.run(['llvm-as',str(ll),'-o',str(bc)],check=True,timeout=30)
            subprocess.run(['opt','-passes=verify','-disable-output',str(bc)],check=True,timeout=30)
    if ir.count('%Ring = type { [16 x i64], i64, i64, i64, i1 }')!=1: raise ValueError('ring layout drift')
    solver=Solver(); total=0
    for cap in range(1,17):
        decls='\n'.join(f'(declare-const {k} {v})' for k,v in TYPES.items())
        valid=invariant(dict(zip(FIELDS,FIELDS)),cap)
        if solver.check('(set-logic QF_AUFBV)\n'+decls+'\n'+f'(assert {valid})\n(check-sat)\n')!='sat':
            raise RuntimeError('vacuous invariant')
        for name in HELPERS:
            result=solver.check(query(ir,name,cap))
            if result!='unsat': raise RuntimeError(f'{name} cap={cap}: {result}')
            total+=1
        print(f'SYMBOLIC_FIFO_CAPACITY_PASS capacity={cap} obligations=3',flush=True)
    # Only mutate emitted helper instructions, not the independent oracle.
    mutants=[('try_send','br i1 %closed, label %reject_closed, label %check','br i1 false, label %reject_closed, label %check'),
             ('try_send','store i64 %value, ptr %slot, align 8','store i64 0, ptr %slot, align 8'),
             ('try_send','%wrapped = urem i64 %next, %cap','%wrapped = urem i64 %tail, %cap'),
             ('try_read','%status = select i1 %closed, i8 2, i8 1','%status = select i1 %closed, i8 1, i8 2'),
             ('try_read','%less = sub i64 %count, 1','%less = sub i64 %count, 0'),
             ('close_ring','store i1 true, ptr %p, align 1','store i1 false, ptr %p, align 1')]
    for name,before,after in mutants:
        if before not in ir: raise ValueError('mutation anchor drift')
        mutated=ir.replace(before,after,1)
        if solver.check(query(mutated,name,2))!='sat': raise RuntimeError('mutation survived: '+before)
        print('SYMBOLIC_FIFO_MUTANT_DETECTED '+before,flush=True)
    print(f'SYMBOLIC_FIFO_PASS obligations={total} nonvacuity=16 mutants={len(mutants)} scope=SEQUENTIAL_HELPERS_ONLY')

if __name__=='__main__': main()
