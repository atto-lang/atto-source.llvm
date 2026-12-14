#!/usr/bin/env python3
"""Real compiler admission, not List/Vector implementation or guest parity."""
import pathlib
import subprocess
import sys
import tempfile

DIAG = "E_NATIVE_COLLECTION_FIELD_UNSUPPORTED:"
PRELUDE = "define class LoanItem as pub let int number = 21; end\n"
MAIN = "pub fnc main(): int { return 42; }\n"

def main():
    compiler, clang = sys.argv[1:]
    with tempfile.TemporaryDirectory() as d:
        work = pathlib.Path(d)
        source = work / "witness.atto"
        def compile_text(text):
            source.write_text(text, encoding="utf-8")
            return subprocess.run([compiler, str(source)], cwd=work, capture_output=True, text=True, timeout=30)
        denied = 0
        for family in ("List", "Vector"):
            for qualifier in ("val", "let mut", "val mut", "final"):
                # val mut is already rejected for a duplicate qualifier. Do
                # not reinterpret that syntax as a layout failure.
                if qualifier == "val mut":
                    continue
                for element in ("int", "LoanItem"):
                    result = compile_text(PRELUDE + f"define class Holder as pub {qualifier} {family}<{element}> items; end\n" + MAIN)
                    assert result.returncode == 1 and not result.stdout, (family, qualifier, element, result)
                    assert DIAG in result.stderr, result.stderr
                    denied += 1
        # Preserve the original no-IR reserved-identifier gate, rather than
        # globally allowing compiler-owned names as user declarations.
        for family in ("List", "Vector"):
            result = compile_text(f"pub fnc {family}(): int {{ return 42; }}")
            assert result.returncode == 1 and not result.stdout and DIAG not in result.stderr, result
        positives = (
            MAIN,
            PRELUDE + "pub fnc main(): int { val LoanItem item = new LoanItem(); return item.number + 21; }",
            "define class Holder as pub val int number; end\n"
            "pub fnc main(): int { val Holder h = new Holder(42); return h.number; }",
        )
        for program in positives:
            result = compile_text(program)
            assert result.returncode == 0 and result.stdout and not result.stderr, result
            ir = work / "guest.ll"
            exe = work / "guest"
            ir.write_text(result.stdout)
            link = subprocess.run([clang, "-O1", "-x", "ir", str(ir), "-o", str(exe)], capture_output=True, timeout=30)
            assert link.returncode == 0, link.stderr
            guest = subprocess.run([str(exe)], capture_output=True, timeout=8)
            assert guest.returncode == 42 and not guest.stdout and not guest.stderr, guest
        print(f"NATIVE_COLLECTION_FIELD_ADMISSION_PASS denied={denied} reserved=2 guest={len(positives)}")

if __name__ == "__main__":
    main()
