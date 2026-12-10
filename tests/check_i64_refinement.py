"""Execute standalone LLVM IR at O0/O2/O3 against exact Python integers."""
import ctypes
import pathlib
import random
import subprocess
import tempfile

LO, HI = -(1 << 63), (1 << 63) - 1
ROOT = pathlib.Path(__file__).resolve().parent
IR = ROOT / 'checked_i64_refinement.ll'

def oracle(op, a, b):
    if op in (4, 5):
        if b == 0:
            return 2, None
        q = abs(a) // abs(b)
        if (a < 0) != (b < 0):
            q = -q
        v = q if op == 4 else a - q * b
    else:
        v = (a + b, a - b, a * b, -a)[op]
    return (0, v) if LO <= v <= HI else (1, None)

def main():
    edges = [LO, LO+1, -3037000500, -3037000499, -2, -1, 0, 1, 2, 3037000499, 3037000500, HI-1, HI]
    rng = random.Random(20261210)
    pairs = [(a, b) for a in edges for b in edges]
    pairs += [(rng.randint(LO, HI), rng.randint(LO, HI)) for _ in range(4096)]
    pairs += [(rng.randint(LO, HI), b) for b in edges for _ in range(64)]
    with tempfile.TemporaryDirectory() as tmp:
        for opt in ('0', '2', '3'):
            lib = pathlib.Path(tmp) / ('checked' + opt + '.so')
            subprocess.run(['clang', '-Wno-override-module', '-O'+opt, '-shared', '-fPIC', str(IR), '-o', str(lib)], check=True)
            fn = ctypes.CDLL(str(lib)).checked
            fn.argtypes = [ctypes.c_int32, ctypes.c_int64, ctypes.c_int64, ctypes.POINTER(ctypes.c_int64)]
            fn.restype = ctypes.c_int32
            counts = [0, 0, 0]
            for a, b in pairs:
                for op in range(6):
                    status, value = oracle(op, a, b)
                    sentinel = 0x123456789abcdef
                    out = ctypes.c_int64(sentinel)
                    actual = fn(op, a, b, ctypes.byref(out))
                    if (actual, out.value) != (status, value if status == 0 else sentinel):
                        raise AssertionError((opt, op, a, b, status, value, actual, out.value))
                    counts[status] += 1
            out = ctypes.c_int64(42)
            if fn(6, 0, 0, ctypes.byref(out)) != 3 or out.value != 42:
                raise AssertionError('invalid dispatch must preserve output')
            print(f'O{opt}: {sum(counts)} comparisons; value={counts[0]} overflow={counts[1]} zero={counts[2]}; invalid dispatch passed')

if __name__ == '__main__':
    main()
