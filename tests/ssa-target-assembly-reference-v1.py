#!/usr/bin/env python3
"""Standalone assembly-text model, not execution of the Rust emitter."""
import os, struct, subprocess, tempfile
from pathlib import Path

def section_text(path):
    data = Path(path).read_bytes()
    assert data[:6] == b'\x7fELF\x02\x01'
    shoff = struct.unpack_from('<Q', data, 40)[0]
    entsize, count, strings = struct.unpack_from('<HHH', data, 58)
    def sh(i): return struct.unpack_from('<IIQQQQIIQQ', data, shoff+i*entsize)
    st = sh(strings); names = data[st[4]:st[4]+st[5]]
    for i in range(count):
        s = sh(i)
        if names[s[0]:].split(b'\0',1)[0] == b'.text': return data[s[4]:s[4]+s[5]]
    raise ValueError('no text')

def run():
    ag = list(range(18)); af = list(range(8))+list(range(16,32))
    xg = [0,1,2,6,7,8,9,10,11]; xf = list(range(16))
    q = 'rax rcx rdx rbx rsp rbp rsi rdi r8 r9 r10 r11 r12 r13 r14 r15'.split()
    b = 'al cl dl bl spl bpl sil dil r8b r9b r10b r11b r12b r13b r14b r15b'.split()
    arm, words, x86 = [], [], []
    def a(line, word): arm.append(line); words.append(word)
    for s in ag:
        for d in ag:
            if s != d: a(f'mov x{d}, x{s}',0xaa0003e0|(s<<16)|d)
    for s in af:
        for d in af:
            if s != d: a(f'fmov d{d}, d{s}',0x1e604000|(s<<5)|d)
    for rs,reg,op,base,width in [(ag,'w','ldrb',0x39400000,1),(ag,'w','strb',0x39000000,1),(ag,'x','ldr',0xf9400000,8),(ag,'x','str',0xf9000000,8),(af,'d','ldr',0xfd400000,8),(af,'d','str',0xfd000000,8)]:
        for r in rs:
            for off in [0,width,127*width,255*width,4095*width]:
                a(f'{op} {reg}{r}, [sp, #{off}]',base|((off//width)<<10)|(31<<5)|r)
    for s in xg:
        for d in xg:
            if s != d: x86.append(f'movq %{q[s]}, %{q[d]}')
    for s in xf:
        for d in xf:
            if s != d: x86.append(f'movsd %xmm{s}, %xmm{d}')
    for r in xg:
        for off in [0,1,127,128,4095,2147483647]:
            x86 += [f'movzbq {off}(%rsp), %{q[r]}', f'movb %{b[r]}, {off}(%rsp)']
        for off in [0,8,120,128,32760,2147483640]:
            x86 += [f'movq {off}(%rsp), %{q[r]}', f'movq %{q[r]}, {off}(%rsp)']
    for r in xf:
        for off in [0,8,120,128,32760,2147483640]:
            x86 += [f'movsd {off}(%rsp), %xmm{r}', f'movsd %xmm{r}, {off}(%rsp)']
    with tempfile.TemporaryDirectory() as t:
        t = Path(t)
        for name, target, lines in [('arm','aarch64-linux-gnu',arm),('x86','x86_64-linux-gnu',x86)]:
            asm = t / (name+'.s'); obj = t / (name+'.o')
            asm.write_text('.text\n'+'\n'.join(lines)+'\n')
            subprocess.run(['clang','--target='+target,'-c',str(asm),'-o',str(obj)],check=True)
            if name == 'arm':
                raw=section_text(obj); assert len(raw)==4*len(words)
                actual=list(struct.unpack('<'+'I'*len(words),raw))
                assert actual==words, next((i,arm[i],hex(x),hex(y)) for i,(x,y) in enumerate(zip(actual,words)) if x!=y)
            else:
                out=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(obj)],text=True)
                n=sum(1 for line in out.splitlines() if '\t' in line and ':' in line.split('\t')[0])
                assert n==len(lines),(n,len(lines))
    print(f'arm_words={len(words)} x86_assembled_disassembled={len(x86)}')
if __name__ == '__main__': run()
