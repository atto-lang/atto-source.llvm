#!/usr/bin/env python3
"""Compile keyword chains, link their LLVM IR and run both optimized and debug guests."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler, clang = sys.argv[1:]
positive = [
    "if false do return 0; elif true do return 42; else do return 1; fi",
    "if false do return 0; elif false do return 1; else return 42; fi",
    "if true do return 42; elif divide(0) eq 1 do return 2; else do return 3; fi",
    "if false do elif false do else do fi return 42;",
    "if false do return 1; else do if true then return 42; else return 0; fi fi",
    "if false do return 1; else do\nif true do return 42; else return 0; fi fi",
    "do if false then return 1; elif true then return 42; else return 0; fi",
    "if true do if false do return 1; elif true do return 42; else do return 0; fi else return 2; fi",
]
negative = [
    "if true do return 42; elif 3 do return 2; else return 0; fi",
    "if false do return 1; elif true then return 42; else do return 0; fi",
    "if true do return 42; else\ndo return 1; fi",
    "return if true then 42 else do 0 fi;",
]
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    for body in positive + negative:
        source = root / "guest.atto"
        source.write_text("fnc divide(int x): int { return Integer.div_trunc(1, x); } pub fnc main(): int { " + body + " }")
        result = subprocess.run([compiler, source], capture_output=True, timeout=30)
        if body in negative:
            assert result.returncode != 0 and not result.stdout, (body, result.stderr)
            continue
        assert result.returncode == 0 and result.stdout, (body, result.stderr)
        for option in ("-O0", "-O2"):
            exe = root / "guest"
            subprocess.run([clang, option, "-x", "ir", "-", "-o", exe],
                           input=result.stdout, check=True, timeout=30)
            ran = subprocess.run([exe], capture_output=True, timeout=10)
            assert ran.returncode == 42 and not ran.stderr, (body, option, ran)
print("16 native keyword executions and 4 no-IR rejections passed")
