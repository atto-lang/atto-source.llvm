#!/usr/bin/env python3
"""Real native C++ compiler admission, not a lexer model."""
import pathlib
import subprocess
import sys
import tempfile
compiler = pathlib.Path(sys.argv[1]).resolve()
clang = sys.argv[2]
with tempfile.TemporaryDirectory() as tmp:
    path = pathlib.Path(tmp) / 'case.atto'
    rejects = 0
    for pair in ['rt fail', 'rt\tfail', 'rt\nfail', 'rt /* outer /* nested */ */ fail', 'rt // comment\n fail']:
        for prefix in ['', 'return 42; ']:
            path.write_text('pub fnc main(): int { ' + prefix + pair + '("bad"); return 42; }')
            p = subprocess.run([compiler, path], capture_output=True, text=True, timeout=30)
            assert p.returncode > 0 and 'E_REMOVED_RT_FAIL' in p.stderr and not p.stdout.strip(), (pair, p)
            rejects += 1
    for body in ['/* rt fail /* nested */ */ return 42;', '// rt fail\n return 42;', 'return 42; /* rt fail */', 'val int rt_failure = 42; return rt_failure;']:
        path.write_text('pub fnc main(): int { ' + body + ' }')
        p = subprocess.run([compiler, path], capture_output=True, text=True, timeout=30)
        assert p.returncode == 0 and 'define ' in p.stdout, p
        ir = pathlib.Path(tmp) / 'case.ll'
        exe = pathlib.Path(tmp) / 'guest'
        ir.write_text(p.stdout)
        subprocess.run([clang, '-x', 'ir', str(ir), '-o', str(exe)], check=True, timeout=30)
        assert subprocess.run([exe], timeout=10).returncode == 42
    print(f'LLVM_NATIVE_REMOVED_RT_FAIL_PASS rejects={rejects} guests=4')
