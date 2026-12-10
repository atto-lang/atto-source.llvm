"""Negative controls for the standalone LLVM arithmetic oracle."""
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent
IR = ROOT / 'checked_i64_refinement.ll'
HARNESS = ROOT / 'check_i64_refinement.py'
MUTANTS = {
    'ignore-overflow': ('br i1 %overflow, label %bad, label %write', 'br label %write'),
    'remainder-min-rejected': ('br i1 %ro, label %remzero, label %remsafe', 'br i1 %ro, label %bad, label %remsafe'),
    'zero-misclassified': ('zero:\n  ret i32 2', 'zero:\n  ret i32 1'),
    'error-output-clobber': ('bad:\n  ret i32 1', 'bad:\n  store i64 0, ptr %out\n  ret i32 1'),
    'wrong-operation': ('%ap = call { i64, i1 } @llvm.sadd.with.overflow.i64', '%ap = call { i64, i1 } @llvm.ssub.with.overflow.i64'),
}

def main():
    original = IR.read_text()
    for name, (old, new) in MUTANTS.items():
        if original.count(old) != 1:
            raise AssertionError(f'{name}: mutation anchor not unique')
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / IR.name).write_text(original.replace(old, new))
            shutil.copyfile(HARNESS, root / HARNESS.name)
            result = subprocess.run([sys.executable, str(root / HARNESS.name)], capture_output=True, text=True, timeout=60)
            if result.returncode != 1 or 'raise AssertionError((opt, op, a, b, status, value, actual, out.value))' not in result.stderr:
                raise AssertionError((name, result.returncode, result.stdout, result.stderr))
            print(f'{name}: oracle rejected')
    print(f'MUTATION_CONTROLS_PASS {len(MUTANTS)}/{len(MUTANTS)}')

if __name__ == '__main__':
    main()
