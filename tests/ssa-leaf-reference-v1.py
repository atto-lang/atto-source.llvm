#!/usr/bin/env python3
"""Standalone restricted scalar leaf assembly reference, not the Rust emitter."""
import ctypes
import itertools
import subprocess
import tempfile
from pathlib import Path

VALUES = [0, 1, -1, 17, -19, -(1<<63), (1<<63)-1, 0x123456789abcdef]

def function(name, cond, yes, no, arm, boolean=False):
    x = not arm
    size = 16 if boolean else 32
    p = f'.L{name}'
    out = ['.text', f'.globl {name}', f'{name}:']
    out += [f'subq ${size}, %rsp'] if x else [f'sub sp, sp, #{size}']
    def literal(v, off, byte=False):
        if x:
            return [f'movb ${v}, {off}(%rsp)'] if byte else [f'movabsq ${v}, %r11', f'movq %r11, {off}(%rsp)']
        if byte: return [f'mov w17, #{v}', f'strb w17, [sp, #{off}]']
        u = v & ((1<<64)-1)
        return [f'movz x17, #{u&65535}'] + [f'movk x17, #{(u>>s)&65535}, lsl #{s}' for s in (16,32,48)] + [f'str x17, [sp, #{off}]']
    def copy(s,d,byte=False):
        if x: return [f'movzbq {s}(%rsp), %r11', f'movb %r11b, {d}(%rsp)'] if byte else [f'movq {s}(%rsp), %r11', f'movq %r11, {d}(%rsp)']
        return [f'ldrb w17, [sp, #{s}]',f'strb w17, [sp, #{d}]'] if byte else [f'ldr x17, [sp, #{s}]',f'str x17, [sp, #{d}]']
    def jump(label): return ('jmp ' if x else 'b ')+label
    a,b,d = (1,2,3) if boolean else (8,16,24)
    out += literal(cond,0,True)
    out += [f'cmpb $0, 0(%rsp)', f'jne {p}_yes', jump(p+'_no')] if x else ['ldrb w17, [sp, #0]',f'cbnz w17, {p}_yes',jump(p+'_no')]
    out += [p+'_yes:'] + literal(yes,a,boolean) + [jump(p+'_edge_yes')]
    out += [p+'_no:'] + literal(no,b,boolean) + [jump(p+'_edge_no')]
    out += [p+'_join:']
    out += ([f'movzbq {d}(%rsp), %rax'] if boolean else [f'movq {d}(%rsp), %rax']) if x else ([f'ldrb w0, [sp, #{d}]'] if boolean else [f'ldr x0, [sp, #{d}]'])
    out += [f'addq ${size}, %rsp','ret'] if x else [f'add sp, sp, #{size}','ret']
    out += [p+'_edge_yes:'] + copy(a,d,boolean) + [jump(p+'_join')]
    out += [p+'_edge_no:'] + copy(b,d,boolean) + [jump(p+'_join')]
    return out

def run():
    cases = [(c,a,b,False) for c,a,b in itertools.product((0,1),VALUES,VALUES)]
    cases += [(c,a,b,True) for c,a,b in itertools.product((0,1),repeat=3)]
    with tempfile.TemporaryDirectory() as t:
        t=Path(t)
        for arm in (False,True):
            lines=[]
            for i,(c,a,b,boolean) in enumerate(cases): lines += function(f'leaf_{i}',c,a,b,arm,boolean)
            if not arm: lines += ['.section .note.GNU-stack,"",@progbits']
            asm=t/('arm.s' if arm else 'x86.s'); asm.write_text('\n'.join(lines)+'\n')
            if arm:
                subprocess.run(['clang','--target=aarch64-linux-gnu','-c',str(asm),'-o',str(t/'arm.o')],check=True)
                assert 'AArch64' in subprocess.check_output(['readelf','-h',str(t/'arm.o')],text=True)
            else:
                so=t/'x86.so';subprocess.run(['clang','-shared','-fPIC',str(asm),'-o',str(so)],check=True)
                lib=ctypes.CDLL(str(so))
                for i,(c,a,b,boolean) in enumerate(cases):
                    f=getattr(lib,f'leaf_{i}');f.argtypes=[];f.restype=ctypes.c_int64
                    for _ in range(16): assert f()==(a if c else b),(i,c,a,b)
    print(f'x86_functions={len(cases)} x86_calls={16*len(cases)} arm_functions_assembled={len(cases)}')
if __name__=='__main__': run()
