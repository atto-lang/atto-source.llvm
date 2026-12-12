#!/usr/bin/env python3
"""Candidate real Atto i64 guest check; --reference exercises only harness via Clang C."""
import argparse
import itertools
from pathlib import Path
import resource
import signal
import subprocess
import tempfile

LO, HI = -(1 << 63), (1 << 63) - 1
VALUES = (LO, LO + 1, -2, -1, 0, 1, 2, HI - 1, HI)
SOURCE = """// oreslang:checked-i64-v1
pub fnc checked_add(int a, int b): int { return a + b; }
pub fnc checked_sub(int a, int b): int { return a - b; }
pub fnc cancel_add(int a, int b): int { return (a + b) - b; }
pub fnc cancel_sub(int a, int b): int { return (a - b) + b; }
pub fnc main(): int { return 0; }
"""
DRIVER = r'''#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern int64_t checked_add(int64_t, int64_t);
extern int64_t checked_sub(int64_t, int64_t);
extern int64_t cancel_add(int64_t, int64_t);
extern int64_t cancel_sub(int64_t, int64_t);
static int64_t parse(const char *s) {
    char *end; errno = 0;
    intmax_t n = strtoimax(s, &end, 10);
    if (errno || end == s || *end || n < INT64_MIN || n > INT64_MAX) exit(65);
    return (int64_t)n;
}
int main(int argc, char **argv) {
    if (argc != 4) return 65;
    int64_t a = parse(argv[2]), b = parse(argv[3]), n;
    if (!strcmp(argv[1], "add")) n = checked_add(a,b);
    else if (!strcmp(argv[1], "sub")) n = checked_sub(a,b);
    else if (!strcmp(argv[1], "cancel_add")) n = cancel_add(a,b);
    else if (!strcmp(argv[1], "cancel_sub")) n = cancel_sub(a,b);
    else return 65;
    printf("%" PRId64 "\n", n);
    return 0;
}
'''
REFERENCE = r'''#include <stdint.h>
int64_t checked_add(int64_t a, int64_t b) { int64_t r; if (__builtin_add_overflow(a,b,&r)) __builtin_trap(); return r; }
int64_t checked_sub(int64_t a, int64_t b) { int64_t r; if (__builtin_sub_overflow(a,b,&r)) __builtin_trap(); return r; }
int64_t cancel_add(int64_t a, int64_t b) { return checked_sub(checked_add(a,b),b); }
int64_t cancel_sub(int64_t a, int64_t b) { return checked_add(checked_sub(a,b),b); }
'''

def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def run(args, cwd):
    return subprocess.run(args, cwd=cwd, capture_output=True, timeout=30)


def check_guest(exe, root, op, a, b):
    first = a + b if op in ("add", "cancel_add") else a - b
    n = first
    if LO <= first <= HI:
        if op == "cancel_add": n = first - b
        if op == "cancel_sub": n = first + b
    result = run([str(exe), op, str(a), str(b)], root)
    if LO <= n <= HI:
        require((result.returncode, result.stdout, result.stderr) ==
                (0, f"{n}\n".encode(), b""), f"wrong value {op} {a} {b}: {result!r}")
        return True
    require(result.returncode in (-signal.SIGILL, -signal.SIGTRAP) and
            not result.stdout, f"missing actual trap {op} {a} {b}: {result!r}")
    return False


def main():
    import re
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--compiler")
    mode.add_argument("--reference", action="store_true")
    parser.add_argument("--clang", default="clang")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tempfile.TemporaryDirectory(prefix="atto-add-sub-") as tmp:
        root = Path(tmp)
        driver = root / "driver.c"
        driver.write_text(DRIVER)
        if options.reference:
            source = root / "reference.c"
            source.write_text(REFERENCE)
        else:
            guest = root / "guest.atto"
            guest.write_text(SOURCE)
            compiled = run([str(Path(options.compiler).resolve(strict=True)), "--target=host", str(guest)], root)
            require(compiled.returncode == 0, f"compiler rejected source: {compiled.stderr!r}")
            ir = compiled.stdout.decode()
            for symbol in ("checked_add", "checked_sub", "cancel_add", "cancel_sub"):
                require(re.search(r"define\s+i64\s+@" + symbol + r"\(", ir), f"missing {symbol} export")
            wrapper = r"^define\s+i32\s+@main\(\)([^\n{]*)\{"
            ir, count = re.subn(wrapper, r"define i32 @__atto_unused_main()\1{", ir, flags=re.M)
            require(count == 1, "expected exactly one compiler main wrapper")
            source = root / "guest.ll"
            source.write_text(ir)
        total = 0
        for level in ("-O0", "-O2"):
            exe = root / "guest"
            built = run([options.clang, level, str(source), str(driver), "-o", str(exe)], root)
            require(built.returncode == 0, f"link failed: {built.stderr!r}")
            values = traps = 0
            for op, a, b in itertools.product(("add", "sub", "cancel_add", "cancel_sub"), VALUES, VALUES):
                if check_guest(exe, root, op, a, b): values += 1
                else: traps += 1
            require(values == 244 and traps == 80, f"coverage changed: {values}, {traps}")
            total += values + traps
            print(f"{'REFERENCE_ONLY' if options.reference else 'ATTO_NATIVE'} {level} values={values} traps={traps}")
        require(total == 648, "incomplete guest coverage")
        if options.reference:
            # Deliberately wrong implementations must be rejected, not silently pass.
            bad = root / "mutant.c"
            bad.write_text("#include <stdint.h>\nint64_t checked_add(int64_t a,int64_t b){return 42;}\nint64_t checked_sub(int64_t a,int64_t b){return 42;}\nint64_t cancel_add(int64_t a,int64_t b){return a;}\nint64_t cancel_sub(int64_t a,int64_t b){return a;}\n")
            exe = root / "mutant"
            built = run([options.clang, "-O2", str(bad), str(driver), "-o", str(exe)], root)
            require(built.returncode == 0, "mutant failed to build")
            for op, a, b in (("add", 1, 2), ("sub", LO, 1), ("cancel_add", HI, 1), ("cancel_sub", LO, 1)):
                try: check_guest(exe, root, op, a, b)
                except RuntimeError: continue
                raise RuntimeError("mutant survived")
            print("REFERENCE_MUTANTS_REJECTED=4")
        print(f"{'REFERENCE_ONLY' if options.reference else 'ATTO_NATIVE'}_CHECKED_ADD_SUB_CANCELLATION_PASS executions={total}")


if __name__ == "__main__":
    main()
