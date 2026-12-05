#!/usr/bin/env python3
"""Real Atto source -> LLVM IR -> Clang O0/O2, checked distributivity.

Scope: pure signed i64 expressions and overflow category, not first-fault
ordinal or general optimizer refinement. All fixture sources are generated.
"""
import argparse
import itertools
from pathlib import Path
import resource
import signal
import subprocess
import tempfile

LO = -(1 << 63)
HI = (1 << 63) - 1
VALUES = (LO, LO + 1, -2, -1, 0, 1, 2, HI - 1, HI)


def fits(n):
    return LO <= n <= HI


def oracle(a, b, c, expanded):
    intermediates = (a*b, a*c) if expanded else (b+c,)
    total = a*(b+c)
    if not all(map(fits, intermediates)) or not fits(total):
        return None
    return total


def literal(n):
    return "(-9223372036854775807 - 1)" if n == LO else str(n)


def run(argv, cwd):
    return subprocess.run(argv, cwd=cwd, capture_output=True, timeout=40)


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", default="clang")
    options = parser.parse_args()
    compiler = str(Path(options.compiler).resolve(strict=True))
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    groups = {}
    for args in itertools.product(VALUES, repeat=3):
        left, right = oracle(*args, False), oracle(*args, True)
        if left is not None and right is not None:
            require(left == right, "oracle value disagreement")
        groups.setdefault((left is None, right is None), []).append(args)
    require(len(groups) == 4, "missing oracle classes")
    # Spread representatives over each class; retain explicit zero and
    # cancellation witnesses instead of relying on random sampling.
    selected = {(0, HI, 1), (HI, 2, -2), (2, 3, 4), (HI, 1, 1)}
    for group in groups.values():
        for i in range(8):
            selected.add(group[i*(len(group)-1)//7])
    ordered = sorted(selected)
    require(len(ordered) >= 32, "insufficient representative triples")
    returned = trapped = checks = 0
    with tempfile.TemporaryDirectory(prefix="llvm-distributivity-") as tmp:
        root = Path(tmp)
        for expanded, expression in ((False, "a*(b+c)"), (True, "(a*b)+(a*c)")):
            for idx, args in enumerate(ordered):
                answer = oracle(*args, expanded)
                call = "calc(" + ",".join(map(literal, args)) + ")"
                body = ("return " + call + ";") if answer is None else (
                    "if " + call + " neq " + literal(answer) +
                    " then return 1; fi return 0;")
                source = ("fnc calc(int a,int b,int c): int { return " + expression +
                          "; }\npub fnc main(): int { " + body + " }\n")
                file = root / f"case-{int(expanded)}-{idx}.atto"
                file.write_text(source)
                result = run([compiler, "--target=host", str(file)], root)
                require(result.returncode == 0 and result.stdout.strip(),
                        f"compiler rejected {args} {expression}: {result.stderr!r}")
                ir = file.with_suffix(".ll")
                ir.write_bytes(result.stdout)
                for level in ("-O0", "-O2"):
                    exe = root / "guest"
                    built = run([options.clang, level, "-x", "ir", str(ir), "-o", str(exe)], root)
                    require(built.returncode == 0, f"link: {built.stderr!r}")
                    guest = run([str(exe)], root)
                    if answer is None:
                        require(guest.returncode in (-signal.SIGILL, -signal.SIGTRAP)
                                and not guest.stdout,
                                f"expected actual overflow trap: {args} {expression} {level}: {guest.returncode}")
                        trapped += 1
                    else:
                        require((guest.returncode, guest.stdout, guest.stderr) == (0, b"", b""),
                                f"wrong guest result: {args} {expression} {level}: {guest.returncode}")
                        returned += 1
                    checks += 1
    require(checks == len(ordered)*4 and returned and trapped, "incomplete executions")
    print(f"LLVM_NATIVE_DISTRIBUTIVITY_PASS triples={len(ordered)} returned={returned} trapped={trapped} executions={checks} O0/O2")


if __name__ == "__main__":
    main()
