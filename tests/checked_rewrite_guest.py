#!/usr/bin/env python3
"""Run actual Atto checked-i64 source through LLVM and observe full-width results.
No compiler fallback. --oracle-only is explicitly NOT guest execution.
"""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile

LO, HI = -(1 << 63), (1 << 63) - 1
INPUTS = sorted({LO, LO + 1, LO // 4 - 1, LO // 4, LO // 4 + 1,
                 -3, -2, -1, 0, 1, 2, 3, HI // 4 - 1, HI // 4,
                 HI // 4 + 1, HI - 1, HI})
SOURCE = """// oreslang:checked-i64-v1
pub fnc repeated(int x): int {return (x*2)+(x*2);}
pub fnc scaled(int x): int {return x*4;}
pub fnc zero_after_add(int x): int {return (x+1)*0;}
pub fnc main(): int {return 0;}
"""
DRIVER = r'''#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern int64_t repeated(int64_t), scaled(int64_t), zero_after_add(int64_t);
int main(int argc, char **argv) {
    if (argc != 3) return 65;
    int64_t x = strtoimax(argv[2], NULL, 10), result;
    if (!strcmp(argv[1], "repeated")) result = repeated(x);
    else if (!strcmp(argv[1], "scaled")) result = scaled(x);
    else if (!strcmp(argv[1], "zero_after_add")) result = zero_after_add(x);
    else return 65;
    return printf("%" PRId64 "\n", result) < 0 ? 66 : 0;
}
'''


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def expected(name, x):
    fit = lambda n: LO <= n <= HI
    if name == "repeated":
        intermediate = x * 2
        return intermediate * 2 if fit(intermediate) and fit(intermediate * 2) else None
    if name == "scaled":
        return x * 4 if fit(x * 4) else None
    if name == "zero_after_add":
        return 0 if fit(x + 1) else None
    raise ValueError(name)


def oracle_controls():
    for x in INPUTS:
        require(expected("repeated", x) == expected("scaled", x), "rewrite disagreement")
    require(expected("repeated", LO // 4) == LO, "lower inclusive boundary")
    require(expected("scaled", HI // 4 + 1) is None, "upper overflow boundary")
    require(expected("zero_after_add", HI) is None, "unsafe fold must trap")
    require(expected("zero_after_add", HI - 1) == 0, "safe fold control")


def run(args, root):
    return subprocess.run(args, cwd=root, stdin=subprocess.DEVNULL, capture_output=True,
                          timeout=30, check=False)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--compiler", type=Path)
    p.add_argument("--clang", type=Path)
    p.add_argument("--oracle-only", action="store_true")
    args = p.parse_args()
    oracle_controls()
    if args.oracle_only:
        require(args.compiler is None and args.clang is None, "ambiguous mode")
        print(f"HOST_ORACLE_ONLY inputs={len(INPUTS)}; guest NOT_EXECUTED")
        return
    require(args.compiler is not None and args.clang is not None, "real compiler and Clang required")
    compiler, clang = (x.resolve(strict=True) for x in (args.compiler, args.clang))
    require(all(x.is_file() and os.access(x, os.X_OK) for x in (compiler, clang)), "non-executable tool")
    with tempfile.TemporaryDirectory(prefix="atto-checked-rewrite-") as d:
        root = Path(d)
        source, ir, driver = root / "guest.atto", root / "guest.ll", root / "observer.c"
        source.write_text(SOURCE, encoding="ascii")
        driver.write_text(DRIVER, encoding="ascii")
        compiled = run([str(compiler), "--target=host", str(source)], root)
        require(compiled.returncode == 0, f"compiler failure: {compiled.stderr[:1000]!r}")
        text = compiled.stdout.decode("utf-8")
        names = ("repeated", "scaled", "zero_after_add")
        for name in names:
            require(re.search(r"define\s+i64\s+@" + name + r"\(", text), "missing exported i64 " + name)
        text, count = re.subn(r"(?m)^define\s+i32\s+@main\(\)([^\n{]*)\{",
                              r"define i32 @__atto_unused_main()\1{", text)
        require(count == 1, "expected exactly one host wrapper")
        ir.write_text(text, encoding="utf-8")
        for opt in ("0", "2"):
            exe = root / ("guest-O" + opt)
            linked = run([str(clang), "-O" + opt, "-Wno-override-module", str(ir), str(driver), "-o", str(exe)], root)
            require(linked.returncode == 0 and exe.is_file(), f"link failed: {linked.stderr[:1000]!r}")
            returns = traps = 0
            for name in names:
                for x in INPUTS:
                    want = expected(name, x)
                    obs = run([str(exe), name, str(x)], root)
                    label = f"O{opt}/{name}/{x}"
                    if want is None:
                        require(obs.returncode in (-signal.SIGILL, -signal.SIGTRAP) and not obs.stdout, label + " expected checked trap")
                        traps += 1
                    else:
                        require(obs.returncode == 0 and obs.stdout == f"{want}\n".encode() and not obs.stderr,
                                label + " wrong full-width result")
                        returns += 1
            require(returns and traps and returns + traps == len(names) * len(INPUTS), "incomplete case coverage")
            print(f"LLVM_GUEST_REWRITE O{opt} returns={returns} traps={traps}")


if __name__ == "__main__":
    main()
