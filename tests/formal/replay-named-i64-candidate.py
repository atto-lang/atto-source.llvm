"""Replay the isolated LLVM candidate, not production compiler output."""
import ctypes
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent
IR = ROOT / "named-i64-candidate.ll"
SMT = ROOT / "named-i64-candidate.smt2"
VALUES = (-(1 << 63), -(1 << 63) + 1, -257, -256, -3, -1, 0, 1, 3, 256, 257, (1 << 63) - 1)


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def git_blob(path):
    data = path.read_bytes()
    return hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest()


def main():
    require(git_blob(IR) == "1f0ab11b6c496af278e315e5dcd05c3dd22b20ed", "IR blob mismatch")
    require(git_blob(SMT) == "d1a003c5a005d2d02ab066a75b016c42ec93bb65", "SMT blob mismatch")
    proof = subprocess.run(["z3", str(SMT)], check=True, capture_output=True,
                           text=True, timeout=120)
    require(proof.stdout.split() == ["unsat"] * 7 + ["sat"] * 3, "proof or control mismatch")
    with tempfile.TemporaryDirectory(prefix="atto-named-i64-reference-") as tmp:
        for opt in ("-O0", "-O2"):
            so = Path(tmp) / ("candidate" + opt + ".so")
            subprocess.run(["clang", opt, "-shared", "-fPIC", str(IR), "-o", str(so)],
                           check=True, timeout=30)
            function = ctypes.CDLL(str(so)).atto_named_i64_candidate
            function.argtypes = [ctypes.c_int64, ctypes.c_int64, ctypes.c_int32,
                                 ctypes.POINTER(ctypes.c_int64)]
            function.restype = ctypes.c_int32
            count = 0
            for n in VALUES:
                for d in VALUES:
                    for mod in (0, 1):
                        out = ctypes.c_int64(-99)
                        status = function(n, d, mod, ctypes.byref(out))
                        if d == 0:
                            expected = (2, -99)
                        else:
                            q = abs(n) // abs(d) * (-1 if (n < 0) != (d < 0) else 1)
                            r = n - q * d
                            expected = (0, r + abs(d) if mod and r < 0 else r)
                        require((status, out.value) == expected, f"{opt} {n} {d} {mod}")
                        count += 1
            require(count == 288, "incomplete reference execution")
            print(f"ISOLATED_LLVM_REFERENCE {opt} cases={count}")
    print("CONDITIONAL_SMT unsat=7 sat=3; PRODUCTION_COMPILER_NOT_EXECUTED")


if __name__ == "__main__":
    main()
