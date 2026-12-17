#!/usr/bin/env python3
"""Shared named-i64 native qualification; missing features fail closed.

No private checkout or network input. A generic trap or unsupported source is
not a typed division-by-zero receipt. This candidate does not prove parity.
"""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile

from atto_scalar_llvm_native import execute, git_blob, link_native, require

CORPUS = Path(__file__).resolve().parent / "fixtures/named-i64-arithmetic-v1.tsv"
BLOB = "5ca498ef781f952e349164090a7d2b07ff6198c4"
UPSTREAM = "atto-platform-conformance@996119aa494055aadb8f1dbbe4b51648dbf0fce1"
VALUES = (-(1 << 63), -(1 << 63) + 1, -257, -256, -3, -1, 0, 1, 3, 256, 257, (1 << 63) - 1)


def load_cases(path=CORPUS):
    data = path.read_bytes()
    require(git_blob(data) == BLOB, "unreviewed shared corpus")
    rows = data.decode("ascii").splitlines()
    cases = []
    for i, n in enumerate(VALUES):
        for j, d in enumerate(VALUES):
            for op in ("rem", "mod"):
                ident = f"i64-{op}-{i}-{j}"
                if d == 0:
                    expected = "division_by_zero"
                else:
                    q = abs(n) // abs(d)
                    if (n < 0) != (d < 0):
                        q = -q
                    r = n - q * d
                    expected = str(r if op == "rem" or r >= 0 else r + abs(d))
                row = "\t".join((ident, op, str(n), str(d), expected))
                require(len(cases) < len(rows) and rows[len(cases)] == row,
                        "shared corpus row mismatch: " + ident)
                source = (f"fnc calc(int n, int d): int {{ return Integer.{op}(n, d); }}\n"
                          f"pub fnc main(): int {{ return calc({n}, {d}); }}\n")
                cases.append((ident, source, expected))
    require(len(cases) == len(rows) == 288, "incomplete shared corpus")
    return cases


def check(compiler, clang):
    digest = hashlib.sha256(compiler.read_bytes()).hexdigest()
    failures = []
    values = 0
    typed_errors = 0
    with tempfile.TemporaryDirectory(prefix="atto-llvm-named-i64-") as tmp:
        for ident, source, expected in load_cases():
            work = Path(tmp) / ident
            work.mkdir(mode=0o700)
            src = work / "main.atto"
            src.write_bytes(source.encode("ascii"))
            try:
                rc, ir, diagnostic = execute([str(compiler), str(src)], work)
                if expected == "division_by_zero":
                    # No authenticated typed error observer exists in this lane.
                    # A compiler rejection or process signal must never count.
                    failures.append({"case": ident, "reason": "TYPED_ERROR_NOT_VERIFIED",
                                     "compiler_rc": rc,
                                     "diagnostic": diagnostic[:200].decode("utf-8", "replace")})
                    continue
                require(rc == 0 and ir.startswith(b"; ModuleID") and not diagnostic,
                        "compiler admission failed: " + repr(diagnostic[:200]))
                for optimization in ("-O0", "-O2"):
                    binary = link_native(clang, ir, work, optimization)
                    result = execute([str(binary)], work, 10)
                    require(result == (0, (expected + "\n").encode("ascii"), b""),
                            "native full-width mismatch: " + optimization)
                    values += 1
            except (OSError, ValueError, RuntimeError) as exc:
                failures.append({"case": ident, "reason": str(exc)[:300]})
    require(hashlib.sha256(compiler.read_bytes()).hexdigest() == digest,
            "compiler mutated during qualification")
    print(json.dumps({"upstream": UPSTREAM, "corpus_blob": BLOB,
                      "compiler_sha256": digest, "native_value_executions": values,
                      "typed_error_receipts": typed_errors, "failures": failures,
                      "status": "NOT_QUALIFIED"}, sort_keys=True))
    # Deliberate until a real typed-error observer is added and qualified.
    require(not failures and values == 528 and typed_errors == 24,
            "shared named-i64 parity not established")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--clang", type=Path, required=True)
    args = parser.parse_args()
    require(args.compiler.is_file() and not args.compiler.is_symlink(),
            "expected regular compiler binary")
    check(args.compiler.resolve(strict=True), args.clang.resolve(strict=True))


if __name__ == "__main__":
    main()
