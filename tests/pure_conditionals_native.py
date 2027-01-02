"""Exercise native checked values using the shared Chapter 27 scalar corpus."""
import json
from pathlib import Path
import signal
import platform
import subprocess
import sys
import tempfile

compiler, clang = sys.argv[1:]
fixture = json.loads((Path(__file__).parent / "fixtures/pure-conditionals-scalar-v1.json").read_text())
assert len(fixture["cases"]) == 12 and len(fixture["inputs"]) == 33


def compile_guest(program):
    source.write_text(program)
    return subprocess.run([compiler, source], capture_output=True, timeout=20)


def execute(program, expected, option):
    result = compile_guest(program)
    assert result.returncode == 0 and result.stdout, (program, result.stderr)
    subprocess.run([clang, option, "-Wno-override-module", "-x", "ir", "-", "-o", exe],
                   input=result.stdout, check=True, timeout=30)
    ran = subprocess.run([exe], capture_output=True, timeout=10)
    assert ran.returncode == expected, (program, option, expected, ran)


with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "guest.atto"
    exe = source.with_suffix(".bin")
    helpers = ("fnc noisy(int n):int{stdio.println(n);return n;} "
               "fnc indirect(int n):int{return noisy(n);} ")
    for expr in [
        "if noisy(1) eq 0 then 42 else 0 fi",
        "if true then 42 elif indirect(1) eq 0 then 1 else 0 fi",
        "if true then 42 else indirect(1) fi",
        "if false then noisy(1); 2 else 42 fi",
        "if false then const int a = noisy(1); a else 42 fi",
        "true ? 42 : noisy(3)",
    ]:
        result = compile_guest(helpers + "pub fnc main():int{return " + expr + ";}")
        assert result.returncode == 1 and not result.stdout and b"E_IF_EFFECT" in result.stderr, (expr, result)
    for expr in [
        "if 3 then 4 elif 4 then 5 else 8 fi",
        "if true then const int a = 42; else 0 fi",
        "if true then const int a = 42; a else a fi",
        "if true then 42, else 1 fi",
        "if true then 42 else 1; false fi",
    ]:
        result = compile_guest("pub fnc main():int{return " + expr + ";}")
        assert result.returncode == 1 and not result.stdout, (expr, result)
    execute("fnc inc(int x):int{return x + 1;} pub fnc main():int{"
            "return if true then const int a = inc(40); if true then a; inc(a) else 0 fi else 0 fi;}",
            42, "-O2")
    for case in fixture["cases"]:
        prefix = case["source"].replace("pub fnc main(", "fnc probe(")
        for x, expected in zip(fixture["inputs"], case["expected"], strict=True):
            call = f"probe({x})"
            if expected == "checked_overflow":
                body = f"return {call};"
                # llvm.trap is BRK on Apple arm64 (SIGTRAP); other hosted
                # targets use the illegal-instruction termination path.
                status = -(signal.SIGTRAP if sys.platform == "darwin" and
                           platform.machine() == "arm64" else signal.SIGILL)
            else:
                body = f"if {call} eq {expected} do return 42; else return 1; fi"
                status = 42
            for option in ("-O0", "-O2"):
                execute(prefix + " pub fnc main():int{" + body + "}", status, option)
        print("PASS", case["id"], flush=True)
print("792 native outcomes, nested pure call and 11 no-IR rejections passed")
