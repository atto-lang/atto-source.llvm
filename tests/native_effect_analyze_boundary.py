#!/usr/bin/env python3
"""Executable CLI boundary: LLVM may validate native source, not certify effects.

This test intentionally demands INCONCLUSIVE for valid input until compiler-owned
typed transitive throw/raise/panic inference is implemented and guest-verified.
"""
from __future__ import annotations

import hashlib
import pathlib
import subprocess
import sys
import tempfile


def digest(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    if not __debug__:
        raise RuntimeError("this test must not run with optimized-out assertions")
    if len(sys.argv) != 2:
        raise AssertionError("usage: native_effect_analyze_boundary.py <compiler>")
    compiler = pathlib.Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="llvm-analyze-boundary-") as tmp:
        root = pathlib.Path(tmp)
        valid = "pub routine main(): int {\n    return 0;\n}\n"
        atto = root / "valid.atto"
        ores = root / "legacy.ores"
        bad = root / "invalid.atto"
        atto.write_text(valid, encoding="utf-8")
        ores.write_text(valid, encoding="utf-8")
        bad.write_text("pub routine main(): int {\n    return ;\n}\n", encoding="utf-8")
        # Shared RFC #35 effect spellings are not admitted by the native
        # compiler's typed exceptional-effect pipeline yet. They may be
        # rejected (1) or remain inconclusive (2), but may never claim PASS.
        annotated = []
        for effect in ("throws", "raises", "panics"):
            source = root / f"annotated_{effect}.atto"
            source.write_text(
                f"pub routine main(): int {effect}(Error) {{\n"
                "    return 0;\n}\n",
                encoding="utf-8",
            )
            annotated.append(source)
        # Exact source-level observation fixtures. One is an already
        # admitted native caught-throw guest, not an invented host policy.
        caught = root / "caught_throw.atto"
        caught.write_bytes(
            (pathlib.Path(__file__).resolve().parent / "fixtures" /
             "native-caught-throw-payload.ores").read_bytes()
        )
        possible_panic = root / "potential_panic.atto"
        possible_panic.write_text(
            "fnc compute(int divisor): int {\n"
            "  return 11 % divisor;\n"
            "}\n"
            "pub fnc main(): int {\n"
            "  return compute(2);\n"
            "}\n",
            encoding="utf-8",
        )
        checked_math = root / "checked_math.atto"
        checked_math.write_text(
            "pub fnc main(): int { return 1 + 2; }\n",
            encoding="utf-8",
        )
        dash = root / "-dash.atto"
        dash.write_text(valid, encoding="utf-8")
        # The real source parser must reject unprotected exceptional values
        # before LLVM IR or any guest exception execution is possible.
        invalid_operands = {}
        for label, statement in (
            ("throw_int", "throw 42;"),
            ("raise_null", "raise null;"),
            ("panic_bool", "panic false;"),
            ("throw_string", 'throw "not an Error";'),
            ("throw_unproved", "throw new Error();"),
        ):
            source = root / f"{label}.atto"
            source.write_text(
                "pub routine main(): int {\n  " + statement + "\n}\n",
                encoding="utf-8",
            )
            invalid_operands[source] = label
        files = [atto, ores, bad, *annotated, caught, possible_panic, checked_math, dash,
                 *invalid_operands]
        hashes = {path.name: digest(path) for path in files}
        original_names = sorted(path.name for path in root.iterdir())

        def run(*args: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(compiler), *args],
                cwd=root,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=40,
                check=False,
            )

        for source in [atto, ores]:
            result = run("--analyze", str(source))
            assert result.returncode == 2, (source.name, result.returncode, result.stderr)
            assert "exception-effect analysis unsupported" in result.stderr, result.stderr
            assert "inconclusive" in result.stderr, result.stderr
            assert result.stdout == "", "analysis must never emit LLVM IR"
        # The formatter passes leading-dash names as ./-dash.atto rather
        # than allowing compiler option injection.
        dash_result = run("--analyze", "./-dash.atto")
        assert dash_result.returncode == 2, (
            dash_result.returncode, dash_result.stderr
        )
        assert "effects inconclusive" in dash_result.stderr
        assert dash_result.stdout == ""

        invalid = run("--analyze", str(bad))
        assert invalid.returncode == 1, (invalid.returncode, invalid.stderr)
        assert invalid.stdout == "", "invalid input must not emit LLVM IR"

        for source, expected in ((caught, "throw_observed=1"),
                                 (possible_panic, "panic_observed=1")):
            result = run("--analyze", str(source))
            assert result.returncode == 2, (
                source.name, result.returncode, result.stderr
            )
            assert "compiler AST effect observations" in result.stderr
            assert expected in result.stderr, result.stderr
            assert "effects inconclusive" in result.stderr, result.stderr
            assert result.stdout == "", "analysis observation leaked LLVM IR"

        for source, label in invalid_operands.items():
            result = run("--analyze", str(source))
            assert result.returncode == 1, (label, result.returncode, result.stderr)
            assert "native exception/control effect unsupported" in result.stderr
            assert "std/error.Error" in result.stderr, result.stderr
            expected_code = {
                "throw_int": "NOT_NOMINAL_ERROR",
                "raise_null": "NULL_ERROR_OPERAND",
                "panic_bool": "NOT_NOMINAL_ERROR",
                "throw_string": "NOT_NOMINAL_ERROR",
                "throw_unproved": "UNKNOWN_ERROR_TYPE",
            }[label]
            assert expected_code in result.stderr, (label, result.stderr)
            assert result.stdout == "", "invalid Error value emitted LLVM IR"

        # A native checked-overflow trap is not a typed actor Panic.
        # It must leave the effect-closure graph unknown.
        arithmetic = run("--analyze", str(checked_math))
        assert arithmetic.returncode == 2, (arithmetic.returncode, arithmetic.stderr)
        assert "graph_unknown=1" in arithmetic.stderr, arithmetic.stderr
        assert "panic_observed=0" in arithmetic.stderr, arithmetic.stderr
        assert "semantic_proof=0" in arithmetic.stderr, arithmetic.stderr
        assert arithmetic.stdout == "", "arithmetic analysis emitted LLVM IR"
        for source in annotated:
            result = run("--analyze", str(source))
            assert result.returncode in (1, 2), (
                source.name, result.returncode, result.stderr
            )
            assert result.stdout == "", "unadmitted effect grammar emitted LLVM IR"

        # Ensure unsupported modes cannot quietly change meaning of --analyze.
        incompatible = [
            "--rt-check", "--tree-shake", "--constraint-descriptors",
            "--target=host", "--profile=native-hard-rt",
            "--rt-report=analysis.txt", "--library-profile=std",
            "--allocator-provider=bounded-arena",
        ]
        rejected = [("--analyze", "--analyze", str(atto))]
        for flag in incompatible:
            rejected.append(("--analyze", flag, str(atto)))
            rejected.append((flag, "--analyze", str(atto)))
        for args in rejected:
            result = run(*args)
            assert result.returncode == 2, (args, result.returncode, result.stderr)
            assert result.stdout == "", "rejected flags must not emit LLVM IR"

        assert sorted(path.name for path in root.iterdir()) == original_names
        for path in files:
            assert digest(path) == hashes[path.name], f"compiler modified {path.name}"
    print("LLVM --analyze boundary: native source validated, effects remain inconclusive")
    return 0


if __name__ == "__main__":
    sys.exit(main())
