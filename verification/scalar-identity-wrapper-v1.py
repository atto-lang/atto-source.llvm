"""Actual compiler IR and native executable differential. Linux host only."""
import pathlib, subprocess, sys, tempfile
compiler = pathlib.Path(sys.argv[1]).resolve()
prefix = "fnc target(int a,int b):int{return a-b;} fnc wrap(int x,int y):int{return target(x,y);}"
cases = [
    ("identity", prefix, "wrap(44,2)-42", 1, False),
    ("max", prefix, "wrap(9223372036854775807,0)-9223372036854775807", 1, False),
    ("target-overflow", prefix, "wrap(9223372036854775807,-1)", 1, True),
    ("argument-overflow", prefix, "wrap(0,target(9223372036854775807,-1))", 1, True),
    ("permutation", prefix.replace("target(x,y)", "target(y,x)"), "wrap(2,44)-42", 0, False),
    ("duplicate", prefix.replace("target(x,y)", "target(x,x)"), "wrap(44,2)", 0, False),
]
with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    for name, declarations, body, count, trap in cases:
        src = root / (name + ".atto")
        src.write_text(declarations + " pub fnc main():int{return " + body + ";}\n")
        for enabled in (False, True):
            flags = ["--experimental-scalar-wrapper-elision-v1"] if enabled else []
            result = subprocess.run([str(compiler), *flags, str(src)], capture_output=True, timeout=20)
            assert result.returncode == 0, (name, enabled, result.stderr)
            if enabled:
                assert result.stderr == f"SCALAR_WRAPPER_ELISION_V1 count={count}\n".encode(), result.stderr
            else:
                assert not result.stderr, result.stderr
            assert result.stdout.startswith(b"; ModuleID"), result.stdout[:100]
            ir = result.stdout.decode()
            assert ir.count("call i64 @wrap(") == (0 if enabled and count else 1), (name, enabled, ir)
            ll = root / "guest.ll"
            ll.write_bytes(result.stdout)
            binary = root / "guest"
            subprocess.run(["clang", "-O0", str(ll), "-o", str(binary)], check=True, timeout=30, capture_output=True)
            run = subprocess.run([str(binary)], capture_output=True, timeout=10)
            assert run.returncode == (-4 if trap else 0), (name, enabled, run.returncode, run.stderr)
            assert not run.stdout and not run.stderr, (name, enabled, run)
    src = root / "recursive.atto"
    src.write_text("fnc f(int x):int{return f(x);} pub fnc main():int{return f(0);}\n")
    denied = subprocess.run([str(compiler), "--experimental-scalar-wrapper-elision-v1", str(src)], capture_output=True, timeout=20)
    assert denied.returncode == 1 and not denied.stdout and denied.stderr == b"E_WRAPPER_PROFILE\n", denied
print("SCALAR_IDENTITY_WRAPPER_NATIVE_PASS guests=12 denials=1")
