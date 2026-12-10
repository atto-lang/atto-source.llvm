#!/usr/bin/env python3
"""Restricted native guest equivalence; not general channel ABI support."""
import argparse
import concurrent.futures
from pathlib import Path
import subprocess as S
import tempfile

FORMS = ["val a = (c >>);", "val a = c >>;", "val a = (<< c);",
         "val a = readch c;", "val a << c;", "c >> val a;",
         "val Result<Option<int>, IoError> a = (c >>);",
         "val a: Result<Option<int>, IoError> = (c >>);"]
NEGATIVES = ["val int a = (c >>);", "val a = (42 >>);", "val a = (c > >);",
             "val a = (c >>>);", "val a = (c >> 1);", "c >>;",
             "val a = (c >>);", "val a = (c >>); return a;"]
PREFIX = "pub suspends fnc main(): int using io, suspend { val Channel<int> c = Channel.new<int>(2); "
MODES = [("--local-scalar-channel-ir-v1", "clang", ".ll"),
         ("--local-scalar-channel-v1", "clang++", ".cpp")]


def main():
    if not __debug__:
        raise RuntimeError("assertions required")
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--compiler", required=True, type=Path)
    p.add_argument("--verifier", choices=("llvm-tools", "llvmlite"), default="llvm-tools")
    a = p.parse_args()
    compiler = str(a.compiler.resolve(strict=True))
    def test(case):
        mode, tool, suffix, form, payload, observation = case
        with tempfile.TemporaryDirectory() as d:
            work = Path(d)
            source = work / "guest.atto"
            emitted = work / ("guest" + suffix)
            exe = work / "guest"
            source.write_text(PREFIX + f"c << {payload}; c << 7; " + form
                              + " val b = (c >>); c.close(); val e = (c >>); return "
                              + observation + "; }")
            r = S.run([compiler, mode, str(source)], capture_output=True, timeout=10)
            assert r.returncode == 0 and r.stdout and not r.stderr, r
            emitted.write_bytes(r.stdout)
            if suffix == ".ll":
                if a.verifier == "llvmlite":
                    import llvmlite.binding as llvm
                    llvm.parse_assembly(r.stdout.decode()).verify()
                else:
                    S.run(["llvm-as", str(emitted), "-o", str(work / "guest.bc")], check=True)
                    S.run(["opt", "-passes=verify", "-disable-output", str(work / "guest.bc")], check=True)
            flags = ["-Wno-override-module"] if suffix == ".ll" else ["-std=c++17", "-Wall", "-Wextra", "-Werror"]
            for opt in ("-O0", "-O2"):
                S.run([tool, opt, *flags, str(emitted), "-o", str(exe)], check=True, timeout=30)
                r = S.run([str(exe)], capture_output=True, timeout=10)
                assert (r.returncode, r.stdout, r.stderr) == (42, b"", b""), (case, r)
            return 2
    cases = []
    for mode, tool, suffix in MODES:
        for i, form in enumerate(FORMS):
            payload = (0, 42, -9223372036854775808)[i % 3]
            for obs in (f"a.unwrap().unwrap() == {payload} ? 42 : 1",
                        "b.unwrap().unwrap() == 7 ? 42 : 1",
                        "e.unwrap().is_none() ? 42 : 1"):
                cases.append((mode, tool, suffix, form, payload, obs))
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        count = sum(pool.map(test, cases))
    rejects = 0
    for mode, _, _ in MODES:
        for i, bad in enumerate(NEGATIVES):
            with tempfile.TemporaryDirectory() as d:
                source = Path(d) / "guest.atto"
                body = ("c << 42; " if i != 6 else "") + bad
                if i != 7:
                    body += " return 42;"
                source.write_text(PREFIX + body + " }")
                r = S.run([compiler, mode, str(source)], capture_output=True, timeout=10)
                assert r.returncode == 2 and not r.stdout and b"E_SCALAR_CHANNEL_PROFILE:" in r.stderr, (bad, r)
                rejects += 1
    assert count == 96 and rejects == 16
    print(f"POSTFIX_CHANNEL_GUEST_PASS executions={count} ir_modules=24 negatives={rejects}")


if __name__ == "__main__":
    main()
