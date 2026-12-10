#!/usr/bin/env python3
"""Standalone SSA -> LLVM IR -> native reference; not production Atto lowering."""
import itertools
import json
import subprocess
import tempfile
from pathlib import Path

VALUES = [0, 1, -1, 17, -19, -(1 << 63), (1 << 63) - 1, 0x123456789abcdef]


def block(phis, defs, exit):
    return phis, defs, exit


def corpus():
    cases = []
    for c in (0, 1):
        for a, b in itertools.product(VALUES, repeat=2):
            cases.append(('i64', a if c else b, [
                block([], [(40, 'bool', 'const', c), (2, 'bool', 'copy', 40)], ('branch', 2, 1, 2)),
                block([], [(100, 'i64', 'const', a)], ('goto', 3)),
                block([], [(7, 'i64', 'const', b)], ('goto', 3)),
                block([(9, 'i64', [(1, 100), (2, 7)])], [(8, 'i64', 'copy', 9)], ('return', 8))]))
        for a, b in itertools.product((0, 1), repeat=2):
            cases.append(('bool', a if c else b, [
                block([], [(1, 'bool', 'const', c)], ('branch', 1, 1, 2)),
                block([], [(2, 'bool', 'const', a)], ('goto', 3)),
                block([], [(3, 'bool', 'const', b)], ('goto', 3)),
                block([(4, 'bool', [(1, 2), (2, 3)])], [(5, 'bool', 'copy', 4)], ('return', 5))]))
        for c2 in (0, 1):
            cases.append(('i64', 31 if c == c2 else -47, [
                block([], [(1, 'bool', 'const', c), (2, 'bool', 'const', c2), (3, 'i64', 'const', 31), (4, 'i64', 'const', -47)], ('branch', 1, 1, 2)),
                block([], [], ('goto', 3)), block([], [], ('goto', 3)),
                block([(5, 'i64', [(1, 3), (2, 4)]), (6, 'i64', [(1, 4), (2, 3)])], [], ('branch', 2, 4, 5)),
                block([], [], ('return', 5)), block([], [], ('return', 6))]))
    cases.append(('i64', 64, [block([], [(i, 'i64', 'const', i - 63) for i in range(128)], ('return', 127))]))
    cases.append(('bool', 1, [block([], [(0xffffffff, 'bool', 'const', 1)], ('return', 0xffffffff))]))
    return cases


def require(condition):
    if not condition:
        raise ValueError('invalid SSA fixture')


def validate(kind, blocks):
    require(kind in ('bool', 'i64') and 1 <= len(blocks) <= 128)
    kinds = {}; preds = [[] for _ in blocks]; after = []
    for i, (phis, defs, exit) in enumerate(blocks):
        for row in phis + defs:
            v, k = row[:2]
            require(type(v) is int and 0 <= v <= 0xffffffff and v not in kinds and k in ('bool', 'i64'))
            kinds[v] = k
        op = exit[0]; require(op in ('return', 'goto', 'branch'))
        require(len(exit) == (4 if op == 'branch' else 2))
        targets = exit[2:] if op == 'branch' else exit[1:] if op == 'goto' else ()
        require(len(targets) == len(set(targets)))
        for t in targets:
            require(type(t) is int and i < t < len(blocks)); preds[t].append(i)
    require(len(kinds) <= 128 and not blocks[0][0])
    def read(v, k, available): require(v in available and kinds.get(v) == k)
    for i, (phis, defs, exit) in enumerate(blocks):
        require(i == 0 or bool(preds[i]))
        avail = set.intersection(*(after[p] for p in preds[i])) if i else set()
        for v, k, incoming in phis:
            require(sorted(p for p, _ in incoming) == preds[i])
            for p, src in incoming: read(src, k, after[p])
        avail.update(v for v, _, _ in phis)
        for v, k, op, value in defs:
            if op == 'copy': read(value, k, avail)
            else:
                require(op == 'const' and type(value) is int)
                require(value in (0,1) if k == 'bool' else -(1<<63) <= value < (1<<63))
            avail.add(v)
        if exit[0] == 'return': read(exit[1], kind, avail)
        if exit[0] == 'branch': read(exit[1], 'bool', avail)
        after.append(avail)
    return kinds


def interpret(blocks):
    state = {}; pc = 0; pred = None
    for _ in blocks:
        phis, defs, exit = blocks[pc]
        snapshot = {v: state[dict(incoming)[pred]] for v, _, incoming in phis}
        state.update(snapshot)
        for v, _, op, value in defs: state[v] = value if op == 'const' else state[value]
        if exit[0] == 'return': return state[exit[1]]
        target = exit[1] if exit[0] == 'goto' else exit[2] if state[exit[1]] == 1 else exit[3]
        require(pc < target < len(blocks)); pred, pc = pc, target
    raise ValueError('fuel exhausted')


