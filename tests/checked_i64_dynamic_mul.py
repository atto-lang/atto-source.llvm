#!/usr/bin/env python3
"""Dynamic signed multiplication candidates; native execution requires real Atto LLVM."""
import argparse
import hashlib
import json
import pathlib
import signal
import subprocess
import tempfile

MIN, MAX = -(1 << 63), (1 << 63) - 1


def corpus():
    edges = [MIN, MIN + 1, -3037000500, -3037000499, -2, -1, 0, 1, 2,
             3037000499, 3037000500, MAX - 1, MAX]
    for a in edges:
        for b in edges:
            p = a * b
            source = ("fnc multiply(int a, int b): int { return a * b; }\n"
                      f"pub fnc main(): int {{ return multiply({a}, {b}); }}\n")
            yield {"a": str(a), "b": str(b), "source": source,
                   "expected": str(p) if MIN <= p <= MAX else None,
                   "sha256": hashlib.sha256(source.encode()).hexdigest()}


def run(args, *, timeout=30):
    return subprocess.run(args, capture_output=True, timeout=timeout, check=False)


def require_ok(result):
    if result.returncode != 0:
        raise RuntimeError(f"tool failed: {result.args!r}: {result.stderr!r}")


def verify_guest(result, expected):
    if result.stdout or result.stderr:
        raise RuntimeError("unexpected guest output")
    if expected is None:
        if result.returncode != -signal.SIGILL:
            raise RuntimeError(f"expected native llvm.trap, got {result.returncode}")
    elif result.returncode != 42:
        raise RuntimeError(f"full-width guest mismatch: {result.returncode}")


def native(cases, compiler, clang, objcopy, probe):
    with tempfile.TemporaryDirectory(prefix="atto-dynamic-mul-") as tmp:
        work = pathlib.Path(tmp)
        for i, case in enumerate(cases):
            source = work / f"{i}.atto"
            ir = work / f"{i}.ll"
            source.write_bytes(case["source"].encode())
            result = run([compiler, str(source)])
            require_ok(result)
            if not 16 <= len(result.stdout) <= 131072:
                raise RuntimeError("invalid IR size")
            ir.write_bytes(result.stdout)
            if case["expected"] is None and (b"llvm.trap" not in result.stdout or b"with.overflow" not in result.stdout):
                raise RuntimeError("missing checked-overflow lowering")
            for opt in ("-O0", "-O2"):
                obj = work / "guest.o"
                exe = work / "guest"
                obj.unlink(missing_ok=True)
                exe.unlink(missing_ok=True)
                if case["expected"] is None:
                    require_ok(run([clang, opt, "-Wno-override-module", "-x", "ir", str(ir), "-o", str(exe)]))
                    verify_guest(run([str(exe)], timeout=5), None)
                else:
                    require_ok(run([clang, opt, "-Wno-override-module", "-x", "ir", "-c", str(ir), "-o", str(obj)]))
                    require_ok(run([objcopy, "--redefine-sym", "main=atto_exit_wrapper", str(obj)]))
                    require_ok(run([clang, opt, "-std=c11", "-Wall", "-Wextra", "-Werror", probe, str(obj), "-o", str(exe)]))
                    verify_guest(run([str(exe), case["expected"]], timeout=5), case["expected"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler")
    parser.add_argument("--clang")
    parser.add_argument("--objcopy")
    parser.add_argument("--probe")
    args = parser.parse_args()
    cases = list(corpus())
    if len(cases) != 169 or len({c["sha256"] for c in cases}) != len(cases):
        raise RuntimeError("candidate inventory changed")
    tools = [args.compiler, args.clang, args.objcopy, args.probe]
    if any(tools):
        if not all(tools):
            parser.error("native execution requires --compiler, --clang, --objcopy and --probe")
        native(cases, *tools)
    print(json.dumps({"cases": len(cases), "values": sum(c["expected"] is not None for c in cases),
                      "overflows": sum(c["expected"] is None for c in cases),
                      "execution": "NATIVE_GUEST_EXECUTED" if all(tools) else "NOT_EXECUTED",
                      "guest_processes": 2 * len(cases) if all(tools) else 0}))


if __name__ == "__main__":
    main()
