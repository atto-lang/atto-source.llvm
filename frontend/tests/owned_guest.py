"""Run from the repository root. Requires GCC, a POSIX host and Python 3."""
import os
import subprocess as sp
import tempfile
from pathlib import Path

SOURCE = """define struct Six { int a; int b; int c; int d; int e; int f; } with {
 constructor(int a,int b,int c,int d,int e,int f){
 self.b=b; self.a=a; self.f=f; self.c=c; self.e=e; self.d=d;
 }
}
pub fnc main():int { const item = Six::make(40,2,3,4,5,6); return item.a+item.b; }
"""
HOOKS = r"""#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
static int attempts;
int atto_acquire(uint32_t slot, int64_t value, uintptr_t *ticket) {
    fprintf(stderr, "try %u %lld\n", slot, (long long)value);
    if (++attempts == atoi(getenv("FAIL_AT"))) return 0;
    int fd = open("/dev/null", O_RDONLY);
    if (fd < 0) abort();
    *ticket = ((uintptr_t)fd << 8) | slot;
    return 1;
}
void atto_release(uintptr_t ticket) {
    if (close((int)(ticket >> 8))) abort();
    fprintf(stderr, "drop %u\n", (unsigned)(ticket & 255));
}
#ifndef __cplusplus
_Noreturn void atto_panic(int32_t code) { exit(code); }
int main(void) {
    printf("%lld\n", (long long)atto_guest_main());
    return 0;
}
#endif
"""


def execute(cmd, **kwargs):
    return sp.run(cmd, capture_output=True, text=True, timeout=120, **kwargs)


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def exercise(code, path, order, result="42", status=0):
    path.write_text(code + "\n" + HOOKS)
    exe = path.with_suffix(".bin")
    cpp = path.suffix == ".cpp"
    compiler = ["g++", "-std=c++20", "-fno-exceptions"] if cpp else ["gcc", "-std=gnu11"]
    for opt in ["-O0", "-O2"]:
        flags = ["-Wall", "-Werror", "-Wno-unused-but-set-variable", opt]
        if os.environ.get("SANITIZE") == "1":
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-no-pie"]
        for owned in [False, True]:
            build = execute(compiler + flags + (["-DATTO_OWNED_SCALAR_STORAGE"] if owned else [])
                            + [str(path), "-o", str(exe)])
            check(build.returncode == 0, build.stderr)
            for fail in range((len(order) if owned else 0) + 1):
                run = execute([str(exe)], env=dict(os.environ, FAIL_AT=str(fail)))
                acquired = order[:fail-1] if fail else order
                trace = [f"try {i} {v}" for i, v in order[:fail or len(order)]]
                trace.extend(f"drop {i}" for i, _ in reversed(acquired))
                check(run.returncode == (2 if fail else status)
                      and run.stdout == ("" if fail or status else result+"\n")
                      and run.stderr.splitlines() == (trace if owned else []),
                      (opt, owned, fail, run, trace))


with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    compiler = Path(os.environ.get("ATTOC", "frontend/target/debug/attoc")).resolve()
    output = root / "guest.c"

    def compile_source(source):
        src = root / "guest.atto"
        src.write_text(source)
        return execute([str(compiler), "--emit=struct-native-c", str(src)])

    for bad in ["", "self.b=b;", "self.g=d;", "self.d=self;"]:
        rejected = compile_source(SOURCE.replace("self.d=d;", bad))
        check(rejected.returncode == 1 and not rejected.stdout, rejected)
    guest = compile_source(SOURCE)
    check(guest.returncode == 0, guest.stderr)
    order = [(1, 2), (0, 40), (5, 6), (2, 3), (4, 5), (3, 4)]
    exercise(guest.stdout, output, order)

    delegated = SOURCE.replace("with {", "with { constructor(int n){constructor(n,2,3,4,5,6);}") \
                      .replace("make(40,2,3,4,5,6)", "make(40)")
    for condition, first in [("a==40", order[:2]), ("a==0", order[1::-1])]:
        branch = delegated.replace("self.b=b; self.a=a;",
            "if("+condition+"){self.b=b; self.a=a;}else{self.a=a; self.b=b;}")
        guest = compile_source(branch)
        check(guest.returncode == 0, guest.stderr)
        exercise(guest.stdout, output, first + order[2:])
    overflow = SOURCE.replace("self.d=d;", "self.d=d+9223372036854775807;")
    guest = compile_source(overflow)
    check(guest.returncode == 0, guest.stderr)
    exercise(guest.stdout, output, order[:5], status=1)