def emit(name, kind, blocks, mutation='none'):
    validate(kind, blocks)
    require(mutation in ('none', 'invert', 'skip_phi'))
    ty = lambda k: 'i1' if k == 'bool' else 'i64'
    loc = lambda v: f'%v{v}'
    lines = [f'define i64 @{name}() {{']
    for i, (phis, defs, exit) in enumerate(blocks):
        lines.append(f'b{i}:')
        for v, k, incoming in phis:
            if mutation != 'skip_phi':
                args = ', '.join(f'[ {loc(src)}, %b{p} ]' for p, src in incoming)
                lines.append(f'  {loc(v)} = phi {ty(k)} {args}')
        if mutation == 'skip_phi':
            for v, k, _ in phis:
                lines.append(f'  {loc(v)} = add {ty(k)} 0, 0')
        for v, k, op, value in defs:
            operand = str(value) if op == 'const' else loc(value)
            lines.append(f'  {loc(v)} = add {ty(k)} 0, {operand}')
        op = exit[0]
        if op == 'return':
            if kind == 'bool':
                lines.append(f'  %ret{i} = zext i1 {loc(exit[1])} to i64')
                lines.append(f'  ret i64 %ret{i}')
            else:
                lines.append(f'  ret i64 {loc(exit[1])}')
        elif op == 'goto':
            lines.append(f'  br label %b{exit[1]}')
        else:
            yes, no = exit[2:]
            if mutation == 'invert': yes, no = no, yes
            lines.append(f'  br i1 {loc(exit[1])}, label %b{yes}, label %b{no}')
    return lines + ['}']


def run():
    import copy
    import ctypes
    import platform
    require(platform.machine() == 'x86_64' and platform.system() == 'Linux')
    cases = corpus(); lines = []
    for i, (kind, expected, blocks) in enumerate(cases):
        require(interpret(blocks) == expected)
        for mut, suffix in [('none','a'),('invert','b'),('skip_phi','p')]:
            lines += emit(f'f{i}{suffix}',kind,blocks,mut)
    bad = 0
    for which in range(8):
        k, _, bs = copy.deepcopy(cases[0])
        if which==0: bs[0]=(bs[0][0],bs[0][1],('goto',0))
        elif which==1: bs[3][0][0][2].pop()
        elif which==2: bs[0][1][0]=(40,'bool','const',2)
        elif which==3: bs[0][1][1]=(2,'bool','copy',12345)
        elif which==4: bs[3][1][0]=(9,'i64','copy',9)
        elif which==5: bs[3][0][0][2][0]=(1,7)
        elif which==6: bs[3]=(bs[3][0],bs[3][1],('return',40))
        else: bs[0]=(bs[0][0],bs[0][1],('branch',2,1,1))
        try: emit('bad',k,bs)
        except ValueError: bad += 1
        else: raise AssertionError(f'malformed fixture {which} admitted')
    with tempfile.TemporaryDirectory() as tmp:
        p = Path(tmp); ir = p/'leaf.ll'; ir.write_text('\n'.join(lines)+'\n')
        for mode in ('-O0','-O2'):
            so = p/f'leaf{mode}.so'
            subprocess.run(['clang','-Werror','-Wno-override-module',mode,'-shared','-fPIC',str(ir),'-o',str(so)],check=True,timeout=60)
            lib = ctypes.CDLL(str(so)); calls=branch=phi=0
            def call(name):
                f=getattr(lib,name); f.argtypes=[]; f.restype=ctypes.c_int64; return f()
            for i, (_, expected, _) in enumerate(cases):
                for _ in range(16):
                    require(call(f'f{i}a')==expected); calls += 1
                branch += call(f'f{i}b') != expected
                phi += call(f'f{i}p') != expected
            require((calls,branch,phi)==(2272,116,120))
            print(f'{mode} LLVM_LEAF_PASS cases=142 calls={calls} branchDetected={branch} phiDetected={phi}')
        obj=p/'leaf.arm.o'
        subprocess.run(['clang','--target=aarch64-linux-gnu','-Werror','-Wno-override-module','-O2','-c',str(ir),'-o',str(obj)],check=True,timeout=60)
        header=obj.read_bytes()[:64]
        require(header[:6]==b'\x7fELF\x02\x01' and int.from_bytes(header[18:20],'little')==183)
        print(json.dumps({'cases':len(cases),'nativeCalls':4544,'armFunctionsCompiled':3*len(cases),'malformedRejected':bad}))


if __name__=='__main__': run()
