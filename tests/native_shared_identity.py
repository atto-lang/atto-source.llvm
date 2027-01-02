#!/usr/bin/env python3
"""Compile/link/execute bounded same-root, frozen Shared<T> identity."""
import argparse
import os
import sys
from pathlib import Path
import subprocess
import tempfile

WITNESS = "define class Witness as final int marker = 0; end\n"
TWO = """
    val Shared<Witness> a = share! new Witness();
    val Shared<Witness> b = share! new Witness();
"""

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    positives = [
        ("identity", WITNESS + """
            fnc same(Shared<Witness> a, Shared<Witness> b): bool {
                return a is b;
            }
            pub fnc main(): int {
                val Shared<Witness> a = share! new Witness();
                val Shared<Witness> b = share! a;
                val Shared<Witness> c = share! new Witness();
                if same(borrow! a, borrow! b) && !same(borrow! a, borrow! c) do return 42; fi
                return 1;
            }
        """),
        ("field-identity", WITNESS + """
            define class Decision as
                val Shared<Witness> witness;
                pub same(Shared<Witness> expected): bool {
                    return self.witness is expected;
                }
            end
            pub fnc main(): int {
                """ + TWO + """
                val Decision decision = new Decision(share! a);
                if decision.same(borrow! a) && !decision.same(borrow! b) do return 42; fi
                return 1;
            }
        """),
        ("lent-then-used", WITNESS + """
            fnc count(Shared<Witness> x, int k): int { return k; }
            fnc relay(Shared<Witness> x, int k): int { return count(borrow! x, k) + count(k: k, x: borrow! x); }
            fnc look(Shared<Witness> x): void { return; }
            pub fnc main(): int {
                val Shared<Witness> a = share! new Witness();
                look(borrow! a);
                if relay(borrow! a, 11) != 22 do return 1; fi
                if relay(share! a, 10) != 20 do return 2; fi
                if a is a do return 42; fi
                return 3;
            }
        """),
        ("move-owner", WITNESS + """
            pub fnc main(): int {
                val Shared<Witness> a = share! new Witness();
                val Shared<Witness> alias = share! a;
                val Shared<Witness> moved = take! a;
                if moved is alias do return 42; fi
                return 1;
            }
        """),
    ]
    negatives = [
        ("scalar-identity", "pub fnc main(): int { if 1 is 1 do return 42; fi return 0; }"),
        ("value-equality", WITNESS + "pub fnc main(): int {" + TWO +
         "if a eq b do return 42; fi return 0;}"),
        ("raw-handle", WITNESS + "pub fnc main(): int {" + TWO + "return a + 1;}"),
        ("implicit-owner", WITNESS + "pub fnc main(): int {" + TWO +
         "val Shared<Witness> c = a; return 42;}"),
        ("duplicate-copy", WITNESS + "pub fnc main(): int {" + TWO +
         "val Shared<Witness> c = copy! a; return 42;}"),
        ("mutable-payload", "define class Witness as let int marker=0; end\n"
         "pub fnc main(): int {" + TWO + "return 42;}"),
        ("mutable-loan", WITNESS + "fnc bad(mut Shared<Witness> a): int {return 42;}"
         "pub fnc main(): int {return 0;}"),
        ("nominal-mismatch", WITNESS + "define class Other as final int marker=0; end\n"
         "pub fnc main(): int {" + TWO + "val Shared<Other> c = share! new Other();"
         "if a is c do return 42; fi return 0;}"),
        ("moved-owner", WITNESS + "pub fnc main(): int {" + TWO +
         "val Shared<Witness> c = take! a; if c is a do return 42; fi return 0;}"),
        ("unique-alias", WITNESS + "pub fnc main(): int {val Witness owned_value = new Witness();"
         "val Shared<Witness> a = share! owned_value; return 42;}"),
    ]
    with tempfile.TemporaryDirectory(prefix="ores-shared-identity-") as directory:
        work = Path(directory)
        for name, source in positives + negatives:
            path = work / (name + ".atto")
            path.write_text(source)
            result = subprocess.run([args.compiler, str(path)], capture_output=True,
                                    text=True, timeout=45)
            if (name, source) in negatives:
                assert result.returncode != 0 and not result.stdout.strip(), (name, result)
                continue
            assert result.returncode == 0 and result.stdout.strip(), (name, result.stderr)
            ir = work / (name + ".ll")
            ir.write_text(result.stdout)
            flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
            for optimization in ("-O0", "-O2"):
                executable = work / (name + optimization)
                subprocess.run([args.clang, optimization, *flags, "-I", str(root / "src/main/cpp"),
                                str(ir), str(root / "src/main/cpp/oreslang/runtime/NativeRecordRegion.c"),
                                "-o", str(executable)], check=True, timeout=45)
                env = os.environ.copy()
                if args.sanitize:
                    # Apple ASan has no leak detector. ASan/UBSan must still
                    # stop on every actual sanitizer finding on either host.
                    leaks = "0" if sys.platform == "darwin" else "1"
                    env["ASAN_OPTIONS"] = f"detect_leaks={leaks}:halt_on_error=1:abort_on_error=1"
                    env["UBSAN_OPTIONS"] = "halt_on_error=1:abort_on_error=1"
                guest = subprocess.run([str(executable)], capture_output=True, text=True,
                                       timeout=10, env=env)
                assert guest.returncode == 42 and not guest.stdout and not guest.stderr, (name, guest)
    print(f"Verified {len(positives)} identity guests at O0/O2 and {len(negatives)} fail-closed cases")


if __name__ == "__main__":
    main()
